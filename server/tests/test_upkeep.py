"""The hourly tidy-up, password rehashing, what a sign-in stores, CORS with Retry-After, an HTTP session naming
another account's song and the worker's wiring (issue 158)."""

import signal
import threading
import uuid
from datetime import UTC, datetime, timedelta
from pathlib import Path

import psycopg
import pytest
from argon2 import PasswordHasher

from .helpers import PASSWORD, SESSION, pair, send_session, sign_up


def rows(database_url, sql, *args):
    with psycopg.connect(database_url) as conn:
        return conn.execute(sql, args).fetchall()


def run(database_url, sql, *args):
    with psycopg.connect(database_url, autocommit=True) as conn:
        conn.execute(sql, args)


# the tidy-up


def test_purge_expired_removes_only_what_is_long_dead(client, database_url):
    person = sign_up(client)
    user = uuid.UUID(person.id)
    for label, expires, revoked in [
        ("live", "now() + interval '1 day'", "NULL"),
        ("expired-a-day-ago", "now() - interval '1 day'", "NULL"),
        ("expired-6-days-ago", "now() - interval '6 days'", "NULL"),
        ("expired-8-days-ago", "now() - interval '8 days'", "NULL"),
        ("revoked-a-week-ago", "now() + interval '1 day'", "now() - interval '7 days'"),
        ("revoked-29-days-ago", "now() + interval '1 day'", "now() - interval '29 days'"),
        ("revoked-31-days-ago", "now() + interval '1 day'", "now() - interval '31 days'"),
    ]:
        run(
            database_url,
            "INSERT INTO auth_sessions (user_id, token_hash, expires_at, revoked_at, user_agent)"
            f" VALUES (%s, %s, {expires}, {revoked}, %s)",
            user,
            uuid.uuid4().bytes,
            label,
        )
    run(
        database_url,
        "INSERT INTO known_addresses (user_id, addr, last_at) VALUES (%s, 'old', now() - interval '91 days')",
        user,
    )
    run(
        database_url,
        "INSERT INTO known_addresses (user_id, addr, last_at) VALUES (%s, 'recent', now() - interval '89 days')",
        user,
    )
    hub = pair(client, person)
    sessions = [
        send_session(client, hub, started_at=(datetime.now(UTC) - timedelta(hours=i + 1)).isoformat())["id"]
        for i in range(5)
    ]
    endpoint = uuid.uuid4()
    run(
        database_url,
        "INSERT INTO webhook_endpoints (id, owner_id, url, secret_enc) VALUES (%s, %s, 'https://example.test/', '\\x00')",
        endpoint,
        user,
    )
    for session, state, age in zip(
        sessions,
        ["delivered", "failed", "cancelled", "pending", "delivered"],
        ["31 days", "31 days", "31 days", "31 days", "29 days"],
        strict=True,
    ):
        run(
            database_url,
            "INSERT INTO webhook_deliveries (endpoint_id, session_id, payload, state, created_at)"
            " VALUES (%s, %s, '{}', %s, now() - %s::interval)",
            endpoint,
            session,
            state,
            age,
        )

    report = client.app.state.accounts.purge_expired()

    assert report == {"auth_sessions": 2, "webhook_deliveries": 3}
    left = {r[0] for r in rows(database_url, "SELECT user_agent FROM auth_sessions WHERE user_id = %s", user)}
    # the sign-in sign_up made is live too
    assert {
        "live",
        "expired-a-day-ago",
        "expired-6-days-ago",
        "revoked-a-week-ago",
        "revoked-29-days-ago",
    } <= left
    assert not {"expired-8-days-ago", "revoked-31-days-ago"} & left
    # the address sign_up signed in from was seen just now, so it stays too
    assert {
        r[0] for r in rows(database_url, "SELECT addr FROM known_addresses WHERE user_id = %s", user)
    } == {"recent", "testclient"}
    kept = rows(
        database_url,
        "SELECT state, created_at > now() - interval '30 days' FROM webhook_deliveries ORDER BY state",
    )
    assert kept == [("delivered", True), ("pending", False)]
    # a second run finds nothing more
    assert client.app.state.accounts.purge_expired() == {"auth_sessions": 0, "webhook_deliveries": 0}


