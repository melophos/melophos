"""Sessions whose end message never comes. The hourly tidy-up closes them after 6 quiet hours, a late message is still
taken and a session closed this way keeps every rule a normal one has."""

import json
import threading
import time
from datetime import timedelta

import psycopg
import pytest

from app import ingest as ingest_module
from app.ingest import IngestHandler, Outcome
from app.store import QUIET_AFTER, QUIET_BATCH, finishing_store

from . import midi_writer
from .helpers import PASSWORD, pair, send_session, sign_up
from .test_ingest import finish, notes

OPERATOR_URL = "https://hooks.example/melophos"


def played(seq):
    """One press and its release, 250 ms of playing after the message before."""
    return [
        {"t_ms": seq * 250, "note": 60 + seq % 12, "velocity": 80},
        {"t_ms": seq * 250 + 120, "note": 60 + seq % 12, "velocity": 0},
    ]


@pytest.fixture()
def rig(client, database_url):
    person = sign_up(client)
    hub = pair(client, person)
    handler = IngestHandler(client.app.state.pool, client.app.state.store)
    store = finishing_store(client.app.state.pool)

    def send(kind, body):
        return handler.handle(f"melophos/{hub.device_id}/{kind}", json.dumps(body).encode())

    def sql(statement, *args):
        with psycopg.connect(database_url, autocommit=True) as conn:
            cursor = conn.execute(statement, args)
            return cursor.fetchall() if cursor.description else []

    def stream(count=20, ref="s1", first=1):
        # one hub numbers all its notes messages in one sequence, so a second session carries on from the first
        for seq in range(first, first + count):
            assert send("notes", notes(seq=seq, ref=ref, events=played(seq))) is Outcome.stored

    def quiet_for(span, ref="s1"):
        sql(
            "UPDATE practice_sessions SET last_message_at = now() - %s WHERE device_id = %s AND session_ref = %s",
            span,
            hub.device_id,
            ref,
        )

    def row(ref="s1"):
        [found] = sql(
            "SELECT id, ended_at, end_reason, event_count, last_message_at, started_at FROM practice_sessions"
            " WHERE device_id = %s AND session_ref = %s",
            hub.device_id,
            ref,
        )
        return dict(
            zip(
                ("id", "ended_at", "end_reason", "event_count", "last_message_at", "started_at"),
                found,
                strict=True,
            )
        )

    def listed():
        return client.get("/api/v1/sessions", headers=person.headers).json()["items"]

    def deliveries():
        return sql("SELECT end_reason, payload FROM webhook_deliveries ORDER BY created_at, end_reason")

    return type(
        "Rig",
        (),
        {
            "client": client,
            "person": person,
            "hub": hub,
            "handler": handler,
            "store": store,
            "send": staticmethod(send),
            "sql": staticmethod(sql),
            "stream": staticmethod(stream),
            "quiet_for": staticmethod(quiet_for),
            "row": staticmethod(row),
            "listed": staticmethod(listed),
            "deliveries": staticmethod(deliveries),
        },
    )


def stored_events(rig):
    [[count]] = rig.sql("SELECT stored_events FROM users WHERE email = %s", rig.person.email)
    return count


def test_a_session_whose_end_message_never_came_is_closed_shown_and_deletable_after_6_quiet_hours(rig):
    rig.stream()  # 20 notes messages and then nothing: the hub lost power before its end message
    session_id = str(rig.row()["id"])
    assert rig.listed() == []
    assert rig.client.get(f"/api/v1/sessions/{session_id}", headers=rig.person.headers).status_code == 404
    assert stored_events(rig) == 40  # counted against the account all the same
    rig.quiet_for(QUIET_AFTER + timedelta(minutes=1))
    assert rig.store.close_quiet() == 1
    [shown] = rig.listed()
    assert shown["id"] == session_id
    assert (shown["end_reason"], shown["mode"], shown["song_id"], shown["score_state"]) == (
        "quiet",
        None,
        None,
        "none",
    )
    assert shown["summary"]["notes_played"] == 20
    closed = rig.row()
    # ended at its last event, as its own end message would have ended it. Its length runs from the first press
    assert shown["summary"]["duration_ms"] == 20 * 250 + 120 - 250
    assert closed["ended_at"] - closed["started_at"] == timedelta(milliseconds=20 * 250 + 120 - 250)
    got = rig.client.get(f"/api/v1/sessions/{session_id}", headers=rig.person.headers)
    assert got.status_code == 200 and got.json()["end_reason"] == "quiet"
    events = rig.client.get(f"/api/v1/sessions/{session_id}/events", headers=rig.person.headers).json()[
        "items"
    ]
    assert len(events) == 40
    assert rig.client.delete(f"/api/v1/sessions/{session_id}", headers=rig.person.headers).status_code == 204
    assert rig.listed() == [] and stored_events(rig) == 0
    assert rig.sql("SELECT count(*) FROM note_events")[0][0] == 0


