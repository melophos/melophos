"""Remote lesson rooms: two real WebSocket clients, a teacher and a student, through the relay."""

import json
import time

import pytest
from fastapi.testclient import TestClient

from app.config import Settings
from app.main import create_app
from app.routers import rooms

from .helpers import sign_up
from .socket_wait import closed_with, next_json, next_message

OFFER = {"type": "offer", "sdp": "v=0\r\no=- 46117 2 IN IP4 127.0.0.1\r\ns=-\r\n"}
OVERSIZED = json.dumps({"type": "offer", "sdp": "x" * (rooms.MAX_MESSAGE_BYTES + 1)})
# sent after the message under test: it ends the connection with a different code, so a missing
# check fails the test at once instead of leaving it waiting on a server that stays silent
TRAILER = {1009: "not json", 1008: OVERSIZED}


def make_room(client, person) -> dict:
    response = client.post("/api/v1/rooms", headers=person.headers)
    assert response.status_code == 201, response.text
    return response.json()


def token_of(person) -> str:
    return person.headers["Authorization"].removeprefix("Bearer ")


def path(room) -> str:
    return room["socket_path"]


def test_a_room_has_an_unguessable_id_and_a_join_token(client):
    teacher = sign_up(client)
    room = make_room(client, teacher)
    assert (
        len(room["room_id"]) >= 22 and room["join_token"].startswith("mpr_") and len(room["join_token"]) >= 40
    )
    assert room["socket_path"] == f"/api/v1/rooms/{room['room_id']}/ws"
    assert room["ice_servers"] == []  # nothing that calls a third party unless the operator sets it
    assert token_of(teacher) not in json.dumps(room)


def test_teacher_and_student_exchange_an_offer_an_answer_and_candidates(client):
    teacher = sign_up(client)
    room = make_room(client, teacher)
    with client.websocket_connect(path(room)) as t, client.websocket_connect(path(room)) as s:
        t.send_json({"type": "hello", "token": token_of(teacher)})
        assert next_json(t) == {"type": "joined", "role": "teacher", "peer": False, "ice_servers": []}
        s.send_json({"type": "hello", "token": room["join_token"]})
        assert next_json(s)["peer"] is True
        assert next_json(t) == {"type": "peer", "present": True}
        t.send_json(OFFER)
        assert next_json(s) == {**OFFER, "from": "teacher"}
        s.send_json({"type": "answer", "sdp": "v=0\r\n"})
        assert next_json(t) == {"type": "answer", "sdp": "v=0\r\n", "from": "student"}
        candidate = {
            "type": "candidate",
            "candidate": {"candidate": "candidate:1 1 udp 1 192.168.1.2 5000 typ host"},
        }
        t.send_json(candidate)
        assert next_json(s) == {**candidate, "from": "teacher"}
        s.close()
        assert next_json(t) == {"type": "peer", "present": False}
    # nothing said in the room is kept anywhere in it
    assert "46117" not in repr(client.app.state.rooms.rooms)


def test_the_room_ends_when_the_teacher_leaves(client):
    teacher = sign_up(client)
    room = make_room(client, teacher)
    with client.websocket_connect(path(room)) as s:
        s.send_json({"type": "hello", "token": room["join_token"]})
        next_json(s)
        with client.websocket_connect(path(room)) as t:
            t.send_json({"type": "hello", "token": token_of(teacher)})
            next_json(t)
            assert next_json(s) == {"type": "peer", "present": True}
            # closing here, not by leaving the block: the test client cancels the server's task on leaving
            t.close(1000)
            assert next_json(s) == {"type": "peer", "present": False}
        assert closed_with(s) == 1001
    with client.websocket_connect(path(room)) as late:
        late.send_json({"type": "hello", "token": room["join_token"]})
        assert closed_with(late) == rooms.CLOSE_UNKNOWN


def test_another_account_cannot_take_the_teachers_place(client):
    teacher, stranger = sign_up(client), sign_up(client)
    room = make_room(client, teacher)
    with client.websocket_connect(path(room)) as socket:
        socket.send_json({"type": "hello", "token": token_of(stranger)})
        assert closed_with(socket) == 1008


