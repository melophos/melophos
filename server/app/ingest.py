"""MQTT ingestion: every message from a hub is checked, then stored or skipped and counted.

A bad message never raises out of `handle`, because one broken hub must not stop the others. Each outcome
increments `melophos_mqtt_messages_total{outcome=...}` and is logged without the payload.

Who may publish is enforced twice. The broker's rules only let a hub publish under `melophos/<its own id>/`
(see broker.py). The server then also requires the id in the topic to be a paired device, so a broker
misconfiguration alone cannot store data under an id nobody owns.

Replays: every message carries (boot, seq). The server keeps the newest pair accepted per device and kind and
accepts a message only if its pair is strictly greater. A repeat from QoS 1 redelivery, an old message resent
by someone who captured it and a reordered message all fail that test and are counted as `replayed`.
"""

import logging
import threading
import time
from collections import OrderedDict
from collections.abc import Callable
from enum import StrEnum
from uuid import UUID

import psycopg
from prometheus_client import Counter
from pydantic import ValidationError

from .commands import ACK_MAX_BYTES, BadReply, CommandStore, parse_reply
from .db import Pool, Row
from .mqtt import (
    ACK_KIND,
    MAX_BYTES,
    MAX_SESSION_EVENTS,
    MODELS,
    NotesMessage,
    SessionMessage,
    StatusMessage,
    parse_topic,
)
from .routers import sessions as sessions_route
from .security import RateLimiter
from .store import (
    MAX_EVENTS_PER_ACCOUNT,
    PgSessionStore,
    finalise_session,
    insert_events,
    song_belongs_to_device_owner,
    stored_events,
)

log = logging.getLogger("melophos.ingest")

MESSAGES = Counter("melophos_mqtt_messages_total", "Hub messages by outcome", ["outcome"])

MAX_BOOT_JUMP = 1000  # power-ups between two messages. A hub is not switched on a thousand times unseen
MAX_FIRST_BOOT = 1_000_000
# a hub's allowance is a token bucket on the server's own clock. A playing hub sends about 4 messages a second and a
# hub pacing itself sends one every 110 ms, so 10 a second on average leaves room for both. A hub that has been quiet
# may send up to MESSAGE_CREDIT at once, which is what the broker hands over when the server comes back from an
# outage: about 10 minutes of playing at 4 a second. Only time without messages from that hub earns credit, so nothing
# a hub writes in a message (a time, a counter) can buy more. The broker keeps at most 20 000 messages for the server
# and every hub shares that queue, so the credit stays well under it: eight hubs spending all of theirs at once would
# fill it
MESSAGE_RATE = 10.0  # messages a second from one hub, on average
MESSAGE_CREDIT = 2_400  # messages a hub that has been quiet may send at once
# the session message ends a session and without it nothing stored for the session is shown, so it never spends the
# allowance above. It has its own, the hourly allowance for new sessions (SESSIONS_PER_HOUR in routers/sessions.py),
# so a hub can end every session it may start
SESSION_CREDIT = 120
SESSION_RATE = SESSION_CREDIT / 3600  # session messages a second, on average
REFUSAL_LOG_S = 10.0  # one log line for a hub in this long, however many of its messages were refused
MAX_TRACKED_DEVICES = 10_000


class Outcome(StrEnum):
    stored = "stored"
    bad_topic = "bad_topic"
    too_large = "too_large"
    unknown_device = "unknown_device"
    rate_limited = "rate_limited"
    bad_payload = "bad_payload"
    replayed = "replayed"
    rejected = "rejected"
    error = "error"


class _Reject(Exception):
    def __init__(self, outcome: Outcome, why: str) -> None:
        super().__init__(why)
        self.outcome, self.why = outcome, why


def _printable(text: str) -> str:
    return "".join(c if c.isprintable() else "?" for c in text)[:80]


def _log_refusals(device_id: str, count: int) -> None:
    log.warning(
        "refused messages from hub %s over its limit: %d in the %.0f s from the first",
        device_id,
        count,
        REFUSAL_LOG_S,
    )


