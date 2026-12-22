import asyncio
import hashlib
import logging
import tempfile
from datetime import datetime
from typing import Annotated, Any, Literal, cast
from uuid import UUID, uuid4

from fastapi import APIRouter, HTTPException, Query, Request, Response, status
from fastapi.concurrency import run_in_threadpool
from pydantic import BaseModel, Field

from ..auth import AccountDep, LimiterDep, access
from ..config import Settings
from ..hands import EXPLANATIONS
from ..objects import ObjectStore, S3Config, S3Store, StorageError, audio_key
from ..schemas import Page
from ..songs import (
    MAX_CORRECTIONS,
    MAX_NOTE_PAGE,
    MAX_PENDING_AUDIO,
    MAX_UPLOAD,
    LibraryFull,
    NotCorrectable,
    SongStore,
    TooManyPending,
)
from ..store import MAX_PAGE, BadCursor

log = logging.getLogger("melophos.songs")

router = APIRouter(prefix="/api/v1/songs", tags=["songs"])

UPLOAD_LIMIT = 20  # uploads per account per hour
AUDIO_UPLOAD_LIMIT = 10  # audio uploads per account per hour, each one costs minutes of transcription
AUDIO_PATH = "/api/v1/songs/audio"
# recordings the whole server receives at once. Each is spooled to disk up to AUDIO_MAX_MIB, so this bounds the disk
# that uploads in flight can take however many accounts send at the same time
MAX_AUDIO_BODIES = 4
MIDI_TYPES = {"audio/midi", "audio/x-midi", "audio/mid", "application/octet-stream", "application/x-midi"}
# each accepted type with the first bytes its files start with. The type and the bytes must agree
AUDIO_TYPES = {
    "audio/wav": "wav",
    "audio/x-wav": "wav",
    "audio/wave": "wav",
    "audio/vnd.wave": "wav",
    "audio/flac": "flac",
    "audio/x-flac": "flac",
    "audio/mpeg": "mp3",
    "audio/mp3": "mp3",
}
RIGHTS_NOTICE = (
    "confirm that you made this recording or have the right to use it by sending rights_confirmed=true."
    " Recordings are used only to make your own song and are deleted once the import has finished"
)


class SongOut(BaseModel):
    id: UUID
    title: str
    artist: str | None
    import_state: str = Field(description="queued, running, ready or failed")
    length_ms: int | None
    note_count: int | None
    difficulty: float | None = Field(
        description="1 (easy) to 10 (hard), see the README for how it is worked out"
    )
    source_kind: str = Field(description="midi or audio")
    progress: float | None = Field(
        default=None,
        description="How far the import has gone, from 0 to 1. 1 once ready. Empty when unknown (a MIDI file being parsed)",
    )
    hands_method: str | None
    hands_edited: bool = Field(description="True once the player has corrected the split")
    hands_explanation: str | None = Field(
        description="How the hands were split. The split is a first guess the player can correct"
    )
    import_error: str | None = Field(
        description="Why a failed import failed, in words the uploader can act on"
    )
    created_at: datetime


class SongNote(BaseModel):
    idx: int
    t_ms: int
    dur_ms: int
    note: int
    velocity: int
    hand: str


def library(request: Request) -> SongStore:
    return cast(SongStore, request.app.state.songs)


def out(row: dict[str, Any]) -> SongOut:
    method = row["hands_method"]
    keep = {k: row[k] for k in SongOut.model_fields if k in row}
    if method is None:
        explanation = None
    elif row["hands_edited"]:
        explanation = "You corrected this split. " + EXPLANATIONS.get(method, "")
    else:
        explanation = EXPLANATIONS.get(method, "") + " This is a first guess. You can correct it."
    return SongOut(**{**keep, "hands_explanation": explanation, "progress": fraction(row)})


def fraction(row: dict[str, Any]) -> float | None:
    """The stored percentage as the 0 to 1 the Studio reads. A ready song is 1 and an unknown one is empty."""
    if row["import_state"] == "ready":
        return 1.0
    stored = row.get("import_progress")
    return None if stored is None else stored / 100


def clean_text(value: str | None, name: str, required: bool) -> str | None:
    text = (value or "").strip()
    if not text:
        if required:
            raise HTTPException(status_code=422, detail=f"{name} is required")
        return None
    if len(text) > 120 or any(not c.isprintable() for c in text):
        raise HTTPException(status_code=422, detail=f"{name} must be 120 printable characters or fewer")
    return text


