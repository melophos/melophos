"""Import jobs. Parsing and transcription run in the worker, away from the request path.

MIDI is parsed directly. Audio is fetched from object storage and handed to a transcriber, which turns it into notes
that then go through the same hand split and difficulty rating as a MIDI file. No transcription model ships yet:
`TRANSCRIBERS` is the seam a real one registers in (see docs/song-import.md). Video import is a prototype in
`worker/video.py` behind the optional `video` extra and has no route.
"""

import logging
import math
import re
import shutil
import tempfile
import threading
import time
from collections.abc import Callable
from dataclasses import dataclass
from datetime import UTC, datetime, timedelta
from enum import StrEnum
from pathlib import Path
from typing import Protocol, cast
from uuid import UUID

from app.db import Pool
from app.hands import difficulty, split_hands
from app.midi import MAX_DURATION_MS, MAX_NOTES, MidiError, MidiNote, MidiSong, TrackInfo, parse
from app.objects import ObjectStore, StorageError, StorageUnreachable

log = logging.getLogger("melophos.import")

# a job still running after this long was lost with its worker. It is failed rather than retried, because a file
# that kills a worker would otherwise kill the next one too
STUCK_MINUTES = 10
# a transcription takes minutes on a small machine, so an audio job gets far longer before it is called lost
AUDIO_STUCK_MINUTES = 60
# the upload route puts a recording in storage a moment before it makes the song's row, so a recording this young is
# never taken for one whose song is gone
ORPHAN_GRACE = timedelta(hours=1)
# the most stored recordings one tidy-up looks at. The rest wait for the next one
SWEEP_LIMIT = 10_000
AUDIO_KEY = re.compile(r"^audio/[0-9a-f-]{36}/([0-9a-f-]{36})$")
# the folder prefix of the worker's copy of a recording while it is transcribed
TEMP_PREFIX = "melophos-audio-"
# how often the audio loop looks up from a running transcription: to touch its heartbeat, to see whether the song
# is still wanted and whether the worker is stopping
POLL_SECONDS = 5.0
# how long the audio loop waits after the store could not be reached before it tries the queue again
STORAGE_BACKOFF_SECONDS = 30.0
# transcriptions given up on (too slow, deleted, stopping) whose thread has not ended yet. Python cannot stop a
# thread, so past this many the loop stops taking work and stops touching its heartbeat. The health check then has
# the worker restarted
MAX_ABANDONED = 2
# the most time one tidy-up spends removing recordings, so a store that never answers cannot hold the worker up
DELETION_BUDGET_SECONDS = 120.0
TURNED_OFF = "audio import was turned off on this server, upload the recording again once it is back"


class ImportKind(StrEnum):
    midi = "midi"  # parsed directly, no model needed
    audio = "audio"  # polyphonic transcription (Basic Pitch or Transkun)
    video = "video"  # falling-note tutorial video, read by computer vision


SUFFIXES = {
    ".mid": ImportKind.midi,
    ".midi": ImportKind.midi,
    ".wav": ImportKind.audio,
    ".mp3": ImportKind.audio,
    ".flac": ImportKind.audio,
    ".mp4": ImportKind.video,
    ".mkv": ImportKind.video,
    ".webm": ImportKind.video,
}


def kind_for(path: Path) -> ImportKind | None:
    return SUFFIXES.get(path.suffix.lower())


def fail_stuck(pool: Pool, audio_minutes: int = AUDIO_STUCK_MINUTES) -> int:
    with pool.connection() as conn:
        return conn.execute(
            "UPDATE songs SET import_state = 'failed', import_error = 'the import took too long and was stopped'"
            " WHERE import_state = 'running' AND import_started_at < now() - make_interval(mins =>"
            " CASE WHEN source_kind = 'audio' THEN %s ELSE %s END)",
            (audio_minutes, STUCK_MINUTES),
        ).rowcount


def process_next(pool: Pool) -> bool:
    """Import the oldest queued MIDI song. Returns False when the queue is empty."""
    with pool.connection() as conn, conn.transaction():
        job = conn.execute(
            "SELECT s.id, f.data FROM songs s JOIN song_files f ON f.song_id = s.id"
            " WHERE s.import_state = 'queued' AND s.source_kind = 'midi'"
            " ORDER BY s.created_at, s.id LIMIT 1 FOR UPDATE OF s SKIP LOCKED"
        ).fetchone()
        if job is None:
            return False
        conn.execute(
            "UPDATE songs SET import_state = 'running', import_started_at = now() WHERE id = %s", (job["id"],)
        )
    _import_midi(pool, job["id"], bytes(job["data"]))
    return True