def test_a_join_token_opens_only_its_own_room(client):
    teacher = sign_up(client)
    first, second = make_room(client, teacher), make_room(client, teacher)
    with client.websocket_connect(path(second)) as socket:
        socket.send_json({"type": "hello", "token": first["join_token"]})
        assert closed_with(socket) == 1008


@pytest.mark.parametrize(
    "hello",
    [
        {"type": "hello"},
        {"type": "hello", "token": "mpr_made-up"},
        {"type": "hello", "token": "mpa_made-up"},
        {"type": "hello", "token": "x" * 200},
        {"type": "offer", "token": "mpr_x"},
        "not json",
        # a lone surrogate from a JSON escape cannot be hashed or looked up
        {"type": "hello", "token": "mpr_\ud800"},
        {"type": "hello", "token": "mpa_\ud800"},
    ],
)
def test_a_bad_hello_is_refused(client, hello):
    room = make_room(client, sign_up(client))
    with client.websocket_connect(path(room)) as socket:
        socket.send_text(hello if isinstance(hello, str) else json.dumps(hello))
        assert closed_with(socket) == 1008


def test_an_unknown_room_is_refused(client):
    with client.websocket_connect("/api/v1/rooms/not-a-room/ws") as socket:
        assert closed_with(socket) == rooms.CLOSE_UNKNOWN


def test_a_second_student_is_refused(client):
    room = make_room(client, sign_up(client))
    with client.websocket_connect(path(room)) as first, client.websocket_connect(path(room)) as second:
        first.send_json({"type": "hello", "token": room["join_token"]})
        next_json(first)
        second.send_json({"type": "hello", "token": room["join_token"]})
        assert closed_with(second) == rooms.CLOSE_TAKEN


def test_silence_after_connecting_is_refused(client, monkeypatch):
    monkeypatch.setattr(rooms, "HELLO_SECONDS", 0.2)
    room = make_room(client, sign_up(client))
    with client.websocket_connect(path(room)) as socket:
        assert closed_with(socket) == 1008


def joined_pair(client):
    teacher = sign_up(client)
    room = make_room(client, teacher)
    t = client.websocket_connect(path(room))
    t.__enter__()
    t.send_json({"type": "hello", "token": token_of(teacher)})
    next_json(t)
    return t


@pytest.mark.parametrize(
    ("message", "code"),
    [
        (OVERSIZED, 1009),
        (json.dumps({"type": "chat", "text": "hi"}), 1008),
        ("[]", 1008),
        ("not json", 1008),
    ],
)
def test_oversized_or_unknown_messages_end_the_connection(client, message, code):
    t = joined_pair(client)
    try:
        t.send_text(message)
        t.send_text(TRAILER[code])
        assert closed_with(t) == code
    finally:
        t.__exit__(None, None, None)


def test_binary_messages_are_refused(client):
    t = joined_pair(client)
    try:
        # a message the relay would pass on as text, so only the refusal of binary can close the connection
        t.send_bytes(json.dumps({"type": "candidate", "candidate": {}}).encode())
        t.send_text(TRAILER[1008])
        assert closed_with(t) == 1008
    finally:
        t.__exit__(None, None, None)


def test_a_flood_of_messages_ends_the_connection(client):
    t = joined_pair(client)
    try:
        for _ in range(rooms.RATE_MESSAGES + 1):
            t.send_json({"type": "candidate", "candidate": {}})
        t.send_text(TRAILER[1008])
        assert closed_with(t) == 1008
    finally:
        t.__exit__(None, None, None)


def test_an_idle_room_is_closed(client):
    client.app.state.rooms = rooms.RoomHub(idle_seconds=0.3)
    t = joined_pair(client)
    try:
        assert closed_with(t) == rooms.CLOSE_IDLE
    finally:
        t.__exit__(None, None, None)
    assert client.app.state.rooms.rooms == {}


