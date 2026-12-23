"""Remote lessons: a room relays WebRTC offers, answers and ICE candidates between two people and stores nothing.

- `POST /api/v1/rooms` (account) makes a room. The answer holds the room id (128 random bits) and a join token
  (256 random bits) for the student. The Studio's link is `#/room/<room id>/<join token>`: both sit after `#`, so
  the browser never sends them to any server in a request line or a Referer header
- `WS /api/v1/rooms/{room_id}/ws`: nobody is trusted by the address alone. The first message must arrive within
  five seconds and say who is joining: `{"type": "hello", "token": "<account token>"}` for the teacher who made the
  room or `{"type": "hello", "token": "<join token>"}` for the student. Neither token is ever put in a URL
- after that only `offer`, `answer`, `candidate` and `bye` are relayed, each at most 16 KiB and at most 40 in any
  10 seconds for each seat, counted across reconnects. A seat may join 6 times a minute. Anything else closes the
  connection
- a room lives in this process's memory only. It ends when the teacher leaves, after 10 minutes with no message
  while a seat is empty, 30 minutes after it was made if the teacher has not joined (even with the student
  waiting in it) and in any case 4 hours after it was made. Rooms need a single worker: the caps are per process
  and a restart ends every room
"""

import asyncio
import hashlib
import json
import secrets
import time
from collections import deque
from dataclasses import dataclass, field
from typing import Any, cast
from uuid import UUID

import anyio
from fastapi import APIRouter, HTTPException, Request, WebSocket, WebSocketDisconnect
from fastapi.concurrency import run_in_threadpool

from ..auth import AccountDep, LimiterDep, access, client_ip
from ..config import Settings
from ..security import ACCOUNT_TOKEN_PREFIX

router = APIRouter(prefix="/api/v1/rooms", tags=["rooms"])

JOIN_PREFIX = "mpr_"
HELLO_SECONDS = 5.0
JOIN_SECONDS = 30 * 60
IDLE_SECONDS = 10 * 60
LIFE_SECONDS = 4 * 60 * 60
# a socket waiting for a message looks at the clock at least this often, so it notices a seat emptying
CHECK_SECONDS = 5.0
MAX_MESSAGE_BYTES = 16 * 1024
RATE_MESSAGES = 40
RATE_WINDOW = 10.0
JOINS_PER_SEAT = 6
JOIN_WINDOW = 60.0
# an account token in a hello costs a database lookup, so after this many refused ones a minute an address waits
LOOKUPS_PER_ADDRESS = 20
LOOKUP_WINDOW = 60.0
# each refusal count is kept per address and room pair. This caps pairs rather than addresses. Past it the
# counts whose minute has ended are swept out
MAX_TRACKED_LOOKUPS = 10_000
ROOMS_PER_ACCOUNT = 3
ROOMS_PER_HOUR = 20
MAX_ROOMS = 1000
RELAYED = ("offer", "answer", "candidate", "bye")

# close codes from RFC 6455 and the private range, so a client can tell why it was let go
POLICY = 1008
TOO_BIG = 1009
GOING_AWAY = 1001
CLOSE_IDLE = 4000
CLOSE_UNKNOWN = 4004
CLOSE_TAKEN = 4009


def _digest(token: str) -> bytes:
    return hashlib.sha256(token.encode()).digest()


@dataclass
class Room:
    id: str
    owner_id: UUID
    join_hash: bytes
    created: float
    last_activity: float
    peers: dict[str, WebSocket] = field(default_factory=dict)
    teacher_joined: bool = False
    # kept on the room for each seat, so leaving and joining again does not start a fresh count
    sent: dict[str, deque[float]] = field(default_factory=dict)
    joins: dict[str, deque[float]] = field(default_factory=dict)


def _within(times: deque[float], now: float, window: float) -> deque[float]:
    while times and now - times[0] > window:
        times.popleft()
    return times


