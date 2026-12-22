"""The ingest handler against a real database. No broker is needed: it is the code every message passes through."""

import json
import threading
from datetime import UTC, datetime, timedelta

import psycopg
import pytest
from prometheus_client import REGISTRY

from app import ingest as ingest_module
from app.ingest import (
    MAX_TRACKED_DEVICES,
    MESSAGE_CREDIT,
    MESSAGE_RATE,
    REFUSAL_LOG_S,
    SESSION_CREDIT,
    SESSION_RATE,
    IngestHandler,
    Outcome,
)
from app.mqtt_runner import MqttIngest

from .helpers import new_hub, pair, sign_up

STARTED = (datetime.now(UTC) - timedelta(hours=3)).isoformat()


def counter(outcome: str) -> float:
    return REGISTRY.get_sample_value("melophos_mqtt_messages_total", {"outcome": outcome}) or 0.0


def message(boot=1, seq=1, **fields):
    return {"boot": boot, "seq": seq, **fields}


def notes(boot=1, seq=1, ref="s1", events=None):
    if events is None:
        events = [{"t_ms": 0, "note": 60, "velocity": 90}, {"t_ms": 100, "note": 60, "velocity": 0}]
    return message(boot, seq, session_ref=ref, started_at=STARTED, profile_id="piano-88", events=events)


def finish(boot=1, seq=1, ref="s1", **extra):
    fields = {"session_ref": ref, "started_at": STARTED, "profile_id": "piano-88", "mode": "free", **extra}
    return message(boot, seq, **fields)


@pytest.fixture()
def rig(client):
    person = sign_up(client)
    hub = pair(client, person)
    handler = IngestHandler(client.app.state.pool, client.app.state.store)

    def send(kind, body, device=None):
        raw = body if isinstance(body, bytes) else json.dumps(body).encode()
        return handler.handle(f"melophos/{device or hub.device_id}/{kind}", raw)

    return type(
        "Rig",
        (),
        {"client": client, "person": person, "hub": hub, "handler": handler, "send": staticmethod(send)},
    )


def db_value(database_url, sql, *args):
    with psycopg.connect(database_url) as conn:
        row = conn.execute(sql, args).fetchone()
    return row[0] if row else None


def test_notes_then_session_store_a_finished_session(rig):
    assert rig.send("notes", notes(seq=1)) is Outcome.stored
    assert (
        rig.send(
            "notes",
            notes(
                seq=2,
                events=[{"t_ms": 500, "note": 64, "velocity": 70}, {"t_ms": 900, "note": 64, "velocity": 0}],
            ),
        )
        is Outcome.stored
    )
    assert rig.send("session", finish(seq=1)) is Outcome.stored
    sessions = rig.client.get("/api/v1/sessions", headers=rig.person.headers).json()["items"]
    assert len(sessions) == 1
    assert sessions[0]["summary"]["notes_played"] == 2
    assert sessions[0]["summary"]["duration_ms"] == 900
    events = rig.client.get(
        f"/api/v1/sessions/{sessions[0]['id']}/events", headers=rig.person.headers
    ).json()["items"]
    assert [e["note"] for e in events] == [60, 60, 64, 64]


def test_a_session_message_can_carry_all_the_events(rig):
    body = finish(events=[{"t_ms": 0, "note": 61, "velocity": 80}, {"t_ms": 2000, "note": 61, "velocity": 0}])
    assert rig.send("session", body) is Outcome.stored
    item = rig.client.get("/api/v1/sessions", headers=rig.person.headers).json()["items"][0]
    assert item["summary"]["duration_ms"] == 2000


def test_status_refreshes_last_seen_and_records_the_report(rig, database_url):
    assert db_value(database_url, "SELECT last_seen_at FROM devices WHERE id = %s", rig.hub.device_id) is None
    body = message(firmware="0.4.2", profile_id="piano-88", inputs=["usb_midi", "audio"], dropped_events=3)
    assert rig.send("status", body) is Outcome.stored
    first = db_value(database_url, "SELECT last_seen_at FROM devices WHERE id = %s", rig.hub.device_id)
    assert first is not None
    row = rig.client.get(f"/api/v1/devices/{rig.hub.device_id}", headers=rig.person.headers).json()
    assert row["firmware"] == "0.4.2"
    assert db_value(database_url, "SELECT dropped_events FROM devices WHERE id = %s", rig.hub.device_id) == 3
    assert rig.send("status", message(seq=2, firmware="0.4.3")) is Outcome.stored
    assert db_value(database_url, "SELECT last_seen_at FROM devices WHERE id = %s", rig.hub.device_id) > first