class IngestHandler:
    def __init__(
        self, pool: Pool, store: PgSessionStore, clock: Callable[[], float] = time.monotonic
    ) -> None:
        self._pool = pool
        self._store = store
        self._clock = clock
        # the buckets, newest use last: hub id (and "/session" for the session message's own) to credit and when
        self._recent: OrderedDict[str, tuple[float, float]] = OrderedDict()
        # hub id to when its window of refusals opened and how many it holds, oldest window first. The ingest
        # supervisor reports closed windows from its own thread, so the lock keeps the two from losing a count
        self._refusals: dict[str, tuple[float, int]] = {}
        self._refusals_lock = threading.Lock()
        self._limiter = RateLimiter(pool)

    def handle(self, topic: str, payload: bytes) -> Outcome:
        try:
            outcome, why = self._handle(topic, payload)
        except Exception as error:
            # whatever one message does, the loop that called this must carry on for every other hub
            outcome, why = Outcome.error, type(error).__name__
        MESSAGES.labels(outcome=outcome.value).inc()
        self.report_refusals()
        if outcome is Outcome.replayed:
            # a repeat is normal with QoS 1 redelivery, so it is counted and noted at info level only
            log.info("dropped a repeated hub message topic=%r", _printable(topic))
        elif outcome not in (Outcome.stored, Outcome.rate_limited):
            # a refusal over the limit is logged once for the hub's window by report_refusals, not each time
            log.warning(
                "skipped hub message: %s (%s) topic=%r size=%d",
                outcome.value,
                why,
                _printable(topic),
                len(payload),
            )
        return outcome

    def _handle(self, topic: str, payload: bytes) -> tuple[Outcome, str]:
        parsed = parse_topic(topic)
        if parsed is None:
            return Outcome.bad_topic, "topic is not melophos/<device>/<kind>"
        limit = ACK_MAX_BYTES if parsed.kind == ACK_KIND else MAX_BYTES[parsed.kind]
        if len(payload) > limit:
            return Outcome.too_large, f"over {limit} bytes"
        if self._limited(parsed.device_id, parsed.kind):
            self._refused(parsed.device_id)
            return Outcome.rate_limited, "too many messages from this device"
        try:
            owner = self._paired_owner(parsed.device_id)
            if owner is None:
                return Outcome.unknown_device, "no paired device has this id"
            if parsed.kind == ACK_KIND:
                return self._ack(parsed.device_id, payload)
            try:
                message = MODELS[parsed.kind].model_validate_json(payload)
            except ValidationError as error:
                first = error.errors()[0]
                return Outcome.bad_payload, f"{'.'.join(str(p) for p in first['loc'])}: {first['type']}"
            with self._pool.connection() as conn, conn.transaction():
                # one message of a device at a time across every server process, so two processes sharing the
                # subscription cannot deadlock on the same session
                conn.execute("SELECT pg_advisory_xact_lock(hashtextextended(%s, 8))", (parsed.device_id,))
                if not self._newer(conn, parsed.device_id, parsed.kind, message.boot, message.seq):
                    return Outcome.replayed, "boot and seq are not newer than the last accepted message"
                if isinstance(message, NotesMessage):
                    self._notes(conn, parsed.device_id, message)
                elif isinstance(message, SessionMessage):
                    self._session(conn, parsed.device_id, message)
                elif isinstance(message, StatusMessage):
                    self._status(conn, parsed.device_id, message)
                conn.execute("UPDATE devices SET last_seen_at = now() WHERE id = %s", (parsed.device_id,))
        except _Reject as reject:
            return reject.outcome, reject.why
        except (psycopg.Error, OSError) as error:
            return Outcome.error, type(error).__name__
        return Outcome.stored, ""

    def _ack(self, device_id: str, payload: bytes) -> tuple[Outcome, str]:
        """A hub's reply to a relayed command. Stored once against a command this server sent to this hub."""
        try:
            reply = parse_reply(payload)
        except BadReply as error:
            return Outcome.bad_payload, str(error)
        with self._pool.connection() as conn, conn.transaction():
            if not CommandStore.answer(conn, device_id, reply):
                # a second copy of a reply after a lost acknowledgement is normal with QoS 1. A reply to a command
                # this hub was never sent or one long past its expiry is counted the same way and stores nothing
                return Outcome.replayed, "no command of this hub is waiting for this reply"
            conn.execute("UPDATE devices SET last_seen_at = now() WHERE id = %s", (device_id,))
        return Outcome.stored, ""

    def _limited(self, device_id: str, kind: str = "notes") -> bool:
        """True when this message is over the hub's allowance and must be skipped. Each message spends one from the
        hub's bucket, which fills at the rate above on the server's clock, never past its credit. A bucket starts
        full, when the server starts and for a hub it has not seen lately. The session message has a bucket of its
        own. The oldest buckets are forgotten past MAX_TRACKED_DEVICES, so memory stays bounded."""
        now = self._clock()
        key, rate, credit = (
            (f"{device_id}/session", SESSION_RATE, SESSION_CREDIT)
            if kind == "session"
            else (device_id, MESSAGE_RATE, MESSAGE_CREDIT)
        )
        held = self._recent.pop(key, None)
        tokens = credit if held is None else min(credit, held[0] + (now - held[1]) * rate)
        over = tokens < 1
        self._recent[key] = (tokens if over else tokens - 1, now)
        while len(self._recent) > MAX_TRACKED_DEVICES:
            self._recent.popitem(last=False)
        return over

    def _refused(self, device_id: str) -> None:
        with self._refusals_lock:
            now = self._clock()
            started, count = self._refusals.get(device_id, (now, 0))
            if now - started >= REFUSAL_LOG_S:
                # the hub's last window has closed without a report yet, so it is reported and this opens the next
                del self._refusals[device_id]
                _log_refusals(device_id, count)
                started, count = now, 0
            self._refusals[device_id] = (started, count + 1)

    def report_refusals(self, everything: bool = False) -> None:
        """One warning for each hub whose window of refusals has closed, with how many it held. It runs after every
        message and on the ingest supervisor's tick, so a line comes within seconds of its window closing. When
        ingest stops it runs with `everything`, so no count is left unlogged."""
        with self._refusals_lock:
            now = self._clock()
            while self._refusals:
                device_id, (started, count) = next(iter(self._refusals.items()))
                if not everything and now - started < REFUSAL_LOG_S:
                    break  # windows are kept in the order they opened, so every later one is still open
                del self._refusals[device_id]
                _log_refusals(device_id, count)

    def _paired_owner(self, device_id: str) -> UUID | None:
        with self._pool.connection() as conn:
            row = conn.execute(
                "SELECT owner_id FROM devices WHERE id = %s AND owner_id IS NOT NULL", (device_id,)
            ).fetchone()
        return UUID(str(row["owner_id"])) if row else None

    @staticmethod
    def _newer(conn: psycopg.Connection[Row], device_id: str, kind: str, boot: int, seq: int) -> bool:
        # one statement, so two copies of a message arriving together cannot both pass. A boot more than
        # MAX_BOOT_JUMP ahead of the last one is refused too, so a stolen secret cannot push the counter to its
        # ceiling and silence the real hub for good
        row = conn.execute(
            "INSERT INTO ingest_state (device_id, kind, boot, seq) SELECT %s,%s,%s,%s WHERE %s <= %s"
            " ON CONFLICT (device_id, kind) DO UPDATE SET boot = EXCLUDED.boot, seq = EXCLUDED.seq, updated_at = now()"
            " WHERE (ingest_state.boot, ingest_state.seq) < (EXCLUDED.boot, EXCLUDED.seq)"
            " AND EXCLUDED.boot <= ingest_state.boot + %s RETURNING 1 AS ok",
            (device_id, kind, boot, seq, boot, MAX_FIRST_BOOT, MAX_BOOT_JUMP),
        ).fetchone()
        return row is not None

    def _open(self, conn: psycopg.Connection[Row], device_id: str, m: NotesMessage | SessionMessage) -> Row:
        made = conn.execute(
            "INSERT INTO practice_sessions (device_id, session_ref, profile_id, started_at) VALUES (%s,%s,%s,%s)"
            " ON CONFLICT (device_id, session_ref) WHERE session_ref IS NOT NULL DO NOTHING RETURNING id",
            (device_id, m.session_ref, m.profile_id, m.started_at),
        ).fetchone()
        # a new session counts against the same hourly allowance as the HTTP route, so ingest cannot be used to
        # make rows without limit
        if made is not None and not self._limiter.hit(
            f"session-post:{device_id}", sessions_route.SESSIONS_PER_HOUR, 3600
        ):
            raise _Reject(Outcome.rejected, "too many new sessions from this device this hour")
        row = conn.execute(
            "SELECT id, started_at, ended_at, end_reason, event_count FROM practice_sessions"
            " WHERE device_id = %s AND session_ref = %s FOR UPDATE",
            (device_id, m.session_ref),
        ).fetchone()
        assert row is not None
        if row["ended_at"] is not None:
            if row["end_reason"] != "quiet":
                raise _Reject(Outcome.rejected, "that session is already finished")
            # the tidy-up closed it for want of its end message and this late message shows it was only held up. It
            # opens again and leaves the owner's list until its end message or another quiet spell closes it
            conn.execute(
                "UPDATE practice_sessions SET ended_at = NULL, end_reason = NULL WHERE id = %s", (row["id"],)
            )
        return row

    def _notes(self, conn: psycopg.Connection[Row], device_id: str, m: NotesMessage) -> None:
        row = self._open(conn, device_id, m)
        if row["event_count"] + len(m.events) > MAX_SESSION_EVENTS:
            raise _Reject(Outcome.rejected, "the session is over its event limit")
        if stored_events(conn, device_id) + len(m.events) > MAX_EVENTS_PER_ACCOUNT:
            raise _Reject(Outcome.rejected, "the account has stored as many note events as it may")
        insert_events(conn, row["id"], row["started_at"], m.events, row["event_count"])
        conn.execute(
            "UPDATE practice_sessions SET event_count = event_count + %s, last_message_at = now() WHERE id = %s",
            (len(m.events), row["id"]),
        )

    def _session(self, conn: psycopg.Connection[Row], device_id: str, m: SessionMessage) -> None:
        if m.song_id is not None and not song_belongs_to_device_owner(conn, m.song_id, device_id):
            raise _Reject(Outcome.rejected, "song_id is not one of this account's songs")
        row = self._open(conn, device_id, m)
        if row["event_count"] + len(m.events) > MAX_SESSION_EVENTS:
            raise _Reject(Outcome.rejected, "the session is over its event limit")
        if m.events and stored_events(conn, device_id) + len(m.events) > MAX_EVENTS_PER_ACCOUNT:
            raise _Reject(Outcome.rejected, "the account has stored as many note events as it may")
        insert_events(conn, row["id"], row["started_at"], m.events, row["event_count"])
        conn.execute(
            "UPDATE practice_sessions SET mode = %s, song_id = %s, last_message_at = now() WHERE id = %s",
            (m.mode, m.song_id, row["id"]),
        )
        finalise_session(conn, row["id"], row["started_at"], "message")
        self._store.run_finish_hooks(conn, row["id"])

    @staticmethod
    def _status(conn: psycopg.Connection[Row], device_id: str, m: StatusMessage) -> None:
        conn.execute(
            "UPDATE devices SET firmware = %s, profile_id = %s, active_inputs = %s, dropped_events = %s,"
            " status_at = now() WHERE id = %s",
            # a hub names each input once, so a repeat in the list is dropped and the order kept
            (m.firmware, m.profile_id, list(dict.fromkeys(m.inputs)), m.dropped_events, device_id),
        )