def test_a_room_nobody_joined_expires(client):
    hub = client.app.state.rooms = rooms.RoomHub(join_seconds=0.0)
    room = make_room(client, sign_up(client))
    assert hub.get(room["room_id"]) is None


def test_an_account_has_at_most_three_rooms_open(client):
    teacher = sign_up(client)
    for _ in range(rooms.ROOMS_PER_ACCOUNT):
        make_room(client, teacher)
    assert client.post("/api/v1/rooms", headers=teacher.headers).status_code == 409
    assert client.post("/api/v1/rooms", headers=sign_up(client).headers).status_code == 201


def test_stun_and_turn_come_only_from_the_settings(settings):
    configured = Settings(
        **{
            **settings.__dict__,
            "webrtc_stun_urls": ["stun:stun.example.test:3478"],
            "webrtc_turn_urls": ["turn:turn.example.test:3478"],
            "webrtc_turn_username": "lesson",
            "webrtc_turn_credential": "turn-credential",
        }
    )
    with TestClient(create_app(configured)) as client:
        room = make_room(client, sign_up(client))
    assert room["ice_servers"] == [
        {"urls": ["stun:stun.example.test:3478"]},
        {"urls": ["turn:turn.example.test:3478"], "username": "lesson", "credential": "turn-credential"},
    ]


def test_a_binary_hello_is_refused(client):
    room = make_room(client, sign_up(client))
    with client.websocket_connect(path(room)) as socket:
        # a hello that would open the room as text
        socket.send_bytes(json.dumps({"type": "hello", "token": room["join_token"]}).encode())
        assert closed_with(socket) == 1008


def hello(socket, token: str) -> dict:
    socket.send_json({"type": "hello", "token": token})
    return next_json(socket)


def test_a_room_that_ends_during_the_hello_turns_the_joiner_away(client):
    room = make_room(client, sign_up(client))
    hub = client.app.state.rooms
    with client.websocket_connect(path(room)) as socket:
        # the server found the room before it accepted, so this ends it while the hello is awaited
        hub.close(hub.rooms[room["room_id"]])
        socket.send_json({"type": "hello", "token": room["join_token"]})
        assert closed_with(socket) == rooms.CLOSE_UNKNOWN


def test_a_refused_second_student_does_not_unseat_the_first(client):
    teacher = sign_up(client)
    room = make_room(client, teacher)
    with client.websocket_connect(path(room)) as first:
        assert hello(first, room["join_token"])["type"] == "joined"
        with client.websocket_connect(path(room)) as second:
            second.send_json({"type": "hello", "token": room["join_token"]})
            assert closed_with(second) == rooms.CLOSE_TAKEN
        with client.websocket_connect(path(room)) as t:
            assert hello(t, token_of(teacher))["peer"] is True
            assert next_json(first) == {"type": "peer", "present": True}
            t.send_json(OFFER)
            assert next_json(first) == {**OFFER, "from": "teacher"}
            t.close(1000)
            assert next_json(first) == {"type": "peer", "present": False}


def test_joining_restarts_the_idle_clock(client):
    client.app.state.rooms = rooms.RoomHub(idle_seconds=3.0)
    room = make_room(client, sign_up(client))
    time.sleep(2.0)
    with client.websocket_connect(path(room)) as s:
        assert hello(s, room["join_token"])["type"] == "joined"
        joined = time.monotonic()
        assert closed_with(s) == rooms.CLOSE_IDLE
        # without the restart the room would have ended about a second after the join
        assert time.monotonic() - joined >= 1.8


def test_a_hello_over_1024_bytes_is_refused_as_too_big(client):
    room = make_room(client, sign_up(client))
    with client.websocket_connect(path(room)) as socket:
        socket.send_text(json.dumps({"type": "hello", "token": room["join_token"], "pad": "x" * 1024}))
        assert closed_with(socket) == 1009