class RoomHub:
    def __init__(
        self,
        idle_seconds: float = IDLE_SECONDS,
        join_seconds: float = JOIN_SECONDS,
        life_seconds: float = LIFE_SECONDS,
    ) -> None:
        self.rooms: dict[str, Room] = {}
        self.idle_seconds = idle_seconds
        self.join_seconds = join_seconds
        self.life_seconds = life_seconds
        self.lookups: dict[tuple[str, str], deque[float]] = {}

    def lookups_over(self, address: str, room_id: str, now: float | None = None) -> bool:
        """Whether this address has had its share of refused account-token hellos for this room this minute. Only
        refusals count, as with sign-in. Each room keeps its own count, so made-up tokens from a shared network aimed
        at one room cannot lock a teacher on that network out of any other."""
        now = time.monotonic() if now is None else now
        times = self.lookups.get((address, room_id))
        return times is not None and len(_within(times, now, LOOKUP_WINDOW)) >= LOOKUPS_PER_ADDRESS

    def lookup_failed(self, address: str, room_id: str, now: float | None = None) -> None:
        now = time.monotonic() if now is None else now
        if len(self.lookups) > MAX_TRACKED_LOOKUPS:
            for key in [k for k, v in self.lookups.items() if not _within(v, now, LOOKUP_WINDOW)]:
                del self.lookups[key]
        _within(self.lookups.setdefault((address, room_id), deque()), now, LOOKUP_WINDOW).append(now)

    def deadline(self, room: Room) -> float:
        """When the room ends unless something happens. Every room has a whole-life cap. The idle limit runs only
        while a seat is empty: once both browsers are connected peer to peer the signalling goes quiet. That
        quiet is a lesson going well. A teacher who has not joined has a time limit of its own."""
        end = room.created + self.life_seconds
        if len(room.peers) < 2:
            end = min(end, room.last_activity + self.idle_seconds)
        if not room.teacher_joined:
            end = min(end, room.created + self.join_seconds)
        return end

    def sweep(self, now: float | None = None) -> None:
        now = time.monotonic() if now is None else now
        for room in list(self.rooms.values()):
            # a student waiting in a room does not keep it, so a join token cannot hold the owner's places
            if self._expired(room, now):
                self.rooms.pop(room.id, None)

    def _expired(self, room: Room, now: float) -> bool:
        return now >= self.deadline(room)

    def create(self, owner_id: UUID) -> tuple[Room, str]:
        self.sweep()
        if len(self.rooms) >= MAX_ROOMS:
            raise HTTPException(status_code=503, detail="the server has as many rooms open as it allows")
        if sum(1 for r in self.rooms.values() if r.owner_id == owner_id) >= ROOMS_PER_ACCOUNT:
            raise HTTPException(
                status_code=409, detail="this account already has as many rooms open as it may"
            )
        token = JOIN_PREFIX + secrets.token_urlsafe(32)
        now = time.monotonic()
        room = Room(secrets.token_urlsafe(16), owner_id, _digest(token), now, now)
        self.rooms[room.id] = room
        return room, token

    def get(self, room_id: str) -> Room | None:
        room = self.rooms.get(room_id)
        if room is not None and self._expired(room, time.monotonic()):
            self.rooms.pop(room_id, None)
            return None
        return room

    def close(self, room: Room) -> None:
        self.rooms.pop(room.id, None)


def hub_of(app: Any) -> RoomHub:
    hub = getattr(app.state, "rooms", None)
    if hub is None:
        hub = app.state.rooms = RoomHub()
    assert isinstance(hub, RoomHub)
    return hub


def ice_servers(settings: Settings) -> list[dict[str, Any]]:
    """Only what the operator set. With nothing set the browsers use host candidates only and call nobody."""
    servers: list[dict[str, Any]] = []
    if settings.webrtc_stun_urls:
        servers.append({"urls": list(settings.webrtc_stun_urls)})
    if settings.webrtc_turn_urls:
        turn: dict[str, Any] = {"urls": list(settings.webrtc_turn_urls)}
        if settings.webrtc_turn_username:
            turn["username"] = settings.webrtc_turn_username
            turn["credential"] = settings.webrtc_turn_credential
        servers.append(turn)
    return servers


@router.post("", status_code=201, **access("account"))
def create_room(request: Request, account: AccountDep, limiter: LimiterDep) -> dict[str, Any]:
    if not limiter.hit(f"rooms:{account.id}", ROOMS_PER_HOUR, 3600):
        raise HTTPException(status_code=429, detail="too many rooms this hour, try again later")
    hub = hub_of(request.app)
    room, token = hub.create(account.id)
    return {
        "room_id": room.id,
        "join_token": token,
        "join_expires_in": int(hub.join_seconds),
        "idle_expires_in": int(hub.idle_seconds),
        "socket_path": f"/api/v1/rooms/{room.id}/ws",
        "ice_servers": ice_servers(request.app.state.settings),
    }


class _Closed(Exception):
    def __init__(self, code: int, reason: str) -> None:
        self.code, self.reason = code, reason


async def _hello(socket: WebSocket, room: Room, hub: RoomHub) -> str:
    """The role of whoever sent a valid hello. Anything else closes the connection with the reason."""
    try:
        message = await asyncio.wait_for(socket.receive(), HELLO_SECONDS)
    except TimeoutError as error:
        raise _Closed(POLICY, "say hello first") from error
    if message["type"] == "websocket.disconnect":
        raise WebSocketDisconnect(message.get("code", 1000))
    raw = message.get("text")
    if raw is None:
        raise _Closed(POLICY, "the hello must be text")
    if len(raw.encode()) > 1024:
        raise _Closed(TOO_BIG, "the hello is too large")
    try:
        hello = json.loads(raw)
    except ValueError as error:
        raise _Closed(POLICY, "the hello is not JSON") from error
    token = hello.get("token") if isinstance(hello, dict) and hello.get("type") == "hello" else None
    # tokens are plain ASCII. Anything else (a lone surrogate from a JSON escape) cannot even be hashed
    if not isinstance(token, str) or len(token) > 100 or not token.isascii():
        raise _Closed(POLICY, "the hello needs a token")
    if token.startswith(JOIN_PREFIX):
        if not secrets.compare_digest(_digest(token), room.join_hash):
            raise _Closed(POLICY, "that token does not open this room")
        return "student"
    if token.startswith(ACCOUNT_TOKEN_PREFIX):
        address = client_ip(cast(Request, socket))
        if hub.lookups_over(address, room.id):
            raise _Closed(POLICY, "too many sign-in attempts, try again in a minute")
        account = await run_in_threadpool(socket.app.state.accounts.account_for_token, token)
        if account is None or account.id != room.owner_id:
            hub.lookup_failed(address, room.id)
            raise _Closed(POLICY, "that token does not open this room")
        return "teacher"
    raise _Closed(POLICY, "that token does not open this room")


