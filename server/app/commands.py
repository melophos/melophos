"""Profile commands relayed to a hub over MQTT, see docs/protocol.md and ADR 13 in docs/decisions.md.

The server makes each command's id, keeps the command in `hub_commands`, publishes it to the hub's own command topic
and stores the hub's reply when it comes back on `melophos/<device_id>/ack`. The reply arrives on the shared ingest
subscription so it can reach any server process: the database row is what the Studio reads.

Only the server's broker role may publish to a command topic and a hub may read its own only (broker.py). The hub
runs a command id once and refuses a command past its expiry so a copy that the broker sends again or that someone
captured cannot run twice.
"""

import json
import re
import secrets
from dataclasses import dataclass
from datetime import UTC, datetime, timedelta
from typing import Any, Literal

import psycopg

from .db import Pool, Row

TOPIC_ROOT = "melophos"
ACK_KIND = "ack"
COMMANDS = ("list", "switch", "put", "remove")
Command = Literal["list", "switch", "put", "remove"]
# the hub refuses a command whose expiry is more than 120 s ahead of its clock so the window stays well inside that
EXPIRY_SECONDS = 30
# a reply that left the hub just before the expiry may arrive a little after it
LATE_REPLY_SECONDS = 30
ID_RE = re.compile(r"^[A-Za-z0-9_-]{16,32}$")
# a list of 8 profiles with 64 character names fits in about 1 KiB. Anything over this is not a hub's reply
ACK_MAX_BYTES = 4 * 1024
MESSAGE_MAX = 200
# what the hub's handler takes after the command word (limits::kProfileJsonBytes in firmware/lib/profile/profile.h)
PROFILE_JSON_MAX = 1024
KEEP_DAYS = 1


def command_topic(device_id: str) -> str:
    """Four levels so the server's own `melophos/+/+` subscription never hears what it sends."""
    return f"{TOPIC_ROOT}/{device_id}/cmd/profile"


def new_id() -> str:
    return secrets.token_urlsafe(18)  # 24 characters of A-Z, a-z, 0-9, - and _


def payload(command_id: str, expires_at: int, text: str) -> bytes:
    """One line: the id, the expiry in whole seconds since the epoch and the command as the serial port takes it
    after `profile `. Plain text because the hub's JSON reader takes no escapes and a profile is itself JSON."""
    if not ID_RE.match(command_id) or "\n" in text or "\r" in text or "\x00" in text:
        raise ValueError("a command is one line with an id of 16 to 32 safe characters")
    return f"{command_id} {expires_at} {text}".encode()


class BadReply(ValueError):
    pass


@dataclass(frozen=True)
class Reply:
    command_id: str
    body: dict[str, Any]


def parse_reply(raw: bytes) -> Reply:
    """A hub's reply, `{"id":"<command id>","reply":{"ok":...}}`. Untrusted so every part is bounded."""
    if len(raw) > ACK_MAX_BYTES:
        raise BadReply(f"over {ACK_MAX_BYTES} bytes")
    try:
        data = json.loads(raw)
    except (ValueError, UnicodeDecodeError) as error:
        raise BadReply("not JSON") from error
    if not isinstance(data, dict) or set(data) != {"id", "reply"}:
        raise BadReply("the reply must hold exactly id and reply")
    command_id, body = data["id"], data["reply"]
    if not isinstance(command_id, str) or not ID_RE.match(command_id):
        raise BadReply("id is not a command id")
    if not isinstance(body, dict) or not isinstance(body.get("ok"), bool):
        raise BadReply("reply must be an object with ok true or false")
    message = body.get("message")
    if not body["ok"] and (not isinstance(message, str) or not 0 < len(message) <= MESSAGE_MAX):
        raise BadReply(f"a refusal needs a message of 1 to {MESSAGE_MAX} characters")
    return Reply(command_id, body)


class CommandStore:
    def __init__(self, pool: Pool) -> None:
        self._pool = pool

    def create(self, device_id: str, command: Command, now: datetime | None = None) -> tuple[str, datetime]:
        now = now or datetime.now(UTC)
        command_id = new_id()
        # whole seconds, as the hub reads them
        expires = now.replace(microsecond=0) + timedelta(seconds=EXPIRY_SECONDS)
        with self._pool.connection() as conn:
            conn.execute(
                "INSERT INTO hub_commands (id, device_id, command, created_at, expires_at) VALUES (%s,%s,%s,%s,%s)",
                (command_id, device_id, command, now, expires),
            )
        return command_id, expires

    def forget(self, command_id: str) -> None:
        """A command that never reached the broker is not left pending."""
        with self._pool.connection() as conn:
            conn.execute("DELETE FROM hub_commands WHERE id = %s", (command_id,))

    def get(self, device_id: str, command_id: str) -> Row | None:
        with self._pool.connection() as conn:
            return conn.execute(
                "SELECT id, command, created_at, expires_at, answered_at, reply FROM hub_commands"
                " WHERE id = %s AND device_id = %s",
                (command_id, device_id),
            ).fetchone()

    @staticmethod
    def answer(conn: psycopg.Connection[Row], device_id: str, reply: Reply) -> bool:
        """Stores the hub's reply once. False for an unknown id, another hub's command, a second reply or one far
        past the expiry so a hub cannot write into a command it was never sent."""
        row = conn.execute(
            "UPDATE hub_commands SET answered_at = now(), reply = %s WHERE id = %s AND device_id = %s"
            " AND answered_at IS NULL AND now() <= expires_at + make_interval(secs => %s) RETURNING id",
            (json.dumps(reply.body), reply.command_id, device_id, LATE_REPLY_SECONDS),
        ).fetchone()
        return row is not None

    def purge(self) -> int:
        with self._pool.connection() as conn:
            cur = conn.execute(
                "DELETE FROM hub_commands WHERE created_at < now() - make_interval(days => %s)", (KEEP_DAYS,)
            )
            return cur.rowcount


def state_of(row: Row, now: datetime | None = None) -> str:
    if row["answered_at"] is not None:
        return "answered"
    now = now or datetime.now(UTC)
    late = row["expires_at"] + timedelta(seconds=LATE_REPLY_SECONDS)
    return "expired" if now > late else "pending"