def _import_midi(pool: Pool, song_id: object, data: bytes) -> None:
    try:
        song = parse(data)
    except MidiError as error:
        _fail(pool, song_id, str(error))
        return
    except Exception:
        # a parser bug must not kill the worker or leak details, so the person gets a plain message
        log.exception("unexpected error importing song %s", song_id)
        _fail(pool, song_id, "the file could not be read")
        return
    _save(pool, song_id, song, "the file could not be read")


def _save(pool: Pool, song_id: object, song: MidiSong, plain_error: str) -> None:
    """Split the hands, rate the song and store its notes. Used by every importer, so each gets the same split.

    Nothing is written unless the song is still running: one the stuck rule failed stays failed and one deleted
    meanwhile is not brought back."""
    try:
        split = split_hands(song)
        rating = difficulty(song, split.hands)
    except Exception:
        log.exception("unexpected error splitting song %s", song_id)
        _fail(pool, song_id, plain_error)
        return
    with pool.connection() as conn, conn.transaction():
        state = conn.execute("SELECT import_state FROM songs WHERE id = %s FOR UPDATE", (song_id,)).fetchone()
        if state is None or state["import_state"] != "running":
            log.info("song %s is no longer importing, its notes are not kept", song_id)
            return
        with conn.cursor().copy(
            "COPY song_notes (song_id, idx, t_ms, dur_ms, note, velocity, hand, auto_hand, track, channel) FROM STDIN"
        ) as copy:
            for i, (n, hand) in enumerate(zip(song.notes, split.hands, strict=True)):
                copy.write_row(
                    (song_id, i, n.t_ms, n.dur_ms, n.note, n.velocity, hand, hand, n.track, n.channel)
                )
        conn.execute(
            "UPDATE songs SET import_state = 'ready', length_ms = %s, note_count = %s, difficulty = %s,"
            " hands_method = %s, import_error = NULL,"
            " import_progress = CASE WHEN source_kind = 'midi' THEN NULL ELSE 100 END"
            " WHERE id = %s AND import_state = 'running'",
            (song.length_ms, len(song.notes), rating, split.method, song_id),
        )


def _fail(pool: Pool, song_id: object, message: str) -> None:
    with pool.connection() as conn:
        conn.execute(
            "UPDATE songs SET import_state = 'failed', import_error = %s WHERE id = %s",
            (message[:300], song_id),
        )


@dataclass(frozen=True)
class TranscribedNote:
    t_ms: int
    dur_ms: int
    note: int
    velocity: int


class TranscriptionError(Exception):
    """The recording could not be transcribed. The message is safe to show to the person who uploaded it."""


class Cancelled(TranscriptionError):
    """Raised into a model from its progress call once its song is no longer wanted (deleted, failed by the stuck
    rule or the worker is stopping), so a model that reports progress stops early."""

    def __init__(self) -> None:
        super().__init__("the import was stopped")


class _Requeue(Exception):
    """The job goes back to the queue: the store could not be reached or the worker is stopping."""


class Transcriber(Protocol):
    """Turns a recording on disk into notes. `progress` takes a fraction from 0 to 1 and may be called often."""

    name: str

    def transcribe(self, audio: Path, progress: Callable[[float], None]) -> list[TranscribedNote]: ...


class Unavailable:
    """Stands in when AUDIO_TRANSCRIBER names a model this worker does not have, so a queued recording fails with a
    plain message instead of waiting for ever."""

    def __init__(self, name: str) -> None:
        self.name = name

    def transcribe(self, audio: Path, progress: Callable[[float], None]) -> list[TranscribedNote]:
        raise TranscriptionError("audio transcription is not installed on this server")


# the seam for a real model. Neither Basic Pitch nor Transkun has been shown to install and run on the image's Python
# 3.14 on arm64, so none is registered. A model adds a factory here under the name AUDIO_TRANSCRIBER selects
TRANSCRIBERS: dict[str, Callable[[], Transcriber]] = {}


def choose_transcriber(name: str) -> Transcriber:
    factory = TRANSCRIBERS.get(name)
    if factory is None:
        log.error("AUDIO_TRANSCRIBER=%s is not available in this worker, audio imports will fail", name)
        return Unavailable(name)
    try:
        return factory()
    except Exception:
        # a model that cannot load (a missing package or weights) must not stop webhooks, MIDI import and scoring
        log.exception("AUDIO_TRANSCRIBER=%s could not be loaded, audio imports will fail", name)
        return Unavailable(name)