def test_the_device_routes_show_the_last_status_report(rig):
    path = f"/api/v1/devices/{rig.hub.device_id}"

    def shown():
        one = rig.client.get(path, headers=rig.person.headers).json()
        assert rig.client.get("/api/v1/devices", headers=rig.person.headers).json() == [one]
        return one

    def fields(device):
        return device["profile_id"], device["active_inputs"], device["dropped_events"], device["firmware"]

    before = shown()
    assert (before["profile_id"], before["active_inputs"], before["dropped_events"], before["status_at"]) == (
        None,
        None,
        0,
        None,
    )
    # a notes message shows the hub is there but it is not a status report
    assert rig.send("notes", notes(seq=1)) is Outcome.stored
    after_notes = shown()
    assert after_notes["last_seen_at"] is not None and after_notes["status_at"] is None
    report = {"firmware": "0.4.2", "profile_id": "piano-61", "inputs": ["ble_midi", "midi_jack"]}
    assert rig.send("status", message(seq=5, dropped_events=17, **report)) is Outcome.stored
    first = shown()
    assert fields(first) == ("piano-61", ["ble_midi", "midi_jack"], 17, "0.4.2")
    assert datetime.fromisoformat(first["status_at"]) > datetime.now(UTC) - timedelta(minutes=1)
    # a report that arrives late is dropped and changes nothing
    late = {"firmware": "0.4.1", "profile_id": "guitar-6", "inputs": ["audio"], "dropped_events": 99}
    assert rig.send("status", message(seq=4, **late)) is Outcome.replayed
    assert shown() == first
    # the next report replaces every field and the time it was stored
    newer = {"firmware": "0.4.3", "profile_id": "piano-88", "inputs": ["usb_midi"], "dropped_events": 21}
    assert rig.send("status", message(seq=6, **newer)) is Outcome.stored
    last = shown()
    assert fields(last) == ("piano-88", ["usb_midi"], 21, "0.4.3")
    assert datetime.fromisoformat(last["status_at"]) > datetime.fromisoformat(first["status_at"])


def test_an_input_reported_twice_is_shown_once_in_the_order_given(rig):
    body = message(firmware="0.4.2", inputs=["midi_jack", "usb_midi", "midi_jack"] + ["usb_midi"] * 5)
    assert rig.send("status", body) is Outcome.stored
    device = rig.client.get(f"/api/v1/devices/{rig.hub.device_id}", headers=rig.person.headers).json()
    assert device["active_inputs"] == ["midi_jack", "usb_midi"]


# docs/protocol.md: numbers are whole numbers and a wrong type skips the whole message. Each value here was once
# converted and stored: a number written as text, true and a whole number written with a decimal point
WRONG_TYPES = ["17", True, 17.0]


@pytest.mark.parametrize("value", WRONG_TYPES)
@pytest.mark.parametrize("field", ["boot", "seq", "dropped_events"])
def test_a_status_number_of_the_wrong_type_skips_the_message(rig, field, value):
    body = {**message(firmware="0.4.2", dropped_events=3), field: value}
    assert rig.send("status", body) is Outcome.bad_payload
    device = rig.client.get(f"/api/v1/devices/{rig.hub.device_id}", headers=rig.person.headers).json()
    assert device["status_at"] is None


@pytest.mark.parametrize("value", WRONG_TYPES)
@pytest.mark.parametrize("field", ["t_ms", "note", "velocity", "channel"])
def test_a_note_number_of_the_wrong_type_skips_the_message(rig, field, value):
    events = [{"t_ms": 0, "note": 60, "velocity": 90, "channel": 0}]
    events[0][field] = value
    assert rig.send("notes", notes(events=events)) is Outcome.bad_payload
    assert rig.client.get("/api/v1/sessions", headers=rig.person.headers).json()["items"] == []


@pytest.mark.parametrize("value", [1767225600, True])
def test_a_start_time_that_is_not_text_skips_the_message(rig, value):
    body = {**notes(), "started_at": value}
    assert rig.send("notes", body) is Outcome.bad_payload


