"""Audio import: the upload route, its own size cap, the rights flag, the worker's transcriber seam and progress.

The transcriber here is a fake that returns known notes. No real model runs in these tests (see docs/song-import.md).
Object storage is an in-memory store with the same calls as the S3 client, which is tested on its own below against
the published Signature Version 4 examples and a mock transport.
"""

import io
import os
import struct
import uuid
from datetime import UTC, datetime, timedelta
from urllib.parse import parse_qsl

import httpx
import psycopg
import pytest
from fastapi.testclient import TestClient

from app.config import Settings, check_secrets
from app.main import create_app
from app.objects import (
    S3Config,
    S3Store,
    StorageError,
    StorageUnreachable,
    StoredObject,
    audio_key,
    canonical_query,
    check_key,
    parse_listing,
    sign_v4,
)
from worker.jobs import (
    TRANSCRIBERS,
    TURNED_OFF,
    TranscribedNote,
    TranscriptionError,
    Unavailable,
    choose_transcriber,
    fail_stuck,
    notes_to_song,
    process_next_audio,
    purge_finished_audio,
    purge_orphaned_audio,
    sweep_temp_copies,
)

from .helpers import sign_up

WAV = {"Content-Type": "audio/wav"}
OBJECT_SECRET = "test-object-secret-0123456789abcdef"


def wav(size: int = 4096) -> bytes:
    header = b"RIFF" + struct.pack("<I", size - 8) + b"WAVEfmt "
    return header + bytes(size - len(header))


class MemoryStore:
    """Holds objects in a dict and can be told to fail, so the error paths can be reached."""

    def __init__(self) -> None:
        self.objects: dict[str, bytes] = {}
        self.modified: dict[str, datetime] = {}
        self.fail_put = False
        self.fail_delete = False
        self.keep_failed_put = False  # the store keeps the object but the answer is lost
        self.unreachable = False  # every call fails the way a store that is down does
        self.refuse: set[str] = set()  # keys whose delete always fails

    def put(self, key, body, size, sha256, content_type) -> None:
        if self.fail_put or self.unreachable:
            raise StorageUnreachable("could not be reached (ConnectError)")
        body.seek(0)
        data = body.read()
        assert len(data) == size
        self.objects[check_key(key)] = data
        self.modified[key] = datetime.now(UTC)
        if self.keep_failed_put:
            raise StorageUnreachable("could not be reached (ReadTimeout)")

    def get_into(self, key, out, max_bytes) -> int:
        if self.unreachable:
            raise StorageUnreachable("could not be reached (ConnectError)")
        if key not in self.objects:
            raise StorageError("refused (404)")
        out.write(self.objects[key])
        return len(self.objects[key])

    def delete(self, key) -> None:
        if self.fail_delete or self.unreachable or key in self.refuse:
            raise StorageError("refused (403)")
        self.objects.pop(check_key(key), None)

    def list_objects(self, prefix, limit):
        keys = sorted(k for k in self.objects if k.startswith(prefix))[:limit]
        return [StoredObject(k, self.modified.get(k, datetime.now(UTC))) for k in keys]

    def age(self, hours: float) -> None:
        """Make every stored object look as if it was stored this many hours ago."""
        for key in self.objects:
            self.modified[key] = datetime.now(UTC) - timedelta(hours=hours)


class FakeTranscriber:
    """Returns the notes it was given and reports progress at the marks given, calling `during` at each one."""

    name = "fake"

    def __init__(self, notes=None, marks=(0.25, 0.5, 0.75), during=None, error=None) -> None:
        self.notes = notes if notes is not None else scale()
        self.marks = marks
        self.during = during
        self.error = error
        self.seen: list[bytes] = []

    def transcribe(self, audio, progress):
        self.seen.append(audio.read_bytes())
        for mark in self.marks:
            progress(mark)
            if self.during:
                self.during(mark)
        if self.error:
            raise self.error
        return self.notes


def scale() -> list[TranscribedNote]:
    """A left hand bass line under a right hand melody, two octaves apart, so the pitch split has an answer."""
    notes = []
    for i in range(16):
        notes.append(TranscribedNote(i * 500, 450, 72 + (i % 8), 80))
        notes.append(TranscribedNote(i * 500, 450, 43 + (i % 5), 70))
    return notes


@pytest.fixture(autouse=True)
def fake_model_registered(monkeypatch):
    # the server refuses an AUDIO_TRANSCRIBER it does not have, so the fake is registered under its name
    monkeypatch.setitem(TRANSCRIBERS, "fake", FakeTranscriber)


@pytest.fixture(autouse=True)
def no_deletions_waiting(database_url):
    # the shared clean-up does not know the object_deletions table yet, so keys left by one test are cleared here
    with psycopg.connect(database_url, autocommit=True) as conn:
        conn.execute("DELETE FROM object_deletions")


@pytest.fixture()
def audio_settings(settings: Settings) -> Settings:
    return Settings(
        **{
            **settings.__dict__,
            "s3_endpoint": "http://objects.invalid:9000",
            "s3_access_key": "test-access",
            "s3_secret_key": OBJECT_SECRET,
            "audio_transcriber": "fake",
            "audio_max_mib": 12,
        }
    )


@pytest.fixture()
def store() -> MemoryStore:
    return MemoryStore()


@pytest.fixture()
def audio_client(audio_settings, store):
    with TestClient(create_app(audio_settings)) as test_client:
        test_client.app.state.objects = store
        yield test_client


@pytest.fixture()
def person(audio_client):
    return sign_up(audio_client)


def upload(client, person, data=None, rights=True, title="Recording", **headers):
    params = {"title": title, **({"rights_confirmed": "true"} if rights else {})}
    return client.post(
        "/api/v1/songs/audio",
        params=params,
        content=wav() if data is None else data,
        headers={**person.headers, **WAV, **headers},
    )


def work(client, store, transcriber=None, **options) -> bool:
    return process_next_audio(
        client.app.state.pool,
        store,
        transcriber or FakeTranscriber(),
        client.app.state.settings.audio_max_bytes,
        **options,
    )


def tidy(client, store) -> int:
    """The hourly tidy-up's removal step, with every waiting key due now."""
    with psycopg.connect(client.app.state.settings.database_url, autocommit=True) as conn:
        conn.execute("UPDATE object_deletions SET due_at = now()")
    return purge_finished_audio(client.app.state.pool, store)


def waiting_deletions(client) -> list[str]:
    with psycopg.connect(client.app.state.settings.database_url) as conn:
        return [r[0] for r in conn.execute("SELECT object_key FROM object_deletions ORDER BY object_key")]


# the route


def test_an_upload_without_the_rights_confirmation_is_refused_and_nothing_is_stored(
    audio_client, person, store
):
    for params in (
        {},
        {"rights_confirmed": "false"},
        {"rights_confirmed": "1"},
        {"rights_confirmed": "yes"},
        {"rights_confirmed": "True"},
        {"rights_confirmed": ""},
        {"rights_confirmed": ["false", "true"]},
        {"rights_confirmed": ["true", "true"]},
    ):
        response = audio_client.post(
            "/api/v1/songs/audio",
            params={"title": "Mine?", **params},
            content=wav(),
            headers={**person.headers, **WAV},
        )
        assert response.status_code == 422
        assert "right to use it" in response.json()["detail"]
    assert store.objects == {}
    assert audio_client.get("/api/v1/songs", headers=person.headers).json()["items"] == []


def test_an_upload_is_stored_queued_and_stamped_with_the_confirmation(
    audio_client, person, store, database_url
):
    response = upload(audio_client, person)
    assert response.status_code == 202, response.text
    song = response.json()
    assert (song["source_kind"], song["import_state"], song["progress"]) == ("audio", "queued", 0.0)
    assert list(store.objects) == [audio_key(person.id, song["id"])]
    assert store.objects[audio_key(person.id, song["id"])] == wav()
    with psycopg.connect(database_url) as conn:
        stamped = conn.execute(
            "SELECT rights_confirmed_at FROM songs WHERE id = %s", (song["id"],)
        ).fetchone()
    assert stamped[0] is not None