def test_an_account_makes_at_most_the_hourly_number_of_rooms(client, monkeypatch):
    monkeypatch.setattr(rooms, "ROOMS_PER_HOUR", 2)
    teacher = sign_up(client)
    make_room(client, teacher)
    make_room(client, teacher)
    assert client.post("/api/v1/rooms", headers=teacher.headers).status_code == 429


def test_the_answer_says_how_long_the_room_waits(client):
    room = make_room(client, sign_up(client))
    assert room["join_expires_in"] == rooms.JOIN_SECONDS
    assert room["idle_expires_in"] == rooms.IDLE_SECONDS


def test_the_message_limit_holds_across_reconnects(client):
    teacher = sign_up(client)
    room = make_room(client, teacher)
    candidate = {"type": "candidate", "candidate": {}}
    with client.websocket_connect(path(room)) as t:
        hello(t, token_of(teacher))
        with client.websocket_connect(path(room)) as s:
            hello(s, room["join_token"])
            assert next_json(t) == {"type": "peer", "present": True}
            for _ in range(rooms.RATE_MESSAGES - 5):
                s.send_json(candidate)
            for _ in range(rooms.RATE_MESSAGES - 5):
                assert next_json(t)["type"] == "candidate"
            s.close(1000)
            assert next_json(t) == {"type": "peer", "present": False}
        with client.websocket_connect(path(room)) as s:
            hello(s, room["join_token"])
            for _ in range(6):
                s.send_json(candidate)
            s.send_text(TRAILER[1008])
            assert closed_with(s) == 1008
        t.close(1000)


def test_a_seat_may_join_only_so_often(client):
    room = make_room(client, sign_up(client))
    for _ in range(rooms.JOINS_PER_SEAT):
        with client.websocket_connect(path(room)) as s:
            assert hello(s, room["join_token"])["type"] == "joined"
    with client.websocket_connect(path(room)) as s:
        s.send_json({"type": "hello", "token": room["join_token"]})
        assert closed_with(s) == 1008


def test_a_student_cannot_hold_rooms_the_teacher_never_joined(client):
    client.app.state.rooms = rooms.RoomHub(join_seconds=8.0)
    teacher = sign_up(client)
    sockets = []
    try:
        for _ in range(rooms.ROOMS_PER_ACCOUNT):
            room = make_room(client, teacher)
            s = client.websocket_connect(path(room))
            s.__enter__()
            sockets.append(s)
            assert hello(s, room["join_token"])["type"] == "joined"
        assert client.post("/api/v1/rooms", headers=teacher.headers).status_code == 409
        for s in sockets:
            assert closed_with(s) == rooms.CLOSE_IDLE
        assert client.post("/api/v1/rooms", headers=teacher.headers).status_code == 201
    finally:
        for s in sockets:
            s.__exit__(None, None, None)


def test_account_token_lookups_are_limited_for_each_address(client, monkeypatch):
    monkeypatch.setattr(rooms, "LOOKUPS_PER_ADDRESS", 3)
    # made first, since the HTTP sign-in check uses the same lookup
    room = make_room(client, sign_up(client))
    accounts = client.app.state.accounts
    real = accounts.account_for_token
    calls = []

    def counted(token):
        calls.append(token)
        return real(token)

    monkeypatch.setattr(accounts, "account_for_token", counted)
    for _ in range(5):
        with client.websocket_connect(path(room)) as s:
            s.send_json({"type": "hello", "token": "mpa_made-up"})
            assert closed_with(s) == 1008
    assert len(calls) == 3
    # another room keeps its own count, so a guess at it is still looked up
    other = make_room(client, sign_up(client))
    calls.clear()
    with client.websocket_connect(path(other)) as s:
        s.send_json({"type": "hello", "token": "mpa_made-up"})
        assert closed_with(s) == 1008
    assert len(calls) == 1