@pytest.mark.parametrize(
    ("field", "value"),
    [
        ("profile_id", "Piano-88"),
        ("profile_id", "piano_88"),
        ("profile_id", "-piano"),
        ("profile_id", "piano--88"),
        ("profile_id", "p" * 33),
        ("firmware", "0.4.2\u202e"),
        ("firmware", "0.4\n2"),
        ("firmware", "0.4.2\u00e9"),
    ],
)
def test_a_profile_id_or_firmware_outside_the_hubs_own_rules_skips_the_status(rig, field, value):
    body = {**message(firmware="0.4.2", profile_id="piano-88"), field: value}
    assert rig.send("status", body) is Outcome.bad_payload
    # the longest id a hub can hold and the firmware text a real hub sends are accepted
    assert rig.send("status", message(seq=2, firmware="0.1.0", profile_id="p" * 32)) is Outcome.stored


@pytest.mark.parametrize(
    ("kind", "payload"),
    [
        ("notes", b"not json at all"),
        ("notes", b""),
        ("notes", b"[1,2,3]"),
        ("notes", b"null"),
        ("notes", b'{"boot":1,"seq":1}'),
        ("notes", b"\xff\xfe\x00"),
        (
            "notes",
            b'{"boot":"x","seq":1,"session_ref":"s","started_at":"2026-01-01T00:00:00Z","profile_id":"p","events":[]}',
        ),
        ("notes", json.dumps(notes(events=[{"t_ms": 0, "note": 200, "velocity": 1}])).encode()),
        ("notes", json.dumps(notes(events=[{"t_ms": -5, "note": 60, "velocity": 1}])).encode()),
        ("notes", json.dumps(notes(events=[])).encode()),
        ("notes", json.dumps(notes(ref="../../etc/passwd")).encode()),
        ("notes", json.dumps({**notes(), "started_at": "2026-01-01T00:00:00"}).encode()),
        ("notes", b'{"boot":1,"seq":1e400}'),
        ("notes", b"[" * 10000),
        ("status", json.dumps(message(firmware="x" * 100)).encode()),
        ("status", json.dumps(message(firmware="1", inputs=["telepathy"])).encode()),
        ("session", json.dumps(finish(mode="shouting")).encode()),
        ("session", json.dumps(finish(boot=-1)).encode()),
    ],
)
def test_a_bad_payload_is_skipped_counted_and_never_raises(rig, kind, payload):
    before = counter("bad_payload")
    assert rig.send(kind, payload) is Outcome.bad_payload
    assert counter("bad_payload") == before + 1
    # and the next good message is still handled
    assert rig.send("status", message(boot=2, seq=1, firmware="1.0.0")) is Outcome.stored


def test_a_bad_payload_stores_nothing_and_does_not_use_up_a_sequence_number(rig, database_url):
    rig.send("notes", b"garbage")
    assert db_value(database_url, "SELECT count(*) FROM ingest_state") == 0
    assert rig.send("notes", notes(seq=1)) is Outcome.stored


def test_oversized_messages_are_refused_before_parsing(rig):
    big = json.dumps(notes(events=[{"t_ms": i, "note": 60, "velocity": 1} for i in range(1000)])).encode()
    assert len(big) < 64 * 1024  # the maximum batch fits
    assert rig.send("notes", big) is Outcome.stored
    assert rig.send("notes", b" " * (64 * 1024 + 1)) is Outcome.too_large
    assert rig.send("status", b" " * 5000) is Outcome.too_large


def test_a_batch_over_the_event_count_is_refused(rig):
    too_many = notes(events=[{"t_ms": i, "note": 60, "velocity": 1} for i in range(1001)])
    assert rig.send("notes", too_many) is Outcome.bad_payload


def test_a_session_cannot_grow_past_the_event_limit(rig, monkeypatch):
    import app.ingest as ingest_module

    monkeypatch.setattr(ingest_module, "MAX_SESSION_EVENTS", 3)
    assert rig.send("notes", notes(seq=1)) is Outcome.stored
    assert rig.send("notes", notes(seq=2)) is Outcome.rejected