def test_the_database_refuses_a_recording_with_no_rights_confirmation(audio_client, person, database_url):
    with psycopg.connect(database_url) as conn, pytest.raises(psycopg.errors.CheckViolation):
        conn.execute(
            "INSERT INTO songs (owner_id, title, source_kind, object_key) VALUES (%s, 'x', 'audio', 'audio/x')",
            (person.id,),
        )


def test_audio_import_is_off_until_storage_and_a_transcriber_are_set(client):
    person = sign_up(client)
    response = upload(client, person)
    assert response.status_code == 503
    assert response.json()["detail"] == "audio import is not set up on this server"


@pytest.mark.parametrize(
    ("content_type", "data", "status"),
    [
        ("audio/midi", wav(), 415),
        ("text/plain", wav(), 415),
        ("audio/wav", b"MThd" + bytes(100), 422),
        ("audio/flac", wav(), 422),
        ("audio/flac", b"fLaC" + bytes(100), 202),
        ("audio/mpeg", b"ID3" + bytes(100), 202),
        ("audio/mpeg", b"\xff\xfb\x90" + bytes(100), 202),
    ],
)
def test_the_type_and_the_first_bytes_must_agree(audio_client, person, store, content_type, data, status):
    response = upload(audio_client, person, data, **{"Content-Type": content_type})
    assert response.status_code == status, response.text
    assert len(store.objects) == (1 if status == 202 else 0)


def test_the_audio_route_takes_more_than_the_global_cap_and_every_other_route_still_refuses_it(
    audio_client, person, store
):
    nine = 9 * 1024 * 1024
    assert upload(audio_client, person, wav(nine)).status_code == 202
    # the same size anywhere else is stopped by the 8 MiB body cap before the route sees it
    for path in ("/api/v1/songs", "/api/v1/auth/signin", "/api/v1/webhooks"):
        response = audio_client.post(path, content=bytes(nine), headers={**person.headers, **WAV})
        assert response.status_code == 413, path
        assert response.json()["detail"] == "the request body is too large"


def test_a_recording_over_the_audio_cap_is_refused_however_it_arrives(audio_client, person, store):
    thirteen = 13 * 1024 * 1024
    assert upload(audio_client, person, wav(thirteen)).status_code == 413

    def chunks():
        data = wav(thirteen)
        for i in range(0, len(data), 1024 * 1024):
            yield data[i : i + 1024 * 1024]

    response = audio_client.post(
        "/api/v1/songs/audio",
        params={"title": "Long", "rights_confirmed": "true"},
        content=chunks(),
        headers={**person.headers, **WAV},
    )
    assert response.status_code == 413
    assert store.objects == {}


def test_a_storage_failure_is_a_plain_503_and_leaves_no_song(audio_client, person, store):
    store.fail_put = True
    response = upload(audio_client, person)
    assert response.status_code == 503
    assert "try again" in response.json()["detail"]
    assert audio_client.get("/api/v1/songs", headers=person.headers).json()["items"] == []


def test_an_account_may_only_have_three_recordings_waiting(audio_client, person, store):
    for _ in range(3):
        assert upload(audio_client, person).status_code == 202
    response = upload(audio_client, person)
    assert response.status_code == 429
    assert "already being imported" in response.json()["detail"]
    assert len(store.objects) == 3
    work(audio_client, store)
    assert upload(audio_client, person).status_code == 202


def test_audio_uploads_are_rate_limited(audio_client, person, store, monkeypatch):
    import app.routers.songs as route

    monkeypatch.setattr(route, "AUDIO_UPLOAD_LIMIT", 1)
    assert upload(audio_client, person).status_code == 202
    assert upload(audio_client, person).status_code == 429


# the worker


def test_a_recording_becomes_notes_with_hands_and_a_rating_and_the_recording_is_removed(
    audio_client, person, store
):
    sid = upload(audio_client, person, wav(5000)).json()["id"]
    fake = FakeTranscriber()
    assert work(audio_client, store, fake) is True
    assert fake.seen == [wav(5000)]
    song = audio_client.get(f"/api/v1/songs/{sid}", headers=person.headers).json()
    assert (song["import_state"], song["progress"], song["note_count"]) == ("ready", 1.0, 32)
    assert song["hands_method"] == "pitch"
    assert 1.0 <= song["difficulty"] <= 10.0
    notes = audio_client.get(f"/api/v1/songs/{sid}/notes", headers=person.headers).json()["items"]
    assert {n["hand"] for n in notes if n["note"] >= 72} == {"right"}
    assert {n["hand"] for n in notes if n["note"] < 60} == {"left"}
    assert [n["t_ms"] for n in notes] == sorted(n["t_ms"] for n in notes)
    assert store.objects == {}
    assert work(audio_client, store) is False


def test_progress_can_be_read_while_the_transcription_runs(audio_client, person, store):
    sid = upload(audio_client, person).json()["id"]
    first = audio_client.get(f"/api/v1/songs/{sid}/progress", headers=person.headers).json()
    assert (first["import_state"], first["progress"]) == ("queued", 0.0)
    seen = []

    def look(_mark):
        seen.append(audio_client.get(f"/api/v1/songs/{sid}/progress", headers=person.headers).json())

    work(audio_client, store, FakeTranscriber(marks=(0.1, 0.5, 0.5, 1.0), during=look))
    assert [(p["import_state"], p["progress"]) for p in seen] == [
        ("running", 0.1),
        ("running", 0.5),
        ("running", 0.5),
        ("running", 0.99),
    ]
    done = audio_client.get(f"/api/v1/songs/{sid}/progress", headers=person.headers).json()
    assert (done["import_state"], done["progress"], done["import_error"]) == ("ready", 1.0, None)


def test_progress_of_a_midi_song_is_its_state(audio_client, person):
    from . import midi_writer as w
    from .test_songs import MIDI, run_worker

    sid = audio_client.post(
        "/api/v1/songs",
        params={"title": "M"},
        content=w.two_unnamed_tracks().data,
        headers={**person.headers, **MIDI},
    ).json()["id"]
    # a MIDI file is parsed in one step, so its progress is unknown until it is ready, on the route and the song
    assert (
        audio_client.get(f"/api/v1/songs/{sid}/progress", headers=person.headers).json()["progress"] is None
    )
    assert audio_client.get(f"/api/v1/songs/{sid}", headers=person.headers).json()["progress"] is None
    run_worker(audio_client)
    body = audio_client.get(f"/api/v1/songs/{sid}/progress", headers=person.headers).json()
    assert (body["import_state"], body["progress"]) == ("ready", 1.0)
    assert audio_client.get(f"/api/v1/songs/{sid}", headers=person.headers).json()["progress"] == 1.0


def test_the_names_the_studio_uses_are_pinned(audio_client, person, store):
    # the Studio sends rights_confirmed=true and reads progress from 0 to 1 on the song it polls. The progress route
    # gives the same figure. Renaming either breaks the Studio, so this test names them on purpose
    upload_op = audio_client.app.openapi()["paths"]["/api/v1/songs/audio"]["post"]
    assert "rights_confirmed" in {p["name"] for p in upload_op["parameters"]}
    refused = audio_client.post(
        "/api/v1/songs/audio", params={"title": "x"}, content=wav(), headers={**person.headers, **WAV}
    )
    assert refused.status_code == 422 and "rights_confirmed=true" in refused.json()["detail"]
    song = upload(audio_client, person).json()
    assert 0.0 <= song["progress"] <= 1.0
    read = audio_client.get(f"/api/v1/songs/{song['id']}", headers=person.headers).json()
    assert read["progress"] == 0.0 and "import_progress" not in read
    work(audio_client, store, FakeTranscriber(marks=(0.4,)))
    assert audio_client.get(f"/api/v1/songs/{song['id']}", headers=person.headers).json()["progress"] == 1.0
    listed = audio_client.get("/api/v1/songs", headers=person.headers).json()["items"][0]
    assert listed["progress"] == 1.0