def test_the_rate_limiter_purge_keeps_the_last_day(client, database_url):
    run(database_url, "INSERT INTO rate_events (bucket, at) VALUES ('old', now() - interval '25 hours')")
    run(database_url, "INSERT INTO rate_events (bucket, at) VALUES ('day', now() - interval '23 hours')")
    run(database_url, "INSERT INTO rate_events (bucket) VALUES ('now')")
    assert client.app.state.limiter.purge() == 1
    assert {r[0] for r in rows(database_url, "SELECT bucket FROM rate_events")} == {"day", "now"}


# what a sign-in stores


def test_a_sign_in_rehashes_a_password_stored_with_weaker_settings(client, database_url):
    from app.security import PasswordService

    person = sign_up(client)
    weak = PasswordHasher(memory_cost=8, time_cost=1, parallelism=1).hash(PASSWORD)
    run(database_url, "UPDATE users SET password_hash = %s WHERE id = %s", weak, uuid.UUID(person.id))
    # the client's app is this test's own, so its password service is simply replaced. monkeypatch cannot put back
    # a value Starlette keeps in the state's own dict
    client.app.state.passwords = PasswordService(16, 2)
    answer = client.post("/api/v1/auth/signin", json={"email": person.email, "password": PASSWORD})
    assert answer.status_code == 200
    stored = rows(database_url, "SELECT password_hash FROM users WHERE id = %s", uuid.UUID(person.id))[0][0]
    assert stored != weak and "m=16,t=2" in stored
    assert PasswordHasher().verify(stored, PASSWORD)
    # a wrong password never rewrites the hash
    client.app.state.passwords = PasswordService(32, 2)
    assert (
        client.post("/api/v1/auth/signin", json={"email": person.email, "password": "wrong one"}).status_code
        == 401
    )
    assert (
        rows(database_url, "SELECT password_hash FROM users WHERE id = %s", uuid.UUID(person.id))[0][0]
        == stored
    )


def test_a_sign_in_with_current_settings_keeps_its_hash(client, database_url):
    person = sign_up(client)
    before = rows(database_url, "SELECT password_hash FROM users WHERE id = %s", uuid.UUID(person.id))[0][0]
    assert (
        client.post("/api/v1/auth/signin", json={"email": person.email, "password": PASSWORD}).status_code
        == 200
    )
    assert (
        rows(database_url, "SELECT password_hash FROM users WHERE id = %s", uuid.UUID(person.id))[0][0]
        == before
    )


def test_the_user_agent_is_cut_to_200_characters_and_an_empty_one_is_null(client, database_url):
    person = sign_up(client)
    for agent in ["a" * 500, "b" * 200, ""]:
        client.post(
            "/api/v1/auth/signin",
            json={"email": person.email, "password": PASSWORD},
            headers={"User-Agent": agent},
        )
    stored = [
        r[0]
        for r in rows(
            database_url,
            "SELECT user_agent FROM auth_sessions WHERE user_id = %s ORDER BY created_at DESC LIMIT 3",
            uuid.UUID(person.id),
        )
    ]
    assert sorted(stored, key=str) == sorted(["a" * 200, "b" * 200, None], key=str)


# CORS


def test_cors_answers_a_listed_origin_and_refuses_any_other(client):
    asked = {"Access-Control-Request-Method": "POST", "Access-Control-Request-Headers": "Authorization"}
    listed = client.options("/api/v1/auth/signin", headers={"Origin": "http://localhost:5173", **asked})
    assert listed.status_code == 200
    assert listed.headers["access-control-allow-origin"] == "http://localhost:5173"
    other = client.options("/api/v1/auth/signin", headers={"Origin": "https://evil.example", **asked})
    assert other.status_code == 400
    assert "access-control-allow-origin" not in other.headers
    # a simple request from an unlisted origin is answered without the header, so the browser keeps the body from it
    plain = client.get("/health", headers={"Origin": "https://evil.example"})
    assert "access-control-allow-origin" not in plain.headers
    assert (
        client.get("/health", headers={"Origin": "http://localhost:5173"}).headers[
            "access-control-allow-origin"
        ]
        == "http://localhost:5173"
    )