@pytest.mark.parametrize("kind", ["notes", "session"])
def test_the_account_cap_holds_for_notes_and_session_messages(rig, monkeypatch, kind):
    import app.ingest as ingest

    monkeypatch.setattr(ingest, "MAX_EVENTS_PER_ACCOUNT", 3)
    four = [{"t_ms": i * 10, "note": 60, "velocity": 80} for i in range(4)]
    body = notes(events=four) if kind == "notes" else finish(events=four)
    assert rig.send(kind, body) is Outcome.rejected
    me = rig.client.get("/api/v1/auth/me", headers=rig.person.headers).json()
    assert me["events_used"] == 0
    # inside the cap the same kind of message is stored
    three = four[:3]
    again = notes(seq=2, events=three) if kind == "notes" else finish(seq=2, events=three)
    assert rig.send(kind, again) is Outcome.stored
    assert rig.client.get("/api/v1/auth/me", headers=rig.person.headers).json()["events_used"] == 3


def test_bad_topics_are_counted(rig):
    before = counter("bad_topic")
    for topic in ["melophos/+/notes", "melophos/x/y", "elsewhere/hub-01/notes", "melophos/hub-01/#"]:
        assert rig.handler.handle(topic, b"{}") is Outcome.bad_topic
    assert counter("bad_topic") == before + 4


def test_an_unknown_or_unpaired_device_is_ignored(rig, database_url):
    assert rig.send("status", message(firmware="1"), device="hub-0000000000") is Outcome.unknown_device
    unpaired = new_hub(rig.client)
    assert rig.send("status", message(firmware="1"), device=unpaired.device_id) is Outcome.unknown_device
    assert db_value(database_url, "SELECT count(*) FROM ingest_state") == 0


def test_a_removed_device_is_ignored_from_then_on(rig):
    assert rig.send("status", message(firmware="1")) is Outcome.stored
    rig.client.delete(f"/api/v1/devices/{rig.hub.device_id}", headers=rig.person.headers)
    assert rig.send("status", message(seq=2, firmware="1")) is Outcome.unknown_device


# replays


def test_a_repeated_message_is_stored_once(rig):
    assert rig.send("notes", notes(seq=1)) is Outcome.stored
    assert rig.send("notes", notes(seq=1)) is Outcome.replayed
    assert rig.send("session", finish(seq=1)) is Outcome.stored
    item = rig.client.get("/api/v1/sessions", headers=rig.person.headers).json()["items"][0]
    assert item["summary"]["notes_played"] == 1


def test_an_older_message_is_refused(rig):
    assert rig.send("status", message(seq=5, firmware="1")) is Outcome.stored
    assert rig.send("status", message(seq=4, firmware="old")) is Outcome.replayed
    assert rig.send("status", message(seq=5, firmware="same")) is Outcome.replayed
    assert rig.send("status", message(seq=6, firmware="2")) is Outcome.stored


def test_a_new_boot_starts_again_but_an_old_boot_never_returns(rig):
    assert rig.send("status", message(boot=3, seq=900, firmware="1")) is Outcome.stored
    assert rig.send("status", message(boot=4, seq=1, firmware="1")) is Outcome.stored
    # a captured message from boot 3 cannot come back now, whatever its seq
    assert rig.send("status", message(boot=3, seq=901, firmware="1")) is Outcome.replayed


def test_each_kind_has_its_own_counter(rig):
    assert rig.send("status", message(seq=10, firmware="1")) is Outcome.stored
    assert rig.send("notes", notes(seq=1)) is Outcome.stored


def test_two_copies_arriving_together_store_one(client, rig):
    outcomes = []
    gate = threading.Barrier(6)

    def fire():
        gate.wait()
        outcomes.append(rig.send("notes", notes(seq=1)))

    threads = [threading.Thread(target=fire) for _ in range(6)]
    [t.start() for t in threads]
    [t.join() for t in threads]
    assert outcomes.count(Outcome.stored) == 1
    assert outcomes.count(Outcome.replayed) == 5


def test_notes_for_a_finished_session_are_refused(rig):
    assert rig.send("notes", notes(seq=1)) is Outcome.stored
    assert rig.send("session", finish(seq=1)) is Outcome.stored
    assert rig.send("notes", notes(seq=2)) is Outcome.rejected
    assert rig.send("session", finish(seq=2)) is Outcome.rejected


# rate


def limiter():
    """A handler with a clock the test moves, for the limiter alone: it never reaches the database."""
    now = [0.0]
    return IngestHandler(None, None, clock=lambda: now[0]), now  # type: ignore[arg-type]