@router.post("", status_code=status.HTTP_202_ACCEPTED, **access("account"))
async def upload_song(
    request: Request,
    account: AccountDep,
    limiter: LimiterDep,
    title: Annotated[str, Query(max_length=200)],
    artist: Annotated[str | None, Query(max_length=200)] = None,
) -> SongOut:
    """Upload a MIDI file as the request body (at most 1 MiB). It is parsed by the worker, so the answer is 202."""
    declared = request.headers.get("content-length")
    if declared is not None and declared.isdigit() and int(declared) > MAX_UPLOAD:
        raise HTTPException(status_code=413, detail="the file is larger than 1 MiB")
    if request.headers.get("content-type", "").split(";")[0].strip().lower() not in MIDI_TYPES:
        raise HTTPException(
            status_code=415, detail="send the MIDI file as the body with Content-Type audio/midi"
        )
    clean_title = clean_text(title, "title", True)
    assert clean_title is not None
    clean_artist = clean_text(artist, "artist", False)
    if not await run_in_threadpool(limiter.hit, f"song-upload:{account.id}", UPLOAD_LIMIT, 3600):
        raise HTTPException(
            status_code=429, detail="too many uploads, try again later", headers={"Retry-After": "3600"}
        )
    data = bytearray()
    async for chunk in request.stream():
        data += chunk
        if len(data) > MAX_UPLOAD:
            raise HTTPException(status_code=413, detail="the file is larger than 1 MiB")
    if data[:4] != b"MThd":
        raise HTTPException(status_code=422, detail="this is not a MIDI file (it does not start with MThd)")
    try:
        row = await run_in_threadpool(
            library(request).add, account.id, clean_title, clean_artist, bytes(data)
        )
    except LibraryFull as error:
        raise HTTPException(status_code=409, detail="the library is full, delete a song first") from error
    return out(row)


def audio_format(head: bytes) -> str | None:
    if head[:4] == b"RIFF" and head[8:12] == b"WAVE":
        return "wav"
    if head[:4] == b"fLaC":
        return "flac"
    if head[:3] == b"ID3" or (len(head) > 1 and head[0] == 0xFF and head[1] & 0xE0 == 0xE0):
        return "mp3"
    return None


def object_store(request: Request) -> ObjectStore | None:
    """The configured store, made on first use. Its settings were checked at start (check_audio), so making it here
    cannot fail. Tests put their own in app.state.objects."""
    state = request.app.state
    store = getattr(state, "objects", None)
    settings = cast(Settings, state.settings)
    if store is None and settings.s3_endpoint:
        store = S3Store(
            S3Config(
                settings.s3_endpoint,
                settings.s3_bucket,
                settings.s3_access_key,
                settings.s3_secret_key,
                settings.s3_region,
            )
        )
        state.objects = store
    return cast(ObjectStore | None, store)


@router.post("/audio", status_code=status.HTTP_202_ACCEPTED, **access("account"))
async def upload_audio(
    request: Request,
    account: AccountDep,
    limiter: LimiterDep,
    title: Annotated[str, Query(max_length=200)],
    artist: Annotated[str | None, Query(max_length=200)] = None,
    rights_confirmed: Annotated[
        str | None,
        Query(description="Required and exactly `true`: the uploader has the right to use the recording"),
    ] = None,
) -> SongOut:
    """Upload a recording (WAV, FLAC or MP3) as the request body. The worker transcribes it into notes, so the answer
    is 202 and `GET /api/v1/songs/{id}/progress` follows it. The recording is deleted once the import has finished.

    Refused without `rights_confirmed=true`. The size limit is set by AUDIO_MAX_MIB and applies to this route only."""
    settings = cast(Settings, request.app.state.settings)
    if not settings.audio_enabled:
        raise HTTPException(status_code=503, detail="audio import is not set up on this server")
    store = object_store(request)
    if store is None:
        raise HTTPException(status_code=503, detail="audio import is not set up on this server")
    # exactly one value and exactly "true", so 1, yes or a later false never count as a confirmation
    if request.query_params.getlist("rights_confirmed") != ["true"]:
        raise HTTPException(status_code=422, detail=RIGHTS_NOTICE)
    limit = settings.audio_max_bytes
    too_big = f"the recording is larger than {limit // (1024 * 1024)} MiB"
    declared = request.headers.get("content-length")
    if declared is not None and declared.isdigit() and int(declared) > limit:
        raise HTTPException(status_code=413, detail=too_big)
    content_type = request.headers.get("content-type", "").split(";")[0].strip().lower()
    expected = AUDIO_TYPES.get(content_type)
    if expected is None:
        raise HTTPException(
            status_code=415,
            detail="send a WAV, FLAC or MP3 file as the body with its Content-Type, for example audio/wav",
        )
    clean_title = clean_text(title, "title", True)
    assert clean_title is not None
    clean_artist = clean_text(artist, "artist", False)
    songs = library(request)
    try:
        await run_in_threadpool(songs.check_audio_room, account.id)
    except LibraryFull as error:
        raise HTTPException(status_code=409, detail="the library is full, delete a song first") from error
    except TooManyPending as error:
        raise HTTPException(
            status_code=429,
            detail=f"{MAX_PENDING_AUDIO} recordings are already being imported, wait for one to finish",
            headers={"Retry-After": "60"},
        ) from error
    bodies = receiving(request)
    if bodies.locked():
        raise HTTPException(
            status_code=503,
            detail="the server is receiving other recordings, try again in a minute",
            headers={"Retry-After": "60"},
        )
    if not await run_in_threadpool(limiter.hit, f"song-audio:{account.id}", AUDIO_UPLOAD_LIMIT, 3600):
        raise HTTPException(
            status_code=429, detail="too many uploads, try again later", headers={"Retry-After": "3600"}
        )
    async with bodies:
        return await receive_recording(
            request,
            account.id,
            store,
            songs,
            limit,
            too_big,
            expected,
            content_type,
            clean_title,
            clean_artist,
        )