def test_a_listed_origin_can_read_retry_after_on_a_429_and_a_503(client, monkeypatch):
    from app.security import Busy, PasswordService

    listed, unlisted = "http://localhost:5173", "https://evil.example"
    sign_up(client, "slow@example.test")
    wrong = {"email": "slow@example.test", "password": "not the password"}
    # five wrong passwords use the budget of one account and address, so the next answers are 429
    for _ in range(5):
        assert client.post("/api/v1/auth/signin", json=wrong).status_code == 401
    answers = [
        client.post("/api/v1/auth/signin", json=wrong, headers={"Origin": o}) for o in (listed, unlisted)
    ]

    def busy(*_args, **_kwargs):
        raise Busy

    # a password check that finds every hashing place taken answers 503
    monkeypatch.setattr(PasswordService, "verify", busy)
    fresh = {"email": "busy@example.test", "password": PASSWORD}
    answers += [
        client.post("/api/v1/auth/signin", json=fresh, headers={"Origin": o}) for o in (listed, unlisted)
    ]
    assert [a.status_code for a in answers] == [429, 429, 503, 503]
    for answer, origin in zip(answers, [listed, unlisted, listed, unlisted], strict=True):
        assert answer.headers["retry-after"]
        if origin == listed:
            assert answer.headers["access-control-allow-origin"] == listed
            assert "retry-after" in answer.headers["access-control-expose-headers"].lower()
        else:
            # nothing lets an unlisted origin read the answer. Starlette names the exposed headers in every answer to
            # a request with an Origin header, which gives nothing without Access-Control-Allow-Origin
            assert "access-control-allow-origin" not in answer.headers
            assert "access-control-allow-credentials" not in answer.headers


# a session naming a song from another account


def test_an_http_session_naming_another_accounts_song_is_422_and_stores_nothing(client, database_url):
    from .test_scoring import SCALE
    from .test_songs import MIDI

    owner, other = sign_up(client), sign_up(client)
    song = client.post(
        "/api/v1/songs", params={"title": "Mine"}, content=SCALE, headers={**owner.headers, **MIDI}
    ).json()
    hub = pair(client, other)
    answer = client.post("/api/v1/sessions", json={**SESSION, "song_id": song["id"]}, headers=hub.headers)
    assert answer.status_code == 422
    assert "song" in answer.json()["detail"]
    assert client.get("/api/v1/sessions", headers=other.headers).json()["items"] == []
    assert rows(database_url, "SELECT count(*) FROM practice_sessions")[0][0] == 0
    # the same hub with no song is stored, so the refusal was about the song alone
    assert send_session(client, hub)["song_id"] is None


# the worker


@pytest.fixture()
def worker_env(monkeypatch, settings, tmp_path):
    monkeypatch.setenv("DATABASE_URL", settings.database_url)
    monkeypatch.setenv("SECRET_KEY", settings.secret_key)
    monkeypatch.setenv("ALLOW_STAND_IN_SCORER", "true")
    monkeypatch.setenv("ALLOW_PRIVILEGED_DATABASE", "true")
    monkeypatch.setenv("MQTT_HOST", "")
    monkeypatch.setenv("WORKER_HEARTBEAT_DIR", str(tmp_path))
    return tmp_path


def test_build_loops_wires_four_loops_and_the_tidy_up_calls_every_purge(worker_env, client, monkeypatch):
    from app.accounts import AccountStore
    from app.security import RateLimiter
    from app.store import PgSessionStore
    from worker import main as worker_main

    called = []
    monkeypatch.setattr(AccountStore, "purge_unclaimed", lambda self: called.append("unclaimed") or [])
    monkeypatch.setattr(PgSessionStore, "close_quiet", lambda self: called.append("quiet") or 0)
    monkeypatch.setattr(AccountStore, "purge_expired", lambda self: called.append("expired") or {})
    monkeypatch.setattr(RateLimiter, "purge", lambda self: called.append("limiter") or 0)
    monkeypatch.setattr(worker_main, "fail_stuck", lambda pool, *minutes: called.append("stuck"))
    loops = worker_main.build_loops(client.app.state.pool)
    assert [(name, idle) for name, _, idle in loops] == [
        ("webhooks", worker_main.IDLE_SECONDS),
        ("imports", worker_main.IDLE_SECONDS),
        ("scoring", worker_main.IDLE_SECONDS),
        ("tidy", worker_main.TIDY_EVERY),
    ]
    work = dict((name, fn) for name, fn, _ in loops)
    assert work["tidy"]() is False
    assert called == ["unclaimed", "quiet", "limiter", "expired", "stuck"]
    # with nothing queued the three working loops report that they found nothing
    assert (work["webhooks"](), work["imports"](), work["scoring"]()) == (False, False, False)