@pytest.mark.parametrize(
    ("transcriber", "message"),
    [
        (FakeTranscriber(notes=[]), "no notes were heard in the recording"),
        (FakeTranscriber(error=TranscriptionError("the recording is silent")), "the recording is silent"),
        (
            FakeTranscriber(error=RuntimeError("/srv/model internals")),
            "the recording could not be transcribed",
        ),
        (Unavailable("basic-pitch"), "audio transcription is not installed on this server"),
        (FakeTranscriber(notes=[TranscribedNote(0, 100, 200, 80)]), "outside the piano"),
    ],
)
def test_a_failed_transcription_says_why_in_plain_words_and_the_recording_is_removed(
    audio_client, person, store, transcriber, message
):
    sid = upload(audio_client, person).json()["id"]
    work(audio_client, store, transcriber)
    body = audio_client.get(f"/api/v1/songs/{sid}/progress", headers=person.headers).json()
    assert body["import_state"] == "failed"
    assert message in body["import_error"]
    assert "/srv" not in body["import_error"]
    assert store.objects == {}


def test_a_recording_missing_from_storage_fails_the_import(audio_client, person, store):
    sid = upload(audio_client, person).json()["id"]
    store.objects.clear()
    work(audio_client, store)
    song = audio_client.get(f"/api/v1/songs/{sid}", headers=person.headers).json()
    assert song["import_state"] == "failed"
    assert "upload it again" in song["import_error"]


def test_a_recording_that_could_not_be_removed_is_removed_by_the_tidy_up(
    audio_client, person, store, database_url
):
    upload(audio_client, person)
    store.fail_delete = True
    work(audio_client, store)
    assert len(store.objects) == 1
    assert len(waiting_deletions(audio_client)) == 1
    store.fail_delete = False
    assert purge_finished_audio(audio_client.app.state.pool, store) == 1
    assert store.objects == {}
    assert waiting_deletions(audio_client) == []
    assert purge_finished_audio(audio_client.app.state.pool, store) == 0


def test_a_lost_audio_import_gets_an_hour_and_a_lost_midi_import_ten_minutes(
    audio_client, person, store, database_url
):
    sid = upload(audio_client, person).json()["id"]
    pool = audio_client.app.state.pool
    with psycopg.connect(database_url, autocommit=True) as conn:
        conn.execute(
            "UPDATE songs SET import_state = 'running', import_started_at = now() - interval '11 minutes'"
            " WHERE id = %s",
            (sid,),
        )
        assert fail_stuck(pool) == 0
        conn.execute(
            "UPDATE songs SET import_started_at = now() - interval '61 minutes' WHERE id = %s", (sid,)
        )
        assert fail_stuck(pool) == 1
        conn.execute(
            "UPDATE songs SET import_state = 'running', import_started_at = now() - interval '21 minutes'"
            " WHERE id = %s",
            (sid,),
        )
        assert fail_stuck(pool, audio_minutes=20) == 1


def test_deleting_an_audio_song_removes_its_recording(audio_client, person, store):
    sid = upload(audio_client, person).json()["id"]
    assert len(store.objects) == 1
    assert audio_client.delete(f"/api/v1/songs/{sid}", headers=person.headers).status_code == 204
    assert store.objects == {}


def test_another_account_cannot_see_the_progress_or_delete_a_recording(audio_client, person, store):
    sid = upload(audio_client, person).json()["id"]
    other = sign_up(audio_client)
    assert audio_client.get(f"/api/v1/songs/{sid}/progress", headers=other.headers).status_code == 404
    absent = audio_client.get(
        "/api/v1/songs/00000000-0000-0000-0000-000000000000/progress", headers=other.headers
    )
    assert absent.status_code == 404
    assert audio_client.delete(f"/api/v1/songs/{sid}", headers=other.headers).status_code == 404
    assert len(store.objects) == 1
    assert audio_client.get("/api/v1/songs", headers=other.headers).json()["items"] == []


def test_a_signed_out_caller_cannot_upload_or_read_progress(audio_client, person, store):
    sid = upload(audio_client, person).json()["id"]
    assert (
        audio_client.post(
            "/api/v1/songs/audio", params={"title": "x", "rights_confirmed": "true"}
        ).status_code
        == 401
    )
    assert audio_client.get(f"/api/v1/songs/{sid}/progress").status_code == 401
    assert len(store.objects) == 1


# recordings left behind


def test_recordings_left_by_a_deleted_account_are_swept_and_nothing_else_is_touched(
    audio_client, person, store
):
    from .helpers import PASSWORD

    gone = [upload(audio_client, person).json()["id"] for _ in range(2)]
    other = sign_up(audio_client)
    kept = upload(audio_client, other).json()["id"]
    # not in the form the server writes, so never deleted whatever its age
    store.objects["audio/notes.txt"] = b"x"
    store.objects["elsewhere/" + str(uuid.uuid4())] = b"x"
    deleted = audio_client.request(
        "DELETE", "/api/v1/auth/account", json={"password": PASSWORD}, headers=person.headers
    )
    assert deleted.status_code == 204
    store.age(hours=2)
    pool = audio_client.app.state.pool
    assert purge_orphaned_audio(pool, store) == 2
    assert sorted(store.objects) == sorted(
        [
            audio_key(other.id, kept),
            "audio/notes.txt",
            next(k for k in store.objects if k.startswith("elsewhere/")),
        ]
    )
    assert all(audio_key(person.id, sid) not in store.objects for sid in gone)
    assert purge_orphaned_audio(pool, store) == 0
    # the other account's recording still imports
    assert work(audio_client, store) is True
    assert audio_client.get(f"/api/v1/songs/{kept}", headers=other.headers).json()["import_state"] == "ready"


def test_a_young_recording_with_no_song_is_left_for_its_upload_to_finish(audio_client, person, store):
    # the upload route stores the recording a moment before it makes the song's row
    key = audio_key(person.id, uuid.uuid4())
    store.objects[key] = b"x"
    store.modified[key] = datetime.now(UTC) - timedelta(minutes=5)
    pool = audio_client.app.state.pool
    assert purge_orphaned_audio(pool, store) == 0
    assert key in store.objects
    store.modified[key] = datetime.now(UTC) - timedelta(minutes=61)
    assert purge_orphaned_audio(pool, store) == 1
    assert key not in store.objects


def test_an_orphan_that_cannot_be_deleted_is_tried_again_at_the_next_sweep(audio_client, person, store):
    sid = upload(audio_client, person).json()["id"]
    assert audio_client.delete(f"/api/v1/songs/{sid}", headers=person.headers).status_code == 204
    # the route's own delete failed this time, so the recording outlived its song
    store.objects[audio_key(person.id, sid)] = b"x"
    store.age(hours=2)
    store.fail_delete = True
    pool = audio_client.app.state.pool
    assert purge_orphaned_audio(pool, store) == 0
    assert audio_key(person.id, sid) in store.objects
    store.fail_delete = False
    assert purge_orphaned_audio(pool, store) == 1
    assert store.objects == {}


def test_the_sweep_keeps_every_recording_a_song_still_points_at(audio_client, person, store):
    ids = [upload(audio_client, person).json()["id"] for _ in range(3)]
    store.age(hours=48)
    assert purge_orphaned_audio(audio_client.app.state.pool, store) == 0
    assert sorted(store.objects) == sorted(audio_key(person.id, sid) for sid in ids)