def notes_to_song(notes: list[TranscribedNote]) -> MidiSong:
    """Check a transcriber's notes and shape them as a one-track song, so the MIDI hand split and rating apply.

    A model is outside code, so its output is held to the same limits as an uploaded file."""
    if not notes:
        raise TranscriptionError("no notes were heard in the recording")
    if len(notes) > MAX_NOTES:
        raise TranscriptionError(f"the recording has more than {MAX_NOTES} notes")
    cleaned = []
    for n in notes:
        if not (0 <= n.note <= 127) or n.t_ms < 0 or n.t_ms + max(n.dur_ms, 1) > MAX_DURATION_MS:
            raise TranscriptionError("the transcription gave a note outside the piano or the time limit")
        cleaned.append(
            MidiNote(
                t_ms=int(n.t_ms),
                dur_ms=max(1, int(n.dur_ms)),
                note=int(n.note),
                velocity=min(127, max(1, int(n.velocity))),
                channel=0,
                track=0,
            )
        )
    cleaned.sort(key=lambda n: (n.t_ms, n.note))
    length = max(n.t_ms + n.dur_ms for n in cleaned)
    return MidiSong(
        format=0,
        ticks_per_quarter=480,
        tracks=[TrackInfo(index=0, name="", notes=len(cleaned))],
        notes=cleaned,
        length_ms=length,
    )


_abandoned: list[threading.Thread] = []


def audio_healthy() -> bool:
    """False once MAX_ABANDONED transcriptions are still running after being given up on. The audio loop then stops
    taking work and touching its heartbeat, so the health check has the worker restarted."""
    _abandoned[:] = [t for t in _abandoned if t.is_alive()]
    return len(_abandoned) < MAX_ABANDONED


def process_next_audio(
    pool: Pool,
    store: ObjectStore,
    transcriber: Transcriber,
    max_bytes: int,
    time_limit: float = AUDIO_STUCK_MINUTES * 60,
    stop: threading.Event | None = None,
    beat: Callable[[], None] | None = None,
    poll: float = POLL_SECONDS,
) -> bool:
    """Transcribe the oldest queued recording. Returns False when the queue is empty or the job went back to it.

    The model runs in a thread of its own for at most `time_limit` seconds. Meanwhile this thread touches the
    heartbeat (`beat`), gives the job up if its song is deleted or failed and puts it back in the queue if the
    worker is stopping. The recording is removed from object storage once the import has ended, so only the notes
    are kept. When the store cannot be reached the job goes back in the queue with its recording."""
    if not audio_healthy():
        return False
    with pool.connection() as conn, conn.transaction():
        job = conn.execute(
            "SELECT id, object_key FROM songs WHERE import_state = 'queued' AND source_kind = 'audio'"
            " ORDER BY created_at, id LIMIT 1 FOR UPDATE SKIP LOCKED"
        ).fetchone()
        if job is None:
            return False
        conn.execute(
            "UPDATE songs SET import_state = 'running', import_started_at = now(), import_progress = 0"
            " WHERE id = %s",
            (job["id"],),
        )
    song_id, key = job["id"], job["object_key"]
    model = _Model(pool, transcriber, song_id, time_limit, stop, beat, poll)
    try:
        song = _transcribe(pool, store, model, song_id, key, max_bytes)
    except _Requeue as why:
        log.warning("audio import of song %s put back in the queue: %s", song_id, why)
        with pool.connection() as conn:
            conn.execute(
                "UPDATE songs SET import_state = 'queued', import_started_at = NULL, import_progress = 0"
                " WHERE id = %s AND import_state = 'running'",
                (song_id,),
            )
        if stop is not None and isinstance(why.__cause__, StorageError):
            stop.wait(STORAGE_BACKOFF_SECONDS)
        return False
    try:
        if song is not None:
            _save(pool, song_id, song, "the recording could not be transcribed")
    finally:
        _forget(pool, store, song_id, key)
    return True


def _transcribe(
    pool: Pool, store: ObjectStore, model: "_Model", song_id: object, key: str | None, max_bytes: int
) -> MidiSong | None:
    if not key:
        _fail(pool, song_id, "the recording was not stored, upload it again")
        return None
    with tempfile.TemporaryDirectory(prefix=TEMP_PREFIX) as folder:
        path = Path(folder) / "recording"
        try:
            with path.open("wb") as out:
                store.get_into(key, out, max_bytes)
        except StorageUnreachable as error:
            raise _Requeue(str(error)) from error
        except StorageError as error:
            log.warning("recording for song %s could not be fetched: %s", song_id, error)
            _fail(pool, song_id, "the recording could not be read back from storage, upload it again")
            return None
        try:
            return notes_to_song(model.run(path))
        except Cancelled:
            return None
        except TranscriptionError as error:
            _fail(pool, song_id, str(error))
        except _Requeue:
            raise
        except BaseException:
            # a model bug (even SystemExit) must not end the loop or leak details
            log.exception("unexpected error transcribing song %s", song_id)
            _fail(pool, song_id, "the recording could not be transcribed")
    return None