def seated_pair(client, monkeypatch, **limits):
    """A room with both seats filled under shortened limits. The sockets look at the clock often so short limits
    are noticed quickly."""
    monkeypatch.setattr(rooms, "CHECK_SECONDS", 0.2)
    client.app.state.rooms = rooms.RoomHub(**limits)
    teacher = sign_up(client)
    room = make_room(client, teacher)
    t = client.websocket_connect(path(room))
    t.__enter__()
    s = client.websocket_connect(path(room))
    s.__enter__()
    assert hello(t, token_of(teacher))["type"] == "joined"
    assert hello(s, room["join_token"])["peer"] is True
    assert next_json(t) == {"type": "peer", "present": True}
    return t, s


def last_close(socket) -> int:
    """The close code after any peer notices the server sends first."""
    while True:
        message = next_message(socket)
        if message["type"] == "websocket.close":
            return int(message.get("code", 1000))
        assert json.loads(message["text"])["type"] == "peer"


def test_a_full_room_outlasts_the_idle_limit(client, monkeypatch):
    t, s = seated_pair(client, monkeypatch, idle_seconds=1.0)
    try:
        # two browsers talking peer to peer send the server nothing. That quiet is a lesson going well
        time.sleep(2.5)
        t.send_json(OFFER)
        assert next_json(s) == {**OFFER, "from": "teacher"}
    finally:
        s.__exit__(None, None, None)
        t.__exit__(None, None, None)


def test_the_idle_limit_starts_when_a_seat_empties(client, monkeypatch):
    t, s = seated_pair(client, monkeypatch, idle_seconds=1.0)
    try:
        time.sleep(2.0)
        s.close(1000)
        left = time.monotonic()
        assert next_json(t) == {"type": "peer", "present": False}
        assert closed_with(t) == rooms.CLOSE_IDLE
        # timed from the old activity the teacher would have been closed at once
        assert time.monotonic() - left >= 0.8
    finally:
        s.__exit__(None, None, None)
        t.__exit__(None, None, None)


def test_a_full_room_ends_at_its_time_limit(client, monkeypatch):
    t, s = seated_pair(client, monkeypatch, idle_seconds=60.0, life_seconds=2.0)
    try:
        assert last_close(t) == rooms.CLOSE_IDLE
        assert last_close(s) in (rooms.CLOSE_IDLE, 1001)
    finally:
        s.__exit__(None, None, None)
        t.__exit__(None, None, None)
    assert client.app.state.rooms.rooms == {}


def test_made_up_account_tokens_do_not_lock_out_the_owner(client, monkeypatch):
    monkeypatch.setattr(rooms, "LOOKUPS_PER_ADDRESS", 3)
    teacher = sign_up(client)

    def locked(room):
        # the hub is made on first use, so it is looked up each time
        return client.app.state.rooms.lookups_over("testclient", room["room_id"])

    def guess(room):
        with client.websocket_connect(path(room)) as s:
            s.send_json({"type": "hello", "token": "mpa_made-up"})
            assert closed_with(s) == 1008

    # the owner joins again and again from one address: a token that opens the room never counts
    for _ in range(4):
        room = make_room(client, teacher)
        with client.websocket_connect(path(room)) as t:
            assert hello(t, token_of(teacher))["type"] == "joined"
            t.close(1000)  # the teacher leaving ends the room
        assert not locked(room)
    # someone on the same network guesses at a room of their own until it is locked
    theirs = make_room(client, sign_up(client))
    for _ in range(3):
        guess(theirs)
    assert locked(theirs)
    # the teacher on that network still opens their own room
    mine = make_room(client, teacher)
    assert not locked(mine)
    with client.websocket_connect(path(mine)) as t:
        assert hello(t, token_of(teacher))["type"] == "joined"
        t.close(1000)


def test_a_full_room_outlasts_the_teachers_time_to_join(client, monkeypatch):
    # the join limit is for a teacher who never comes. Once the teacher is in, a lesson runs past it
    t, s = seated_pair(client, monkeypatch, join_seconds=1.0, idle_seconds=60.0)
    try:
        time.sleep(2.5)
        t.send_json(OFFER)
        assert next_json(s) == {**OFFER, "from": "teacher"}
    finally:
        s.__exit__(None, None, None)
        t.__exit__(None, None, None)