def passed(handler, count, device="hub-1", kind="notes"):
    return sum(not handler._limited(device, kind) for _ in range(count))


def refusal_lines(caplog):
    return [r.getMessage() for r in caplog.records if r.getMessage().startswith("refused ")]


@pytest.mark.no_clean
def test_a_hub_that_saved_up_bursts_no_more_than_its_credit_then_only_the_average():
    """Only the server's clock refills a bucket. The limiter sees nothing of a message but its hub and kind, so
    nothing a hub writes in one buys more."""
    handler, now = limiter()
    assert passed(handler, 10_000) == MESSAGE_CREDIT  # the bucket starts full and nothing more passes at once
    now[0] += 86_400  # a day of quiet refills it, never past the credit
    assert passed(handler, 10_000) == MESSAGE_CREDIT
    now[0] += 1
    assert passed(handler, 100) == MESSAGE_RATE  # after that, the average rate and no more
    assert passed(handler, 100) == 0


@pytest.mark.no_clean
def test_a_hub_sending_only_session_messages_is_held_to_its_own_allowance():
    handler, now = limiter()
    # the notes allowance is spent and the session messages still have all of theirs, which give the notes nothing
    assert passed(handler, MESSAGE_CREDIT + 1) == MESSAGE_CREDIT
    assert passed(handler, 500, kind="session") == SESSION_CREDIT
    assert passed(handler, 1) == 0
    now[0] += 1 / SESSION_RATE  # one session's share of the hour
    assert passed(handler, 10, kind="session") == 1
    now[0] += 7 * 86_400  # a week of quiet refills it, never past the allowance
    assert passed(handler, 500, kind="session") == SESSION_CREDIT


@pytest.mark.no_clean
def test_the_session_message_allowance_is_the_hourly_allowance_for_new_sessions():
    from app.routers.sessions import SESSIONS_PER_HOUR

    assert SESSION_CREDIT == SESSIONS_PER_HOUR
    assert SESSION_RATE * 3600 == SESSIONS_PER_HOUR


@pytest.mark.no_clean
def test_bucket_memory_stays_bounded_as_hub_ids_come_and_go():
    handler, now = limiter()
    for i in range(MAX_TRACKED_DEVICES):
        handler._limited(f"hub-{i}")
        handler._limited(f"hub-{i}", "session")
        now[0] += 0.001
    assert len(handler._recent) == MAX_TRACKED_DEVICES
    # the most recently used are kept and the oldest forgotten. A forgotten hub starts with a full bucket again
    assert f"hub-{MAX_TRACKED_DEVICES - 1}/session" in handler._recent
    assert "hub-0" not in handler._recent


@pytest.mark.parametrize("per_second", [500, 50, 10])
def test_a_backlog_delivered_at_any_speed_is_stored_whole(client, per_second):
    """300 notes messages and the session message, as the broker hands a hub's backlog over after an outage. The old
    limit of 100 messages in any 10 seconds refused some of them at each of these speeds."""
    person = sign_up(client)
    hub = pair(client, person)
    now = [0.0]
    handler = IngestHandler(client.app.state.pool, client.app.state.store, clock=lambda: now[0])
    results = []
    for seq in range(1, 301):
        pressed = [
            {"t_ms": seq * 250, "note": 60, "velocity": 80},
            {"t_ms": seq * 250 + 120, "note": 60, "velocity": 0},
        ]
        body = json.dumps(notes(seq=seq, events=pressed)).encode()
        results.append(handler.handle(f"melophos/{hub.device_id}/notes", body))
        now[0] += 1 / per_second
    results.append(handler.handle(f"melophos/{hub.device_id}/session", json.dumps(finish()).encode()))
    assert results == [Outcome.stored] * 301
    listed = client.get("/api/v1/sessions", headers=person.headers).json()["items"]
    assert [s["summary"]["notes_played"] for s in listed] == [300]