def test_the_scoring_loop_scores_a_waiting_session(worker_env, client):
    from worker import main as worker_main

    from .test_scoring import SCALE, played
    from .test_songs import MIDI, run_worker

    person = sign_up(client)
    song = client.post(
        "/api/v1/songs", params={"title": "Scale"}, content=SCALE, headers={**person.headers, **MIDI}
    ).json()
    run_worker(client)
    hub = pair(client, person)
    stored = send_session(client, hub, song_id=song["id"], events=played())
    work = {name: fn for name, fn, _ in worker_main.build_loops(client.app.state.pool)}
    assert work["scoring"]() is True
    body = client.get(f"/api/v1/sessions/{stored['id']}", headers=person.headers).json()
    assert body["score_state"] == "scored" and body["accuracy"] is not None


def test_a_loop_that_raises_is_logged_and_goes_on(worker_env, caplog):
    from worker import main as worker_main

    calls = []
    waits = []

    class Watched(threading.Event):
        def wait(self, timeout=None):
            waits.append((len(calls), timeout))
            return super().wait(timeout)

    stop = Watched()

    def flaky() -> bool:
        calls.append(1)
        if len(calls) == 1:
            raise RuntimeError("boom")
        if len(calls) == 3:
            stop.set()
        return False

    worker_main.loop("scoring", flaky, stop, once=False, idle=0.01)
    assert len(calls) == 3
    # a round whose work raised counts as idle, so the loop waits before it tries again
    assert waits[0] == (1, 0.01)
    assert "scoring loop failed, carrying on" in caplog.text
    assert (worker_env / "melophos-worker-scoring").is_file()


def test_a_busy_loop_goes_straight_on_and_an_idle_one_waits(worker_env):
    from worker import main as worker_main

    rounds = []
    waits = []

    class Watched(threading.Event):
        def wait(self, timeout=None):
            waits.append((len(rounds), timeout))
            self.set()
            return True

    stop = Watched()

    def work() -> bool:
        rounds.append(1)
        if len(rounds) == 4:
            # only reached when the idle third round did not wait. Stopping here makes that a failure below, not a
            # loop that never ends
            stop.set()
            return False
        return len(rounds) < 3

    worker_main.loop("webhooks", work, stop, once=False, idle=7.0)
    # the two busy rounds went straight on and only the third, which found nothing, waited
    assert waits == [(3, 7.0)]


def test_run_once_goes_round_every_loop_and_writes_the_heartbeats(
    worker_env, client, database_url, monkeypatch
):
    from worker import main as worker_main

    handlers = (signal.getsignal(signal.SIGINT), signal.getsignal(signal.SIGTERM))
    # run() is called on pytest's main thread here, where its handlers would take Ctrl-C for the rest of the session
    monkeypatch.setattr(worker_main.signal, "signal", lambda *args: None)
    # only the tidy-up removes a rate row older than a day and it writes no heartbeat, so this shows that it ran
    run(database_url, "INSERT INTO rate_events (bucket, at) VALUES ('stale', now() - interval '25 hours')")
    assert not worker_main.worker_is_alive(Path(worker_env))
    worker_main.run(once=True)
    assert worker_main.worker_is_alive(Path(worker_env))
    assert sorted(p.name for p in Path(worker_env).iterdir()) == [
        "melophos-worker-imports",
        "melophos-worker-scoring",
        "melophos-worker-webhooks",
    ]
    assert rows(database_url, "SELECT bucket FROM rate_events WHERE bucket = 'stale'") == []
    assert (signal.getsignal(signal.SIGINT), signal.getsignal(signal.SIGTERM)) == handlers


def test_run_refuses_to_start_with_a_weak_secret(worker_env, monkeypatch):
    from worker import main as worker_main

    monkeypatch.setenv("SECRET_KEY", "short")
    monkeypatch.setattr(worker_main.signal, "signal", lambda *args: None)
    with pytest.raises(RuntimeError, match="SECRET_KEY"):
        worker_main.run(once=True)