@router.websocket("/{room_id}/ws")
async def room_socket(socket: WebSocket, room_id: str) -> None:
    hub = hub_of(socket.app)
    # looked up before accepting, so the room this connection asks for is fixed from the first moment
    room = hub.get(room_id) if len(room_id) <= 64 else None
    await socket.accept()
    role: str | None = None
    try:
        if room is None:
            raise _Closed(CLOSE_UNKNOWN, "no such room")
        role = await _hello(socket, room, hub)
        if hub.rooms.get(room_id) is not room:
            raise _Closed(CLOSE_UNKNOWN, "the room has ended")
        now = time.monotonic()
        joins = _within(room.joins.setdefault(role, deque()), now, JOIN_WINDOW)
        if len(joins) >= JOINS_PER_SEAT:
            raise _Closed(POLICY, f"the {role} has joined too often, try again in a minute")
        joins.append(now)
        if role in room.peers:
            raise _Closed(CLOSE_TAKEN, f"the {role} is already in this room")
        room.peers[role] = socket
        if role == "teacher":
            room.teacher_joined = True
        room.last_activity = now
        other = _other(room, role)
        await socket.send_text(
            json.dumps(
                {
                    "type": "joined",
                    "role": role,
                    "peer": other is not None,
                    "ice_servers": ice_servers(socket.app.state.settings),
                }
            )
        )
        if other is not None:
            await _send_quietly(other, {"type": "peer", "present": True})
        await _relay(socket, room, role, hub)
    except _Closed as closed:
        await _close_quietly(socket, closed.code, closed.reason)
    except WebSocketDisconnect:
        pass
    finally:
        if room is not None and role is not None and room.peers.get(role) is socket:
            del room.peers[role]
            # the idle limit starts again from the moment a seat empties
            room.last_activity = time.monotonic()
            other = _other(room, role)
            if role == "teacher":
                # the teacher's room ends with the teacher, so a student cannot keep it alive alone
                hub.close(room)
            # shielded, so the other side still hears about it when this task is being cancelled
            with anyio.CancelScope(shield=True):
                if other is not None:
                    await _send_quietly(other, {"type": "peer", "present": False})
                    if role == "teacher":
                        await _close_quietly(other, GOING_AWAY, "the teacher left")


def _other(room: Room, role: str) -> WebSocket | None:
    return room.peers.get("student" if role == "teacher" else "teacher")


async def _relay(socket: WebSocket, room: Room, role: str, hub: RoomHub) -> None:
    sent = room.sent.setdefault(role, deque())
    while True:
        wait = hub.deadline(room) - time.monotonic()
        if wait <= 0:
            if time.monotonic() >= room.created + hub.life_seconds:
                raise _Closed(CLOSE_IDLE, "the room reached its time limit")
            if room.teacher_joined:
                raise _Closed(CLOSE_IDLE, "the room was idle too long")
            raise _Closed(CLOSE_IDLE, "the teacher did not join in time")
        try:
            message = await asyncio.wait_for(socket.receive(), min(wait, CHECK_SECONDS))
        except TimeoutError:
            continue
        if message["type"] == "websocket.disconnect":
            raise WebSocketDisconnect(message.get("code", 1000))
        text = message.get("text")
        if text is None:
            raise _Closed(POLICY, "only text messages are relayed")
        if len(text.encode()) > MAX_MESSAGE_BYTES:
            raise _Closed(TOO_BIG, "a message is larger than 16 KiB")
        now = time.monotonic()
        if len(_within(sent, now, RATE_WINDOW)) >= RATE_MESSAGES:
            raise _Closed(POLICY, "too many messages")
        sent.append(now)
        try:
            body = json.loads(text)
        except ValueError as error:
            raise _Closed(POLICY, "a message is not JSON") from error
        if not isinstance(body, dict) or body.get("type") not in RELAYED:
            raise _Closed(POLICY, "only offer, answer, candidate and bye are relayed")
        room.last_activity = now
        other = _other(room, role)
        if other is not None:
            # passed through as it came with who sent it, never kept
            await _send_quietly(other, {**body, "from": role})


async def _send_quietly(socket: WebSocket, body: dict[str, Any]) -> None:
    try:
        await socket.send_text(json.dumps(body))
    except (RuntimeError, WebSocketDisconnect, OSError):
        return


async def _close_quietly(socket: WebSocket, code: int, reason: str) -> None:
    try:
        await socket.close(code=code, reason=reason)
    except (RuntimeError, WebSocketDisconnect, OSError):
        return