class _Model:
    """One transcription in a thread of its own, watched from the audio loop's thread."""

    def __init__(
        self,
        pool: Pool,
        transcriber: Transcriber,
        song_id: object,
        time_limit: float,
        stop: threading.Event | None,
        beat: Callable[[], None] | None,
        poll: float,
    ) -> None:
        self.pool = pool
        self.transcriber = transcriber
        self.song_id = song_id
        self.time_limit = time_limit
        self.stop = stop
        self.beat = beat
        self.poll = poll
        self.cancelled = threading.Event()
        self.last = 0

    def report(self, fraction: float) -> None:
        """The progress call handed to the model. 99 at most until the notes are saved and only a change of a whole
        percent is written. It never ends a transcription that would work, except to stop one no longer wanted."""
        if self.cancelled.is_set():
            raise Cancelled
        if not isinstance(fraction, int | float) or not math.isfinite(fraction):
            return
        percent = max(0, min(99, int(fraction * 100)))
        if percent <= self.last:
            return
        self.last = percent
        try:
            with self.pool.connection() as conn:
                changed = conn.execute(
                    "UPDATE songs SET import_progress = %s WHERE id = %s AND import_state = 'running'",
                    (percent, self.song_id),
                ).rowcount
        except Exception:
            log.warning("progress of song %s not written this time", self.song_id, exc_info=True)
            return
        if changed == 0:
            self.cancelled.set()
            raise Cancelled

    def wanted(self) -> bool:
        with self.pool.connection() as conn:
            row = conn.execute("SELECT import_state FROM songs WHERE id = %s", (self.song_id,)).fetchone()
        return row is not None and row["import_state"] == "running"

    def give_up(self, thread: threading.Thread) -> None:
        self.cancelled.set()
        _abandoned.append(thread)

    def run(self, path: Path) -> list[TranscribedNote]:
        box: dict[str, object] = {}

        def work() -> None:
            try:
                box["notes"] = self.transcriber.transcribe(path, self.report)
            except BaseException as error:
                box["error"] = error

        thread = threading.Thread(target=work, name=f"transcribe-{self.song_id}", daemon=True)
        deadline = time.monotonic() + self.time_limit
        thread.start()
        while True:
            thread.join(max(0.0, min(self.poll, deadline - time.monotonic())))
            if self.beat is not None:
                self.beat()
            if not thread.is_alive():
                break
            if self.stop is not None and self.stop.is_set():
                self.give_up(thread)
                raise _Requeue("the worker is stopping")
            if time.monotonic() >= deadline:
                self.give_up(thread)
                minutes = max(1, round(self.time_limit / 60))
                raise TranscriptionError(
                    f"the transcription took longer than {minutes} minutes and was stopped"
                )
            if not self.wanted():
                self.give_up(thread)
                raise Cancelled
        error = box.get("error")
        if isinstance(error, BaseException):
            raise error
        return cast(list[TranscribedNote], box.get("notes") or [])


def _forget(pool: Pool, store: ObjectStore, song_id: object, key: str | None) -> None:
    if not key:
        return
    try:
        store.delete(key)
    except StorageError as error:
        # the key moves to object_deletions, which the hourly tidy-up drains
        log.warning("recording for song %s not removed yet: %s", song_id, error)
        with pool.connection() as conn, conn.transaction():
            conn.execute(
                "UPDATE songs SET object_key = NULL WHERE id = %s AND object_key = %s", (song_id, key)
            )
            conn.execute(
                "INSERT INTO object_deletions (object_key) VALUES (%s)"
                " ON CONFLICT (object_key) DO UPDATE SET due_at = least(object_deletions.due_at, now())",
                (key,),
            )
        return
    with pool.connection() as conn, conn.transaction():
        conn.execute("UPDATE songs SET object_key = NULL WHERE id = %s AND object_key = %s", (song_id, key))
        conn.execute("DELETE FROM object_deletions WHERE object_key = %s", (key,))