def test_the_tidy_up_carries_on_when_the_store_cannot_be_reached(audio_client, monkeypatch):
    from worker.main import build_loops

    from .conftest import TEST_SECRET

    env = {
        "SECRET_KEY": TEST_SECRET,
        "ALLOW_STAND_IN_SCORER": "true",
        "MQTT_HOST": "",
        # nothing listens on port 9 here, so every call to the store fails
        "S3_ENDPOINT": "http://127.0.0.1:9",
        "S3_ACCESS_KEY": "test-access",
        "S3_SECRET_KEY": OBJECT_SECRET,
        "AUDIO_TRANSCRIBER": "",
    }
    for name, value in env.items():
        monkeypatch.setenv(name, value)
    loops = {name: work for name, work, _ in build_loops(audio_client.app.state.pool)}
    assert "audio" not in loops  # no transcriber, so no audio loop
    assert loops["tidy"]() is False
    monkeypatch.setenv("AUDIO_TRANSCRIBER", "fake")
    assert "audio" in {name for name, _, _ in build_loops(audio_client.app.state.pool)}


# the pieces on their own


def test_notes_from_a_transcriber_are_held_to_the_midi_limits():
    song = notes_to_song([TranscribedNote(100, 0, 60, 0), TranscribedNote(0, 50, 64, 300)])
    assert [(n.t_ms, n.dur_ms, n.note, n.velocity) for n in song.notes] == [(0, 50, 64, 127), (100, 1, 60, 1)]
    assert song.length_ms == 101
    with pytest.raises(TranscriptionError):
        notes_to_song([TranscribedNote(-1, 10, 60, 80)])
    with pytest.raises(TranscriptionError):
        notes_to_song([TranscribedNote(0, 10, 60, 80)] * 50_001)


def test_an_unknown_transcriber_name_gives_the_stand_in_and_a_registered_one_is_used(monkeypatch):
    assert isinstance(choose_transcriber("basic-pitch"), Unavailable)
    monkeypatch.setitem(TRANSCRIBERS, "fake", FakeTranscriber)
    assert isinstance(choose_transcriber("fake"), FakeTranscriber)


def test_storage_settings_are_checked_at_start(settings):
    base = {**settings.__dict__, "s3_endpoint": "http://minio:9000"}
    with pytest.raises(RuntimeError, match="S3_SECRET_KEY"):
        check_secrets(Settings(**{**base, "s3_access_key": "a", "s3_secret_key": "short"}))
    with pytest.raises(RuntimeError, match="S3_ACCESS_KEY"):
        check_secrets(Settings(**{**base, "s3_secret_key": OBJECT_SECRET}))
    check_secrets(Settings(**{**base, "s3_access_key": "a", "s3_secret_key": OBJECT_SECRET}))
    assert Settings(**{**base, "audio_transcriber": ""}).audio_enabled is False


# the S3 client


# the example credentials printed in the AWS documentation, which belong to no account. They are put together at run
# time so a secret scanner does not take them for real ones
AWS_ACCESS = "".join(("AKIA", "IOSFODNN7", "EXAMPLE"))
AWS_SECRET = "/".join(("wJalrXUtnFEMI", "K7MDENG", "bPxRfiCYEXAMPLEKEY"))
AWS_DAY = datetime(2013, 5, 24, tzinfo=UTC)


def test_signing_matches_the_published_get_object_example():
    # the GET Object example from the AWS Signature Version 4 documentation for S3
    header = sign_v4(
        "GET",
        "examplebucket.s3.amazonaws.com",
        "/test.txt",
        "",
        {
            "host": "examplebucket.s3.amazonaws.com",
            "range": "bytes=0-9",
            "x-amz-content-sha256": "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
            "x-amz-date": "20130524T000000Z",
        },
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
        AWS_ACCESS,
        AWS_SECRET,
        "us-east-1",
        AWS_DAY,
    )
    assert header.endswith("Signature=f0e8bdb87c964420e857bd35b5d6ed310bd44f0170aba48dd91039c6036bdb41")
    assert "SignedHeaders=host;range;x-amz-content-sha256;x-amz-date," in header


def test_signing_matches_the_published_put_object_example():
    header = sign_v4(
        "PUT",
        "examplebucket.s3.amazonaws.com",
        "/test%24file.text",
        "",
        {
            "date": "Fri, 24 May 2013 00:00:00 GMT",
            "host": "examplebucket.s3.amazonaws.com",
            "x-amz-content-sha256": "44ce7dd67c959e0d3524ffac1771dfbba87d2b6b4b4e99e42034a8b803f8b072",
            "x-amz-date": "20130524T000000Z",
            "x-amz-storage-class": "REDUCED_REDUNDANCY",
        },
        "44ce7dd67c959e0d3524ffac1771dfbba87d2b6b4b4e99e42034a8b803f8b072",
        AWS_ACCESS,
        AWS_SECRET,
        "us-east-1",
        AWS_DAY,
    )
    assert header.endswith("Signature=98ad721746da40c64f1a55b78f14c238d841ea1380cd77a1b5971af0ece108bd")


def mock_store(handler) -> S3Store:
    return S3Store(
        S3Config("http://minio:9000", "melophos-imports", "access", OBJECT_SECRET),
        transport=httpx.MockTransport(handler),
    )


def test_the_client_puts_reads_and_deletes_path_style_and_signs_each_request():
    seen = []
    held: dict[str, bytes] = {}

    def handler(request: httpx.Request) -> httpx.Response:
        seen.append(request)
        assert request.headers["authorization"].startswith("AWS4-HMAC-SHA256 Credential=access/")
        assert request.url.host == "minio"
        if request.method == "PUT":
            held[request.url.path] = request.read()
            return httpx.Response(200)
        if request.method == "GET":
            return httpx.Response(200, content=held[request.url.path])
        return httpx.Response(204)

    store = mock_store(handler)
    body = io.BytesIO(b"recording")
    import hashlib

    store.put("audio/a/b", body, 9, hashlib.sha256(b"recording").hexdigest(), "audio/wav")
    out = io.BytesIO()
    assert store.get_into("audio/a/b", out, 100) == 9
    assert out.getvalue() == b"recording"
    store.delete("audio/a/b")
    assert [(r.method, r.url.path) for r in seen] == [
        ("PUT", "/melophos-imports/audio/a/b"),
        ("GET", "/melophos-imports/audio/a/b"),
        ("DELETE", "/melophos-imports/audio/a/b"),
    ]
    assert seen[0].headers["x-amz-content-sha256"] == hashlib.sha256(b"recording").hexdigest()


def test_the_client_never_follows_a_redirect_and_refuses_an_oversized_object():
    def redirect(request):
        return httpx.Response(307, headers={"location": "http://elsewhere.invalid/"})

    with pytest.raises(StorageError, match="307"):
        mock_store(redirect).put("audio/a/b", io.BytesIO(b"x"), 1, "0" * 64, "audio/wav")

    big = mock_store(lambda request: httpx.Response(200, content=bytes(101)))
    with pytest.raises(StorageError, match="larger"):
        big.get_into("audio/a/b", io.BytesIO(), 100)
    gone = mock_store(lambda request: httpx.Response(404))
    gone.delete("audio/a/b")


def test_the_client_refuses_a_bad_key_or_endpoint_and_hides_connection_details():
    with pytest.raises(ValueError):
        check_key("../etc/passwd")
    with pytest.raises(ValueError):
        check_key("Audio/With Spaces")
    with pytest.raises(ValueError):
        S3Store(S3Config("ftp://minio", "bucket", "a", "b"))
    with pytest.raises(ValueError):
        S3Store(S3Config("http://minio", "Bad_Bucket", "a", "b"))

    def down(request):
        raise httpx.ConnectError("refused by 10.0.0.5")

    with pytest.raises(StorageError) as caught:
        mock_store(down).delete("audio/a/b")
    assert "10.0.0.5" not in str(caught.value) and OBJECT_SECRET not in str(caught.value)