def test_a_chatty_hub_is_limited_counted_and_logged_once_and_others_are_not(client, monkeypatch, caplog):
    # the real rule with a credit that is quick to spend
    monkeypatch.setattr(ingest_module, "MESSAGE_CREDIT", 20)
    person = sign_up(client)
    chatty, quiet = pair(client, person), pair(client, person)
    now = [0.0]
    handler = IngestHandler(client.app.state.pool, client.app.state.store, clock=lambda: now[0])

    def status(hub, seq):
        return handler.handle(
            f"melophos/{hub.device_id}/status", json.dumps(message(seq=seq, firmware="1")).encode()
        )

    before = counter("rate_limited")
    with caplog.at_level("WARNING", logger="melophos.ingest"):
        assert [status(chatty, i) for i in range(1, 26)] == [Outcome.stored] * 20 + [Outcome.rate_limited] * 5
        assert status(quiet, 1) is Outcome.stored  # another hub's bucket is its own
        now[0] += 1  # a second refills 10
        assert [status(chatty, i) for i in range(26, 37)] == [Outcome.stored] * 10 + [Outcome.rate_limited]
        assert counter("rate_limited") == before + 6  # every refusal is counted
        assert refusal_lines(caplog) == []  # and none is logged while the hub's window is open
        now[0] += REFUSAL_LOG_S
        assert status(quiet, 2) is Outcome.stored  # the next message from any hub reports a closed window
    assert refusal_lines(caplog) == [
        f"refused messages from hub {chatty.device_id} over its limit: 6 in the 10 s from the first"
    ]
    assert "skipped hub message" not in caplog.text


def test_a_hub_over_its_message_limit_can_still_end_its_session(client, monkeypatch):
    monkeypatch.setattr(ingest_module, "MESSAGE_CREDIT", 3)
    monkeypatch.setattr(ingest_module, "SESSION_CREDIT", 2)
    person = sign_up(client)
    hub = pair(client, person)
    handler = IngestHandler(client.app.state.pool, client.app.state.store, clock=lambda: 0.0)

    def send(kind, body):
        return handler.handle(f"melophos/{hub.device_id}/{kind}", json.dumps(body).encode())

    sent = [send("notes", notes(seq=s)) for s in (1, 2, 3, 4)]
    assert sent == [Outcome.stored] * 3 + [Outcome.rate_limited]
    assert send("session", finish(seq=1)) is Outcome.stored
    one = [{"t_ms": 0, "note": 60, "velocity": 80}]
    assert send("session", finish(seq=2, ref="s2", events=one)) is Outcome.stored
    assert send("session", finish(seq=3, ref="s3", events=one)) is Outcome.rate_limited
    assert len(client.get("/api/v1/sessions", headers=person.headers).json()["items"]) == 2


@pytest.mark.no_clean
def test_every_open_window_of_refusals_is_logged_when_ingest_stops(caplog):
    handler, now = limiter()
    handler._refused("hub-1")
    handler._refused("hub-1")
    now[0] += 1
    with caplog.at_level("WARNING", logger="melophos.ingest"):
        handler.report_refusals()
        assert refusal_lines(caplog) == []
        MqttIngest("127.0.0.1", 1, "u", "p", handler=handler).stop()
    line = "refused messages from hub hub-1 over its limit: 2 in the 10 s from the first"
    assert refusal_lines(caplog) == [line]
    assert handler._refusals == {}


@pytest.mark.no_clean
def test_a_refusal_after_its_hubs_window_has_closed_opens_the_next_window(caplog):
    handler, now = limiter()
    line = "refused messages from hub hub-1 over its limit: 1 in the 10 s from the first"
    with caplog.at_level("WARNING", logger="melophos.ingest"):
        handler._refused("hub-1")
        now[0] += REFUSAL_LOG_S
        # nothing has reported the first window yet, so this refusal does and opens the next
        handler._refused("hub-1")
        assert refusal_lines(caplog) == [line]
        handler.report_refusals()
        assert refusal_lines(caplog) == [line]
        now[0] += REFUSAL_LOG_S
        handler.report_refusals()
    assert refusal_lines(caplog) == [line, line]


@pytest.mark.no_clean
def test_the_ingest_supervisor_reports_closed_windows_without_waiting_for_a_message(monkeypatch):
    import app.mqtt_runner as runner

    monkeypatch.setattr(runner, "CHECK_SECONDS", 0.01)
    ticked = threading.Event()

    class Handler:
        def report_refusals(self, everything=False):
            ticked.set()

    ingest = MqttIngest("127.0.0.1", 1, "u", "p", handler=Handler())  # type: ignore[arg-type]
    monkeypatch.setattr(ingest, "thread_alive", lambda: True)
    watcher = threading.Thread(target=ingest._watch, daemon=True)
    watcher.start()
    try:
        assert ticked.wait(5)
    finally:
        ingest._stop.set()
        watcher.join(5)