def test_a_session_with_a_message_inside_6_hours_stays_open_and_a_finished_one_is_left_alone(rig):
    rig.stream(3, ref="open")
    rig.stream(2, ref="done", first=4)
    assert rig.send("session", finish(seq=1, ref="done")) is Outcome.stored
    posted = send_session(rig.client, rig.hub)
    rig.quiet_for(QUIET_AFTER - timedelta(minutes=1), ref="open")
    rig.quiet_for(QUIET_AFTER + timedelta(days=1), ref="done")
    assert rig.store.close_quiet() == 0
    assert rig.row("open")["ended_at"] is None
    assert rig.row("done")["end_reason"] == "message"
    assert posted["end_reason"] == "message"  # a session posted whole over HTTP ended with its own message


def test_the_tidy_up_closes_one_round_at_a_time_the_longest_quiet_first(rig):
    rig.sql(
        "INSERT INTO practice_sessions (device_id, session_ref, profile_id, started_at, last_message_at)"
        " SELECT %s, 'r' || g, 'piano-88', now() - interval '1 day', now() - %s - g * interval '1 minute'"
        " FROM generate_series(1, %s) g",
        rig.hub.device_id,
        QUIET_AFTER,
        QUIET_BATCH + 1,
    )
    assert rig.store.close_quiet() == QUIET_BATCH
    [[still_open]] = rig.sql("SELECT session_ref FROM practice_sessions WHERE ended_at IS NULL")
    assert still_open == "r1"  # the one with the shortest quiet waits for the next round
    assert rig.store.close_quiet() == 1
    assert rig.store.close_quiet() == 0


def test_late_notes_open_a_quiet_session_again_and_its_end_message_closes_it_as_message(rig):
    rig.client.app.state.webhooks.ensure_operator(OPERATOR_URL, "a-long-enough-operator-secret")
    song = rig.client.post(
        "/api/v1/songs",
        params={"title": "Late"},
        content=midi_writer.two_unnamed_tracks().data,
        headers={**rig.person.headers, "Content-Type": "audio/midi"},
    ).json()
    rig.stream(1)
    rig.quiet_for(QUIET_AFTER + timedelta(minutes=1))
    assert rig.store.close_quiet() == 1
    assert [(reason, payload["end_reason"]) for reason, payload in rig.deliveries()] == [("quiet", "quiet")]
    # the hub's held-up messages arrive: more notes open it again, out of the list
    assert rig.send("notes", notes(seq=2, events=played(2))) is Outcome.stored
    reopened = rig.row()
    assert (reopened["ended_at"], reopened["end_reason"], reopened["event_count"]) == (None, None, 4)
    assert rig.listed() == []
    # and its end message closes it with what only that message knows
    assert rig.send("session", finish(seq=1, mode="melody", song_id=song["id"])) is Outcome.stored
    [shown] = rig.listed()
    assert (shown["end_reason"], shown["mode"], shown["song_id"]) == ("message", "melody", song["id"])
    assert shown["summary"]["notes_played"] == 2
    assert shown["score_state"] == "pending"  # the finish hooks ran again, so scoring is queued
    assert [(reason, payload["end_reason"]) for reason, payload in rig.deliveries()] == [
        ("quiet", "quiet"),
        ("message", "message"),
    ]
    # a session its own message closed takes nothing more
    assert rig.send("notes", notes(seq=3, events=played(3))) is Outcome.rejected
    assert rig.send("session", finish(seq=2)) is Outcome.rejected


def test_a_late_end_message_alone_closes_a_quiet_session_as_message(rig):
    rig.stream(2)
    rig.quiet_for(QUIET_AFTER + timedelta(minutes=1))
    assert rig.store.close_quiet() == 1
    assert rig.send("session", finish(seq=1, mode="free")) is Outcome.stored
    [shown] = rig.listed()
    assert (shown["end_reason"], shown["mode"], shown["summary"]["notes_played"]) == ("message", "free", 2)


def test_a_late_message_that_meets_the_tidy_up_waits_for_it_then_opens_the_session_again(rig):
    rig.client.app.state.webhooks.ensure_operator(OPERATOR_URL, "a-long-enough-operator-secret")
    rig.stream(1)
    rig.quiet_for(QUIET_AFTER + timedelta(minutes=1))
    session_id = rig.row()["id"]
    outcome: list[Outcome] = []
    late = threading.Thread(target=lambda: outcome.append(rig.send("notes", notes(seq=2, events=played(2)))))
    with rig.client.app.state.pool.connection() as conn, conn.transaction():
        assert (
            rig.store.close_if_quiet(conn, session_id) is True
        )  # the tidy-up holds the row, not yet committed
        late.start()
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline and not rig.sql(
            "SELECT 1 FROM pg_stat_activity WHERE wait_event_type = 'Lock' AND datname = current_database()"
        ):
            time.sleep(0.05)
        assert late.is_alive() and outcome == []  # the message waits for the row instead of skipping it
    late.join(10)
    assert outcome == [Outcome.stored]
    after = rig.row()
    # the close went through and was posted, then the late message opened the session again with its notes
    assert (after["ended_at"], after["end_reason"], after["event_count"]) == (None, None, 4)
    assert [reason for reason, _payload in rig.deliveries()] == ["quiet"]
    assert rig.store.close_quiet() == 0  # its quiet starts again from that message