def fail_waiting_audio(pool: Pool) -> int:
    """Fail queued recordings while audio import is off, so they neither wait for ever nor hold their account's
    places. The tidy-up then removes them from storage."""
    with pool.connection() as conn:
        return conn.execute(
            "UPDATE songs SET import_state = 'failed', import_error = %s"
            " WHERE source_kind = 'audio' AND import_state = 'queued'",
            (TURNED_OFF,),
        ).rowcount


def purge_finished_audio(
    pool: Pool, store: ObjectStore, batch: int = 100, budget: float = DELETION_BUDGET_SECONDS
) -> int:
    """Remove recordings that are no longer needed and return how many went.

    Recordings of finished imports still stored (a lost worker) join object_deletions first, then up to `batch` due
    keys there are tried, least recently tried first, within `budget` seconds. Queued and running recordings are
    never touched. A delete that fails is counted and tried again at the next tidy-up."""
    with pool.connection() as conn, conn.transaction():
        conn.execute(
            # the keys are read before they are cleared: RETURNING would give the new value, which is null
            "WITH done AS (SELECT id, object_key FROM songs WHERE source_kind = 'audio'"
            " AND object_key IS NOT NULL AND import_state IN ('ready', 'failed') FOR UPDATE),"
            " cleared AS (UPDATE songs SET object_key = NULL FROM done WHERE songs.id = done.id)"
            " INSERT INTO object_deletions (object_key) SELECT object_key FROM done"
            " ON CONFLICT (object_key) DO UPDATE SET due_at = least(object_deletions.due_at, now())"
        )
        keys = [
            row["object_key"]
            for row in conn.execute(
                "SELECT object_key FROM object_deletions WHERE due_at <= now()"
                " ORDER BY last_tried_at NULLS FIRST, due_at LIMIT %s",
                (batch,),
            ).fetchall()
        ]
    deadline = time.monotonic() + budget
    removed = 0
    for key in keys:
        if time.monotonic() > deadline:
            log.warning("recordings left for the next tidy-up, this one ran out of time")
            break
        try:
            store.delete(key)
        except ValueError:
            # not a key the server writes, so it can never be removed through this client
            log.error("object_deletions holds a key in the wrong form, dropped")
        except StorageError as error:
            log.warning("recording %s not removed yet: %s", key, error)
            with pool.connection() as conn:
                conn.execute(
                    "UPDATE object_deletions SET attempts = attempts + 1, last_tried_at = now()"
                    " WHERE object_key = %s",
                    (key,),
                )
            continue
        else:
            removed += 1
        with pool.connection() as conn:
            conn.execute("DELETE FROM object_deletions WHERE object_key = %s", (key,))
    return removed


def sweep_temp_copies(folder: Path | None = None) -> int:
    """Remove copies of recordings left in the temp folder by a worker that was killed mid-transcription. Run once
    at start, before any transcription of this worker begins."""
    base = folder or Path(tempfile.gettempdir())
    removed = 0
    for leftover in base.glob(TEMP_PREFIX + "*"):
        if leftover.is_dir() and not leftover.is_symlink():
            shutil.rmtree(leftover, ignore_errors=True)
            removed += 1
    return removed


def purge_orphaned_audio(
    pool: Pool,
    store: ObjectStore,
    now: datetime | None = None,
    grace: timedelta = ORPHAN_GRACE,
    limit: int = SWEEP_LIMIT,
) -> int:
    """Delete stored recordings that no song points at any more: an account deleted while its recordings waited, a
    song deleted while its recording could not be removed or an upload whose song was never made.

    Only keys in the exact form the server writes are touched and only once they are older than `grace`. A delete
    that fails is left for the next tidy-up, which finds the recording again. Returns how many were deleted."""
    now = now or datetime.now(UTC)
    candidates: dict[str, UUID] = {}
    for stored in store.list_objects("audio/", limit):
        match = AUDIO_KEY.match(stored.key)
        if match is None or now - stored.modified < grace:
            continue
        try:
            candidates[stored.key] = UUID(match.group(1))
        except ValueError:
            continue
    if not candidates:
        return 0
    with pool.connection() as conn:
        rows = conn.execute(
            "SELECT object_key FROM songs WHERE id = ANY(%s) AND object_key IS NOT NULL",
            (list(candidates.values()),),
        ).fetchall()
    wanted = {row["object_key"] for row in rows}
    removed = 0
    for key in candidates:
        if key in wanted:
            continue
        try:
            store.delete(key)
        except StorageError as error:
            log.warning("orphaned recording %s not removed yet: %s", key, error)
            continue
        removed += 1
    if removed:
        log.info("removed %d stored recordings that no song points at", removed)
    return removed