def test_signing_matches_the_published_list_objects_example():
    # the GET Bucket (List Objects) example from the same AWS page, which signs a query string
    query = canonical_query({"prefix": "J", "max-keys": "2"})
    assert query == "max-keys=2&prefix=J"
    header = sign_v4(
        "GET",
        "examplebucket.s3.amazonaws.com",
        "/",
        query,
        {
            "host": "examplebucket.s3.amazonaws.com",
            "x-amz-content-sha256": "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
            "x-amz-date": "20130524T000000Z",
        },
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
        AWS_ACCESS,
        AWS_SECRET,
        "us-east-1",
        AWS_DAY,
    )
    assert header.endswith("Signature=34b48302e7b5fa45bde8084f4b7868a86f0a534bc59db6670ed5711ef69dc6f7")


def listing(keys, token=None, when="2026-12-01T10:00:00.000Z") -> bytes:
    contents = "".join(
        f"<Contents><Key>{k}</Key><LastModified>{when}</LastModified></Contents>" for k in keys
    )
    more = (
        f"<IsTruncated>true</IsTruncated><NextContinuationToken>{token}</NextContinuationToken>"
        if token
        else ""
    )
    return (
        '<?xml version="1.0" encoding="UTF-8"?>'
        '<ListBucketResult xmlns="http://s3.amazonaws.com/doc/2006-03-01/">'
        f"<Name>melophos-imports</Name>{contents}{more or '<IsTruncated>false</IsTruncated>'}</ListBucketResult>"
    ).encode()


def test_the_client_lists_page_by_page_and_signs_exactly_the_query_it_sends():
    seen = []
    pages = {None: listing(["audio/a/1", "audio/a/2"], token="tok+/="), "tok+/=": listing(["audio/b/3"])}

    def handler(request: httpx.Request) -> httpx.Response:
        seen.append(request)
        query = request.url.query.decode()
        # what was signed must be exactly what was sent
        signed = sign_v4(
            "GET",
            "minio:9000",
            request.url.path,
            query,
            {
                "host": "minio:9000",
                "x-amz-date": request.headers["x-amz-date"],
                "x-amz-content-sha256": request.headers["x-amz-content-sha256"],
            },
            request.headers["x-amz-content-sha256"],
            "access",
            OBJECT_SECRET,
            "us-east-1",
            datetime.strptime(request.headers["x-amz-date"], "%Y%m%dT%H%M%SZ").replace(tzinfo=UTC),
        )
        assert request.headers["authorization"] == signed
        return httpx.Response(200, content=pages[dict(parse_qsl(query)).get("continuation-token")])

    found = mock_store(handler).list_objects("audio/", 100)
    assert [o.key for o in found] == ["audio/a/1", "audio/a/2", "audio/b/3"]
    assert found[0].modified == datetime(2026, 12, 1, 10, 0, tzinfo=UTC)
    assert [r.url.path for r in seen] == ["/melophos-imports", "/melophos-imports"]
    assert seen[0].url.query.decode() == "list-type=2&max-keys=100&prefix=audio%2F"
    assert (
        seen[1].url.query.decode()
        == "continuation-token=tok%2B%2F%3D&list-type=2&max-keys=98&prefix=audio%2F"
    )


def test_a_listing_is_capped_and_a_store_that_never_ends_still_stops():
    calls = []

    def endless(request):
        calls.append(request)
        return httpx.Response(
            200, content=listing([f"audio/x/{len(calls)}-{i}" for i in range(3)], token="more")
        )

    assert len(mock_store(endless).list_objects("audio/", 5)) == 5
    calls.clear()

    def empty_but_truncated(request):
        calls.append(request)
        return httpx.Response(200, content=listing([], token="more"))

    assert mock_store(empty_but_truncated).list_objects("audio/", 2500) == []
    assert len(calls) == 4  # 2500 keys need at most 3 pages and one more is allowed, then it stops


@pytest.mark.parametrize(
    ("reply", "message"),
    [
        (httpx.Response(403), "403"),
        (httpx.Response(200, content=bytes(5 * 1024 * 1024)), "too large"),
        (
            httpx.Response(200, content=b'<!DOCTYPE x [<!ENTITY a "aaaa">]><ListBucketResult/>'),
            "document type",
        ),
        (httpx.Response(200, content=b"<Error><Code>AccessDenied</Code></Error>"), "not a bucket listing"),
        (httpx.Response(200, content=b"<ListBucketResult><Contents>"), "could not be read"),
        (
            httpx.Response(
                200, content=b"<ListBucketResult><IsTruncated>true</IsTruncated></ListBucketResult>"
            ),
            "no way",
        ),
    ],
)
def test_a_bad_listing_is_refused_with_a_plain_error(reply, message):
    with pytest.raises(StorageError, match=message):
        mock_store(lambda request: reply).list_objects("audio/", 10)


def test_a_listing_date_that_cannot_be_read_counts_as_new():
    [stored], token = parse_listing(listing(["audio/a/1"], when="yesterday"))
    assert token is None
    assert datetime.now(UTC) - stored.modified < timedelta(minutes=1)


@pytest.mark.skipif(
    not os.getenv("MELOPHOS_TEST_S3_ENDPOINT"),
    reason="set MELOPHOS_TEST_S3_ENDPOINT (and _ACCESS_KEY, _SECRET_KEY, _BUCKET) to run against a real MinIO",
)
def test_the_client_against_a_real_minio():
    import hashlib

    store = S3Store(
        S3Config(
            os.environ["MELOPHOS_TEST_S3_ENDPOINT"],
            os.environ.get("MELOPHOS_TEST_S3_BUCKET", "melophos-test"),
            os.environ["MELOPHOS_TEST_S3_ACCESS_KEY"],
            os.environ["MELOPHOS_TEST_S3_SECRET_KEY"],
        )
    )
    data = wav(3 * 1024 * 1024 + 17)
    store.put("audio/test/real", io.BytesIO(data), len(data), hashlib.sha256(data).hexdigest(), "audio/wav")
    assert "audio/test/real" in [o.key for o in store.list_objects("audio/test/", 10)]
    out = io.BytesIO()
    assert store.get_into("audio/test/real", out, len(data)) == len(data)
    assert out.getvalue() == data
    store.delete("audio/test/real")
    with pytest.raises(StorageError, match="404"):
        store.get_into("audio/test/real", io.BytesIO(), len(data))
    store.delete("audio/test/real")


# review round 2: bodies sent in pieces, the pending-deletion ledger, the model's time limit and the start checks


def send_in_pieces(client, person, data, piece=64 * 1024, title="Pieces"):
    """POST a body as many ASGI messages with no Content-Length, the way a server hands on a chunked upload. The
    test client would send it as one message, which never reaches the route's own reading."""
    import asyncio

    async def pieces():
        for i in range(0, len(data), piece):
            yield data[i : i + piece]

    async def send():
        transport = httpx.ASGITransport(app=client.app)
        async with httpx.AsyncClient(transport=transport, base_url="http://test") as raw:
            return await raw.post(
                "/api/v1/songs/audio",
                params={"title": title, "rights_confirmed": "true"},
                content=pieces(),
                headers={**person.headers, **WAV},
            )

    return asyncio.run(send())


def song_rows(database_url) -> list[tuple]:
    with psycopg.connect(database_url) as conn:
        return conn.execute("SELECT title, import_state FROM songs WHERE source_kind = 'audio'").fetchall()


def test_a_body_sent_in_pieces_past_the_cap_is_refused_before_anything_is_stored(
    audio_client, person, store, database_url
):
    response = send_in_pieces(audio_client, person, wav(13 * 1024 * 1024))
    assert response.status_code == 413
    assert response.json()["detail"] == "the request body is too large"
    assert store.objects == {}
    assert song_rows(database_url) == []
    assert waiting_deletions(audio_client) == []
    # the same way under the cap is taken, so the refusal is the cap and not the way the body came
    small = send_in_pieces(audio_client, person, wav(3 * 1024 * 1024), title="Small")
    assert small.status_code == 202, small.text
    assert song_rows(database_url) == [("Small", "queued")]