def test_the_tidy_up_skips_a_session_a_message_is_holding_without_waiting(rig, database_url):
    rig.stream(1)
    rig.quiet_for(QUIET_AFTER + timedelta(minutes=1))
    session_id = rig.row()["id"]
    with psycopg.connect(database_url) as holder:
        holder.execute("SELECT 1 FROM practice_sessions WHERE id = %s FOR UPDATE", (session_id,))
        began = time.monotonic()
        assert rig.store.close_quiet() == 0
        assert time.monotonic() - began < 5
        holder.rollback()
    assert rig.store.close_quiet() == 1  # the next round closes it, since no message came after all


def test_a_message_between_the_pick_and_the_close_keeps_the_session_open(rig):
    rig.stream(1)
    rig.quiet_for(QUIET_AFTER + timedelta(minutes=1))
    session_id = rig.row()["id"]
    rig.quiet_for(timedelta(0))  # a message came after the round picked the session
    with rig.client.app.state.pool.connection() as conn, conn.transaction():
        assert rig.store.close_if_quiet(conn, session_id) is False
    assert rig.row()["ended_at"] is None


@pytest.mark.parametrize("limit", ["MAX_EVENTS_PER_ACCOUNT", "MAX_SESSION_EVENTS"])
def test_late_notes_for_a_quiet_session_keep_to_the_event_limits(rig, monkeypatch, limit):
    rig.stream(1)
    rig.quiet_for(QUIET_AFTER + timedelta(minutes=1))
    assert rig.store.close_quiet() == 1
    monkeypatch.setattr(ingest_module, limit, 3)
    assert rig.send("notes", notes(seq=2, events=played(2))) is Outcome.rejected
    kept = rig.row()  # refused whole: the session stays closed as it was
    assert (kept["end_reason"], kept["event_count"]) == ("quiet", 2)
    assert stored_events(rig) == 2


def test_a_quiet_session_goes_with_its_hub_and_with_its_account(rig):
    rig.stream(1)
    rig.quiet_for(QUIET_AFTER + timedelta(minutes=1))
    assert rig.store.close_quiet() == 1
    other = pair(rig.client, rig.person)
    assert (
        rig.client.delete(f"/api/v1/devices/{rig.hub.device_id}", headers=rig.person.headers).status_code
        == 204
    )
    assert rig.listed() == [] and stored_events(rig) == 0
    handler = IngestHandler(rig.client.app.state.pool, rig.client.app.state.store)
    body = json.dumps(notes(seq=1, ref="o1", events=played(1))).encode()
    assert handler.handle(f"melophos/{other.device_id}/notes", body) is Outcome.stored
    rig.sql("UPDATE practice_sessions SET last_message_at = now() - %s", QUIET_AFTER + timedelta(minutes=1))
    assert rig.store.close_quiet() == 1
    gone = rig.client.request(
        "DELETE", "/api/v1/auth/account", json={"password": PASSWORD}, headers=rig.person.headers
    )
    assert gone.status_code == 204
    assert rig.sql("SELECT count(*) FROM practice_sessions")[0][0] == 0


def test_the_delivery_of_a_quiet_finish_is_purged_with_the_rest(rig):
    rig.client.app.state.webhooks.ensure_operator(OPERATOR_URL, "a-long-enough-operator-secret")
    rig.stream(1)
    rig.quiet_for(QUIET_AFTER + timedelta(minutes=1))
    assert rig.store.close_quiet() == 1
    rig.sql("UPDATE webhook_deliveries SET state = 'delivered', created_at = now() - interval '31 days'")
    assert rig.client.app.state.accounts.purge_expired()["webhook_deliveries"] == 1
    assert rig.deliveries() == []


def test_the_worker_finishes_a_session_with_the_same_hooks_as_the_api(client):
    assert finishing_store(client.app.state.pool).finish_hooks == client.app.state.store.finish_hooks


def test_a_session_from_before_the_end_reason_reads_as_message_and_the_rule_holds(rig):
    """Whatever writes ended_at, the reason follows it, so an old writer cannot leave an ended session without one."""
    rig.stream(1)
    rig.sql("UPDATE practice_sessions SET ended_at = now()")
    assert rig.row()["end_reason"] == "message"
    rig.sql("UPDATE practice_sessions SET ended_at = NULL")
    assert rig.row()["end_reason"] is None
    with pytest.raises(psycopg.errors.CheckViolation):
        rig.sql("UPDATE practice_sessions SET ended_at = now(), end_reason = 'ended'")