def test_the_log_never_contains_the_payload(rig, caplog):
    with caplog.at_level("WARNING", logger="melophos.ingest"):
        rig.send("notes", b'{"secret":"do-not-log-me"')
    assert "do-not-log-me" not in caplog.text
    assert "bad_payload" in caplog.text


def test_a_session_still_streaming_is_not_listed_until_it_finishes(rig):
    assert rig.send("notes", notes(seq=1)) is Outcome.stored
    assert rig.client.get("/api/v1/sessions", headers=rig.person.headers).json()["items"] == []
    assert rig.send("session", finish(seq=1)) is Outcome.stored
    assert len(rig.client.get("/api/v1/sessions", headers=rig.person.headers).json()["items"]) == 1


def test_a_session_message_cannot_name_a_song_the_account_does_not_own(rig):
    other = sign_up(rig.client)
    from . import midi_writer as w

    song = rig.client.post(
        "/api/v1/songs",
        params={"title": "Theirs"},
        content=w.two_unnamed_tracks().data,
        headers={**other.headers, "Content-Type": "audio/midi"},
    ).json()
    assert rig.send("session", finish(song_id=song["id"])) is Outcome.rejected


def test_a_repeated_message_is_dropped_quietly_counted_and_never_stored_twice(rig, caplog):
    before = counter("replayed")
    assert (
        rig.send("session", finish(seq=1, events=[{"t_ms": 0, "note": 60, "velocity": 80}])) is Outcome.stored
    )
    with caplog.at_level("INFO", logger="melophos.ingest"):
        again = rig.send("session", finish(seq=1, events=[{"t_ms": 0, "note": 60, "velocity": 80}]))
    assert again is Outcome.replayed
    assert counter("replayed") == before + 1
    assert [r for r in caplog.records if r.levelname == "WARNING"] == []
    assert len(rig.client.get("/api/v1/sessions", headers=rig.person.headers).json()["items"]) == 1
    assert rig.send("status", message(boot=9, seq=1, firmware="1")) is Outcome.stored  # nothing was disturbed


# one message must never stop ingest for anyone


def test_a_far_future_start_with_a_large_offset_is_skipped_not_fatal(rig):
    """A message with started_at in the year 9999 with t_ms at its ceiling raised OverflowError out of handle."""
    body = {
        "boot": 1,
        "seq": 1,
        "session_ref": "x",
        "started_at": "9999-12-31T23:00:00Z",
        "profile_id": "p",
        "events": [{"t_ms": 21_600_000, "note": 60, "velocity": 70}],
    }
    assert rig.send("notes", body) is Outcome.bad_payload
    assert rig.send("status", message(boot=2, seq=1, firmware="1")) is Outcome.stored


@pytest.mark.parametrize(
    "when",
    ["0001-01-01T00:00:00+14:00", "1999-01-01T00:00:00Z", "9999-12-31T23:59:59Z", "2100-01-01T00:00:00Z"],
)
def test_start_times_outside_the_window_are_skipped(rig, when):
    assert rig.send("notes", {**notes(), "started_at": when}) is Outcome.bad_payload


def test_whatever_a_message_does_handle_never_raises(rig, monkeypatch):
    def boom(*args, **kwargs):
        raise OverflowError("date value out of range")

    monkeypatch.setattr(rig.handler, "_notes", boom)
    assert rig.send("notes", notes()) is Outcome.error
    assert rig.send("status", message(boot=3, seq=1, firmware="1")) is Outcome.stored


def test_http_sessions_with_unbounded_times_are_422_not_500(client):
    from .helpers import SESSION

    hub = pair(client, sign_up(client))
    for when in ["9999-12-31T23:00:00Z", "0001-01-01T00:00:00+14:00", "1900-01-01T00:00:00Z"]:
        r = client.post(
            "/api/v1/sessions",
            json={**SESSION, "started_at": when, "events": [{"t_ms": 21_600_000, "note": 60, "velocity": 1}]},
            headers=hub.headers,
        )
        assert r.status_code == 422, when