def test_the_route_holds_its_own_cap_when_it_is_lower_than_the_body_cap(audio_client, person, store):
    # the body cap was set from the settings the app started with. A lower route cap must still hold on its own
    settings = audio_client.app.state.settings
    audio_client.app.state.settings = Settings(**{**settings.__dict__, "audio_max_mib": 2})
    response = send_in_pieces(audio_client, person, wav(3 * 1024 * 1024))
    assert response.status_code == 413
    assert response.json()["detail"] == "the recording is larger than 2 MiB"
    assert store.objects == {}


def test_a_song_deleted_while_storage_is_down_has_its_recording_removed_by_the_tidy_up(
    audio_client, person, store
):
    sid = upload(audio_client, person).json()["id"]
    store.fail_delete = True
    assert audio_client.delete(f"/api/v1/songs/{sid}", headers=person.headers).status_code == 204
    assert waiting_deletions(audio_client) == [audio_key(person.id, sid)]
    assert tidy(audio_client, store) == 0  # still down
    store.fail_delete = False
    assert tidy(audio_client, store) == 1
    assert store.objects == {}
    assert waiting_deletions(audio_client) == []


def test_a_song_deleted_while_storage_works_leaves_nothing_waiting(audio_client, person, store):
    sid = upload(audio_client, person).json()["id"]
    assert audio_client.delete(f"/api/v1/songs/{sid}", headers=person.headers).status_code == 204
    assert store.objects == {}
    assert waiting_deletions(audio_client) == []


def test_an_account_deleted_with_a_queued_recording_has_it_removed_by_the_tidy_up(
    audio_client, person, store
):
    from .helpers import PASSWORD

    sid = upload(audio_client, person).json()["id"]
    deleted = audio_client.request(
        "DELETE", "/api/v1/auth/account", json={"password": PASSWORD}, headers=person.headers
    )
    assert deleted.status_code == 204
    assert waiting_deletions(audio_client) == [audio_key(person.id, sid)]
    assert purge_finished_audio(audio_client.app.state.pool, store) == 1
    assert store.objects == {}


def test_an_account_deleted_during_an_upload_leaves_nothing_behind(audio_client, person, store, database_url):
    real_put = store.put

    def put_then_delete_the_account(*args):
        real_put(*args)
        with psycopg.connect(database_url, autocommit=True) as conn:
            conn.execute("DELETE FROM users WHERE id = %s", (person.id,))

    store.put = put_then_delete_the_account
    store.fail_delete = True  # and the route's own clean-up fails too
    # no lifespan of its own, so the app's pool stays open for the rest of the test
    quiet = TestClient(audio_client.app, raise_server_exceptions=False)
    assert upload(quiet, person).status_code == 500
    assert len(store.objects) == 1
    assert song_rows(database_url) == []
    store.fail_delete = False
    assert purge_finished_audio(audio_client.app.state.pool, store) == 1  # due at once after the failure
    assert store.objects == {}


def test_a_put_whose_answer_was_lost_leaves_nothing_behind(audio_client, person, store):
    store.keep_failed_put = True
    response = upload(audio_client, person)
    assert response.status_code == 503
    assert store.objects == {}
    assert waiting_deletions(audio_client) == []


def test_an_upload_in_flight_is_not_removed_by_the_tidy_up(audio_client, person, store):
    # the upload's own note is due an hour after it, so the tidy-up leaves a recording mid-upload alone
    pool = audio_client.app.state.pool
    key = audio_key(person.id, uuid.uuid4())
    audio_client.app.state.songs.expect_recording(key)
    store.objects[key] = b"x"
    assert purge_finished_audio(pool, store) == 0
    assert key in store.objects


def test_the_tidy_up_never_touches_queued_or_running_recordings(audio_client, person, store, database_url):
    done = upload(audio_client, person).json()["id"]
    store.fail_delete = True
    work(audio_client, store)  # done, but its recording could not be removed
    store.fail_delete = False
    waiting = upload(audio_client, person).json()["id"]
    running = upload(audio_client, person).json()["id"]
    with psycopg.connect(database_url, autocommit=True) as conn:
        conn.execute("UPDATE songs SET import_state = 'running' WHERE id = %s", (running,))
    assert tidy(audio_client, store) == 1
    assert sorted(store.objects) == sorted([audio_key(person.id, waiting), audio_key(person.id, running)])
    assert audio_key(person.id, done) not in store.objects


def test_keys_the_store_keeps_refusing_do_not_hold_up_the_rest(audio_client, person, store, database_url):
    stuck = [f"audio/{uuid.uuid4()}/{uuid.uuid4()}" for _ in range(3)]
    fine = [f"audio/{uuid.uuid4()}/{uuid.uuid4()}" for _ in range(3)]
    with psycopg.connect(database_url, autocommit=True) as conn:
        for key in stuck + fine:
            store.objects[key] = b"x"
            # the refused ones were noted first
            conn.execute("INSERT INTO object_deletions (object_key) VALUES (%s)", (key,))
    store.refuse = set(stuck)
    pool = audio_client.app.state.pool
    assert purge_finished_audio(pool, store, batch=3) == 0
    assert purge_finished_audio(pool, store, batch=3) == 3
    assert sorted(store.objects) == sorted(stuck)


# the worker


class Blocking:
    """A model that runs until it is let go, the way a hung one does."""

    name = "blocking"

    def __init__(self) -> None:
        import threading

        self.go = threading.Event()

    def transcribe(self, audio, progress):
        self.go.wait(30)
        return scale()


def test_a_transcription_past_its_time_limit_is_stopped_and_the_next_one_runs(audio_client, person, store):
    hung, nxt = (upload(audio_client, person).json()["id"] for _ in range(2))
    beats = []
    model = Blocking()
    try:
        assert (
            work(audio_client, store, model, time_limit=0.5, poll=0.05, beat=lambda: beats.append(1)) is True
        )
        song = audio_client.get(f"/api/v1/songs/{hung}", headers=person.headers).json()
        assert song["import_state"] == "failed"
        assert "took longer than" in song["import_error"]
        assert len(beats) >= 3  # the heartbeat kept going while the model ran
        assert work(audio_client, store) is True
        assert (
            audio_client.get(f"/api/v1/songs/{nxt}", headers=person.headers).json()["import_state"] == "ready"
        )
    finally:
        model.go.set()
    assert store.objects == {}


def test_a_song_failed_by_the_stuck_rule_is_not_turned_ready_by_a_late_finish(
    audio_client, person, store, database_url
):
    sid = upload(audio_client, person).json()["id"]

    class Late:
        name = "late"

        def transcribe(self, audio, progress):
            with psycopg.connect(database_url, autocommit=True) as conn:
                conn.execute(
                    "UPDATE songs SET import_state = 'failed', import_error = 'the import took too long and was"
                    " stopped' WHERE id = %s",
                    (sid,),
                )
            return scale()

    work(audio_client, store, Late())
    song = audio_client.get(f"/api/v1/songs/{sid}", headers=person.headers).json()
    assert (song["import_state"], song["note_count"]) == ("failed", None)
    assert audio_client.get(f"/api/v1/songs/{sid}/notes", headers=person.headers).json()["items"] == []


def test_a_song_failed_by_the_stuck_rule_stops_its_transcription_and_keeps_its_progress(
    audio_client, person, store, database_url
):
    sid = upload(audio_client, person).json()["id"]
    reached = []

    def fail_at_first_mark(mark):
        reached.append(mark)
        if len(reached) == 1:
            with psycopg.connect(database_url, autocommit=True) as conn:
                conn.execute(
                    "UPDATE songs SET import_state = 'failed', import_error = 'the import took too long and was"
                    " stopped' WHERE id = %s",
                    (sid,),
                )

    fake = FakeTranscriber(marks=(0.2, 0.4, 0.6, 0.8), during=fail_at_first_mark)
    work(audio_client, store, fake)
    assert reached == [0.2]  # the next progress call found the song no longer running and ended the model
    with psycopg.connect(database_url) as conn:
        state, progress = conn.execute(
            "SELECT import_state, import_progress FROM songs WHERE id = %s", (sid,)
        ).fetchone()
    assert (state, progress) == ("failed", 20)