def receiving(request: Request) -> asyncio.Semaphore:
    """The server-wide count of recordings being received, made on first use."""
    state = request.app.state
    if getattr(state, "audio_bodies", None) is None:
        state.audio_bodies = asyncio.Semaphore(MAX_AUDIO_BODIES)
    return cast(asyncio.Semaphore, state.audio_bodies)


async def receive_recording(
    request: Request,
    owner_id: UUID,
    store: ObjectStore,
    songs: SongStore,
    limit: int,
    too_big: str,
    expected: str,
    content_type: str,
    clean_title: str,
    clean_artist: str | None,
) -> SongOut:
    # spooled to disk past 1 MiB, so a large recording never sits whole in memory
    with tempfile.SpooledTemporaryFile(max_size=MAX_UPLOAD) as body:
        digest = hashlib.sha256()
        size = 0
        async for chunk in request.stream():
            size += len(chunk)
            # the body cap in app/limits.py stops a body past AUDIO_MAX_MIB first. This one keeps the route safe
            # on its own
            if size > limit:
                raise HTTPException(status_code=413, detail=too_big)
            digest.update(chunk)
            body.write(chunk)
        body.seek(0)
        if audio_format(body.read(16)) != expected:
            raise HTTPException(status_code=422, detail=f"this is not a {expected.upper()} file")
        song_id = uuid4()
        key = audio_key(owner_id, song_id)
        # noted before the put, so a recording stored by an upload that then fails is still found and removed
        await run_in_threadpool(songs.expect_recording, key)
        try:
            await run_in_threadpool(store.put, key, body, size, digest.hexdigest(), content_type)
        except StorageError as error:
            log.warning("audio upload for song %s not stored: %s", song_id, error)
            # the store may have kept it even though the answer was lost
            await run_in_threadpool(forget, store, songs, key)
            raise HTTPException(
                status_code=503, detail="the recording could not be stored, try again later"
            ) from error
    try:
        row = await run_in_threadpool(songs.add_audio, owner_id, song_id, clean_title, clean_artist, key)
    except TooManyPending as error:
        # another upload took the last place while this one was stored
        await run_in_threadpool(forget, store, songs, key)
        raise HTTPException(
            status_code=429,
            detail=f"{MAX_PENDING_AUDIO} recordings are already being imported, wait for one to finish",
            headers={"Retry-After": "60"},
        ) from error
    except LibraryFull as error:
        await run_in_threadpool(forget, store, songs, key)
        raise HTTPException(status_code=409, detail="the library is full, delete a song first") from error
    except Exception:
        # the account was deleted meanwhile or the database failed. Nothing may stay stored without a song
        await run_in_threadpool(forget, store, songs, key)
        raise
    return out(row)


def forget(store: ObjectStore | None, songs: SongStore, key: str) -> None:
    """Remove a stored recording now. If that fails its key stays in object_deletions due at once. The worker's
    hourly tidy-up tries again until it is gone."""
    if store is not None:
        try:
            store.delete(key)
        except StorageError as error:
            log.warning("stored recording %s not removed yet: %s", key, error)
        else:
            songs.recording_removed(key)
            return
    songs.remove_recording_soon(key)


class ImportProgress(BaseModel):
    id: UUID
    import_state: str = Field(description="queued, running, ready or failed")
    progress: float | None = Field(
        description="0 to 1, the same figure as the song's own progress. Empty when unknown (a MIDI file being parsed)"
    )
    import_error: str | None