def test_deleting_a_song_stops_its_transcription(audio_client, person, store):
    sid = upload(audio_client, person).json()["id"]
    reached = []

    def delete_at_first_mark(mark):
        reached.append(mark)
        if len(reached) == 1:
            audio_client.delete(f"/api/v1/songs/{sid}", headers=person.headers)

    fake = FakeTranscriber(marks=(0.2, 0.4, 0.6, 0.8), during=delete_at_first_mark)
    assert work(audio_client, store, fake) is True
    assert reached == [0.2]  # the next progress call ended the model
    assert store.objects == {}
    assert waiting_deletions(audio_client) == []


@pytest.mark.parametrize("error", [SystemExit(3), KeyboardInterrupt(), MemoryError()])
def test_a_model_that_raises_anything_fails_its_song_and_the_loop_goes_on(audio_client, person, store, error):
    sid = upload(audio_client, person).json()["id"]
    assert work(audio_client, store, FakeTranscriber(error=error)) is True
    song = audio_client.get(f"/api/v1/songs/{sid}", headers=person.headers).json()
    assert (song["import_state"], song["import_error"]) == (
        "failed",
        "the recording could not be transcribed",
    )


def test_progress_that_is_not_a_number_never_ends_a_transcription(audio_client, person, store):
    sid = upload(audio_client, person).json()["id"]
    work(audio_client, store, FakeTranscriber(marks=(float("nan"), float("inf"), float("-inf"), 0.5)))
    assert audio_client.get(f"/api/v1/songs/{sid}", headers=person.headers).json()["import_state"] == "ready"


def test_a_storage_outage_puts_the_recording_back_in_the_queue(audio_client, person, store):
    sid = upload(audio_client, person).json()["id"]
    store.unreachable = True
    assert work(audio_client, store) is False
    song = audio_client.get(f"/api/v1/songs/{sid}", headers=person.headers).json()
    assert (song["import_state"], song["progress"]) == ("queued", 0.0)
    assert len(store.objects) == 1
    store.unreachable = False
    assert work(audio_client, store) is True
    assert audio_client.get(f"/api/v1/songs/{sid}", headers=person.headers).json()["import_state"] == "ready"


def test_a_worker_that_is_stopping_puts_the_transcription_back_in_the_queue(audio_client, person, store):
    import threading

    sid = upload(audio_client, person).json()["id"]
    stop = threading.Event()
    model = Blocking()
    try:
        timer = threading.Timer(0.3, stop.set)
        timer.start()
        assert work(audio_client, store, model, stop=stop, poll=0.05) is False
        song = audio_client.get(f"/api/v1/songs/{sid}", headers=person.headers).json()
        assert song["import_state"] == "queued"
        assert len(store.objects) == 1  # kept for the next start
    finally:
        model.go.set()


def test_the_audio_loop_takes_only_recordings_and_stamps_their_start(
    audio_client, person, store, database_url
):
    from . import midi_writer as w
    from .test_songs import MIDI

    midi = audio_client.post(
        "/api/v1/songs",
        params={"title": "M"},
        content=w.two_unnamed_tracks().data,
        headers={**person.headers, **MIDI},
    ).json()["id"]
    sid = upload(audio_client, person).json()["id"]
    started = []

    def look(_mark):
        with psycopg.connect(database_url) as conn:
            started.append(
                conn.execute("SELECT import_started_at FROM songs WHERE id = %s", (sid,)).fetchone()[0]
            )

    assert work(audio_client, store, FakeTranscriber(marks=(0.5,), during=look)) is True
    assert started[0] is not None  # without it the stuck rule could never fail a lost job
    assert (
        audio_client.get(f"/api/v1/songs/{midi}", headers=person.headers).json()["import_state"] == "queued"
    )
    assert work(audio_client, store) is False


def test_a_recording_claimed_by_one_worker_is_skipped_by_another(audio_client, person, store, database_url):
    first, second = (upload(audio_client, person).json()["id"] for _ in range(2))
    with psycopg.connect(database_url) as other, other.transaction():
        # another worker holds the claim on the oldest recording
        other.execute("SELECT id FROM songs WHERE id = %s FOR UPDATE", (first,))
        assert work(audio_client, store) is True
    states = {
        sid: audio_client.get(f"/api/v1/songs/{sid}", headers=person.headers).json()["import_state"]
        for sid in (first, second)
    }
    assert states == {first: "queued", second: "ready"}