@router.get("/{song_id}/progress", **access("account"))
def import_progress(song_id: UUID, request: Request, account: AccountDep) -> ImportProgress:
    """How far the import has gone. Poll it every few seconds until the state is ready or failed."""
    row = library(request).progress(account.id, song_id)
    if row is None:
        raise HTTPException(status_code=404, detail="song not found")
    return ImportProgress(
        id=row["id"],
        import_state=row["import_state"],
        progress=fraction(row),
        import_error=row["import_error"],
    )


@router.get("", **access("account"))
def list_songs(
    request: Request,
    account: AccountDep,
    limit: Annotated[int, Query(ge=1, le=MAX_PAGE)] = 50,
    cursor: Annotated[str | None, Query(max_length=256)] = None,
) -> Page[SongOut]:
    try:
        rows, nxt = library(request).list_for(account.id, limit, cursor)
    except BadCursor as error:
        raise HTTPException(status_code=400, detail=str(error)) from error
    return Page(items=[out(r) for r in rows], next_cursor=nxt)


@router.get("/{song_id}", **access("account"))
def get_song(song_id: UUID, request: Request, account: AccountDep) -> SongOut:
    row = library(request).get(account.id, song_id)
    if row is None:
        raise HTTPException(status_code=404, detail="song not found")
    return out(row)


@router.get("/{song_id}/notes", **access("account"))
def song_notes(
    song_id: UUID,
    request: Request,
    account: AccountDep,
    limit: Annotated[int, Query(ge=1, le=MAX_NOTE_PAGE)] = 500,
    after: Annotated[int, Query(ge=-1)] = -1,
) -> dict[str, Any]:
    """The notes with their hand. `after` is the `next_after` of the previous page."""
    result = library(request).notes(account.id, song_id, limit, after)
    if result is None:
        raise HTTPException(status_code=404, detail="song not found")
    rows, nxt = result
    return {"items": [SongNote(**r) for r in rows], "next_after": nxt}


class HandChange(BaseModel):
    idx: int = Field(ge=0, description="The note's number, as given by the notes route")
    hand: Literal["left", "right"]


class HandCorrection(BaseModel):
    changes: list[HandChange] = Field(min_length=1, max_length=MAX_CORRECTIONS)


@router.put("/{song_id}/hands", **access("account"))
def correct_hands(song_id: UUID, body: HandCorrection, request: Request, account: AccountDep) -> SongOut:
    """Set the hand of the notes named. Other notes keep theirs. The split made at import is only a first guess, so
    the Studio offers this to the player. Send up to 50 000 changes."""
    try:
        row = library(request).correct_hands(account.id, song_id, {c.idx: c.hand for c in body.changes})
    except NotCorrectable as error:
        raise HTTPException(
            status_code=409 if "finished" in str(error) else 422, detail=str(error)
        ) from error
    if row is None:
        raise HTTPException(status_code=404, detail="song not found")
    return out(row)


@router.post("/{song_id}/hands/reset", **access("account"))
def reset_hands(song_id: UUID, request: Request, account: AccountDep) -> SongOut:
    """Undo every correction and go back to the split made at import."""
    row = library(request).reset_hands(account.id, song_id)
    if row is None:
        raise HTTPException(status_code=404, detail="song not found")
    return out(row)


@router.get("/{song_id}/file", **access("account"))
def song_file(song_id: UUID, request: Request, account: AccountDep) -> Response:
    songs = library(request)
    data = songs.file(account.id, song_id)
    if data is None:
        song = songs.get(account.id, song_id)
        if song is not None and song["source_kind"] != "midi":
            # only the notes of a recording are kept, so there is no file to give back
            raise HTTPException(status_code=404, detail="this song came from a recording, which is not kept")
        raise HTTPException(status_code=404, detail="song not found")
    # a fixed file name, so nothing from the upload is ever echoed into a header or a path
    return Response(
        data,
        media_type="audio/midi",
        headers={
            "Content-Disposition": f'attachment; filename="song-{song_id}.mid"',
            "X-Content-Type-Options": "nosniff",
            "Cache-Control": "private, no-store",
        },
    )


@router.delete("/{song_id}", status_code=status.HTTP_204_NO_CONTENT, **access("account"))
def delete_song(song_id: UUID, request: Request, account: AccountDep) -> Response:
    songs = library(request)
    found, key = songs.delete(account.id, song_id)
    if not found:
        raise HTTPException(status_code=404, detail="song not found")
    if key:
        forget(object_store(request), songs, key)
    return Response(status_code=204)