def test_parallel_uploads_cannot_pass_three_waiting(audio_client, person, database_url):
    import threading

    songs = audio_client.app.state.songs
    barrier = threading.Barrier(8)
    outcomes = []

    def add():
        barrier.wait()
        try:
            songs.add_audio(person.id, uuid.uuid4(), "Race", None, f"audio/{person.id}/{uuid.uuid4()}")
            outcomes.append("added")
        except Exception as error:
            outcomes.append(type(error).__name__)

    threads = [threading.Thread(target=add) for _ in range(8)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    assert sorted(outcomes) == ["TooManyPending"] * 5 + ["added"] * 3
    assert len(song_rows(database_url)) == 3


def test_turning_audio_off_fails_the_waiting_recordings_and_removes_them(
    audio_client, person, store, monkeypatch
):
    from worker.main import build_loops

    from .conftest import TEST_SECRET

    sid = upload(audio_client, person).json()["id"]
    for name, value in {
        "SECRET_KEY": TEST_SECRET,
        "ALLOW_STAND_IN_SCORER": "true",
        "MQTT_HOST": "",
        "S3_ENDPOINT": "http://objects.invalid:9000",
        "S3_ACCESS_KEY": "test-access",
        "S3_SECRET_KEY": OBJECT_SECRET,
        "AUDIO_TRANSCRIBER": "",
    }.items():
        monkeypatch.setenv(name, value)
    import worker.main as worker_main

    monkeypatch.setattr(worker_main, "S3Store", lambda _config: store)
    loops = {name: job for name, job, _ in build_loops(audio_client.app.state.pool)}
    assert "audio" not in loops
    loops["tidy"]()
    song = audio_client.get(f"/api/v1/songs/{sid}", headers=person.headers).json()
    assert (song["import_state"], song["import_error"]) == ("failed", TURNED_OFF)
    assert store.objects == {}


def test_the_worker_hands_its_audio_settings_to_its_loops(audio_client, person, store, monkeypatch, tmp_path):
    import worker.main as worker_main
    from worker.main import build_loops, worker_is_alive

    from .conftest import TEST_SECRET

    for name, value in {
        "SECRET_KEY": TEST_SECRET,
        "ALLOW_STAND_IN_SCORER": "true",
        "MQTT_HOST": "",
        "S3_ENDPOINT": "http://objects.invalid:9000",
        "S3_ACCESS_KEY": "test-access",
        "S3_SECRET_KEY": OBJECT_SECRET,
        "AUDIO_TRANSCRIBER": "fake",
        "AUDIO_STUCK_MINUTES": "45",
        "WORKER_HEARTBEAT_DIR": str(tmp_path),
    }.items():
        monkeypatch.setenv(name, value)
    seen = {}
    monkeypatch.setattr(worker_main, "S3Store", lambda _config: store)
    monkeypatch.setattr(worker_main, "fail_stuck", lambda _pool, minutes: seen.setdefault("stuck", minutes))

    def claim(*args, **options):
        seen["limit"] = options["time_limit"]
        return False

    monkeypatch.setattr(worker_main, "process_next_audio", claim)
    loops = {name: job for name, job, _ in build_loops(audio_client.app.state.pool)}
    loops["tidy"]()
    loops["audio"]()
    assert seen == {"stuck": 45, "limit": 45 * 60}
    # the audio loop has a heartbeat of its own, checked only while audio import is on
    assert (tmp_path / "melophos-worker-audio").exists()
    for name in ("webhooks", "imports", "scoring"):
        (tmp_path / f"melophos-worker-{name}").touch()
    assert worker_is_alive(tmp_path, audio=True)
    (tmp_path / "melophos-worker-audio").unlink()
    assert not worker_is_alive(tmp_path, audio=True)
    assert worker_is_alive(tmp_path, audio=False)


def test_copies_left_by_a_killed_worker_are_removed_at_start(tmp_path):
    left = tmp_path / "melophos-audio-abc123"
    left.mkdir()
    (left / "recording").write_bytes(b"someone's recording")
    other = tmp_path / "melophos-other"
    other.mkdir()
    assert sweep_temp_copies(tmp_path) == 1
    assert not left.exists() and other.exists()


def test_a_model_that_cannot_load_gives_the_stand_in(monkeypatch):
    def broken():
        raise ImportError("No module named 'basic_pitch'")

    monkeypatch.setitem(TRANSCRIBERS, "broken", broken)
    assert isinstance(choose_transcriber("broken"), Unavailable)


# the route's other answers


def test_audio_import_is_off_with_storage_set_but_no_model(settings, store):
    plain = Settings(
        **{
            **settings.__dict__,
            "s3_endpoint": "http://objects.invalid:9000",
            "s3_access_key": "test-access",
            "s3_secret_key": OBJECT_SECRET,
        }
    )
    with TestClient(create_app(plain)) as client:
        client.app.state.objects = store
        response = upload(client, sign_up(client))
    assert response.status_code == 503
    assert store.objects == {}


def test_a_full_library_refuses_a_recording_before_it_is_stored(audio_client, person, store, monkeypatch):
    import app.songs as library

    from . import midi_writer as w
    from .test_songs import MIDI

    monkeypatch.setattr(library, "MAX_SONGS_PER_ACCOUNT", 2)
    for title in ("A", "B"):
        audio_client.post(
            "/api/v1/songs",
            params={"title": title},
            content=w.two_unnamed_tracks().data,
            headers={**person.headers, **MIDI},
        )
    response = upload(audio_client, person)
    assert response.status_code == 409
    assert "library is full" in response.json()["detail"]
    assert store.objects == {}


def test_losing_the_race_for_the_last_place_is_the_same_429(audio_client, person, store, monkeypatch):
    for _ in range(3):
        upload(audio_client, person)
    # as if this upload had passed the early check just before the others were queued
    monkeypatch.setattr(audio_client.app.state.songs, "check_audio_room", lambda _owner: None)
    response = upload(audio_client, person)
    assert response.status_code == 429
    assert response.headers["Retry-After"] == "60"
    assert len(store.objects) == 3
    assert waiting_deletions(audio_client) == []


def test_a_busy_server_refuses_more_recordings_at_once(audio_client, person, store):
    import asyncio

    audio_client.app.state.audio_bodies = asyncio.Semaphore(0)
    response = upload(audio_client, person)
    assert response.status_code == 503
    assert response.headers["Retry-After"] == "60"
    assert store.objects == {}


def test_a_recording_has_no_file_to_download(audio_client, person):
    sid = upload(audio_client, person).json()["id"]
    response = audio_client.get(f"/api/v1/songs/{sid}/file", headers=person.headers)
    assert response.status_code == 404
    assert response.json()["detail"] == "this song came from a recording, which is not kept"


# settings


def test_the_documented_numbers_are_the_real_ones(monkeypatch):
    import app.routers.songs as route
    from app.songs import MAX_PENDING_AUDIO

    for name in ("AUDIO_MAX_MIB", "AUDIO_STUCK_MINUTES", "S3_BUCKET", "S3_REGION", "AUDIO_TRANSCRIBER"):
        monkeypatch.delenv(name, raising=False)
    defaults = Settings()
    assert (defaults.audio_max_mib, defaults.audio_stuck_minutes) == (40, 60)
    assert (defaults.s3_bucket, defaults.s3_region, defaults.audio_transcriber) == (
        "melophos-imports",
        "us-east-1",
        "",
    )
    assert defaults.audio_max_bytes == 40 * 1024 * 1024
    assert (route.AUDIO_UPLOAD_LIMIT, MAX_PENDING_AUDIO, route.MAX_AUDIO_BODIES) == (10, 3, 4)


@pytest.mark.parametrize(
    ("change", "named"),
    [
        ({"audio_max_mib": 0}, "AUDIO_MAX_MIB must be from 1 to 200"),
        ({"audio_max_mib": 201}, "AUDIO_MAX_MIB must be from 1 to 200"),
        ({"audio_stuck_minutes": 9}, "AUDIO_STUCK_MINUTES must be from 10 to 1440"),
        ({"audio_stuck_minutes": 1441}, "AUDIO_STUCK_MINUTES must be from 10 to 1440"),
        ({"audio_stuck_minutes": -5}, "AUDIO_STUCK_MINUTES"),
        ({"s3_endpoint": "minio:9000"}, "S3_ENDPOINT must be an http or https address"),
        ({"s3_endpoint": "http://user:pw@minio:9000"}, "S3_ENDPOINT must not hold a user name"),
        ({"s3_endpoint": "http://minio:9000?x=1"}, "S3_ENDPOINT"),
        ({"s3_bucket": "Bad_Bucket"}, "S3_BUCKET is not a valid bucket name"),
        ({"s3_region": ""}, "S3_REGION must not be empty"),
        ({"audio_transcriber": "basic-pitch"}, "AUDIO_TRANSCRIBER names a model this build does not have"),
    ],
)
def test_an_audio_setting_out_of_range_stops_both_processes_at_start(audio_settings, change, named):
    bad = Settings(**{**audio_settings.__dict__, **change})
    with pytest.raises(RuntimeError, match=named):
        check_secrets(bad)
    with pytest.raises(RuntimeError, match=named):
        create_app(bad)


@pytest.mark.parametrize("name", ["AUDIO_MAX_MIB", "AUDIO_STUCK_MINUTES"])
def test_a_setting_that_is_not_a_number_is_named(monkeypatch, name):
    monkeypatch.setenv(name, "abc")
    with pytest.raises(ValueError, match=f"{name} must be a whole number"):
        Settings()


def test_the_store_keys_are_not_sent_to_generate_env(settings):
    base = {**settings.__dict__, "s3_endpoint": "http://minio:9000", "s3_access_key": "a"}
    with pytest.raises(RuntimeError) as refused:
        check_secrets(Settings(**{**base, "s3_secret_key": "short"}))
    assert "keys your object store gave you" in str(refused.value)
    assert "generate-env" not in str(refused.value)


# the client's edges


def test_a_key_with_a_trailing_newline_or_a_parent_step_is_refused():
    for key in ("audio/x\n", "audio/../x", "audio/x/.."):
        with pytest.raises(ValueError):
            check_key(key)


def test_a_reset_part_way_through_a_download_is_a_storage_error_worth_retrying():
    class Broken(httpx.SyncByteStream):
        def __iter__(self):
            yield b"x" * 50
            raise httpx.ReadError("connection reset by 10.9.8.7")

    def handler(request):
        return httpx.Response(200, stream=Broken())

    client = S3Store(
        S3Config("http://minio:9000", "melophos-imports", "a", OBJECT_SECRET),
        transport=httpx.MockTransport(handler),
    )
    with pytest.raises(StorageUnreachable) as caught:
        client.get_into("audio/a/b", io.BytesIO(), 1024)
    assert "10.9.8.7" not in str(caught.value)


@pytest.mark.parametrize(("status", "retry"), [(500, True), (503, True), (403, False), (404, False)])
def test_only_the_stores_own_failures_are_worth_retrying(status, retry):
    client = S3Store(
        S3Config("http://minio:9000", "melophos-imports", "a", OBJECT_SECRET),
        transport=httpx.MockTransport(lambda request: httpx.Response(status)),
    )
    with pytest.raises(StorageError) as caught:
        client.get_into("audio/a/b", io.BytesIO(), 1024)
    assert isinstance(caught.value, StorageUnreachable) is retry
