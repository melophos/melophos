"""Profile commands relayed to a hub over MQTT (app/commands.py, ADR 13 in docs/decisions.md).

The broker tests use the real Mosquitto: only the server's login may send a command and a hub reads its own command
topic only. The route tests run the server against that broker with a stand-in hub made of a plain MQTT client that
reads its command topic and answers on its reply topic, as the hub's firmware does (firmware/lib/hubcmd).
"""

import json
import secrets
import threading
import time
from datetime import UTC, datetime, timedelta

import paho.mqtt.client as mqtt
import pytest
from paho.mqtt.enums import CallbackAPIVersion
from prometheus_client import REGISTRY

from app.commands import (
    ACK_MAX_BYTES,
    EXPIRY_SECONDS,
    BadReply,
    CommandStore,
    command_topic,
    parse_reply,
    payload,
    state_of,
)
from app.mqtt import parse_topic
from app.security import broker_password

from .conftest import BROKER_HOST, BROKER_PORT
from .helpers import new_hub, sign_up
from .test_broker import connect, publish, stop

GOOD_ID = "Ab3_-" + "x" * 19  # 24 characters, as the server makes them
TEST_GROUP = "melophos-cmdtest"

# ---- the message formats


def test_a_command_is_one_line_of_id_expiry_and_the_serial_command():
    assert payload(GOOD_ID, 1766400000, "switch piano-61") == f"{GOOD_ID} 1766400000 switch piano-61".encode()
    put = 'put {"id":"k","name":"K"}'
    assert payload(GOOD_ID, 1, put).endswith(put.encode())


@pytest.mark.parametrize(
    ("command_id", "text"),
    [
        ("short", "list"),
        ("x" * 33, "list"),
        ("has space in it here!", "list"),
        (GOOD_ID, "list\nswitch other"),
        (GOOD_ID, "list\r"),
        (GOOD_ID, "list\x00"),
    ],
)
def test_a_command_that_is_not_one_safe_line_is_refused(command_id, text):
    with pytest.raises(ValueError):
        payload(command_id, 1, text)


def test_the_command_topic_is_four_levels_and_out_of_reach_of_the_ingest_filter():
    assert command_topic("hub-a1") == "melophos/hub-a1/cmd/profile"
    assert parse_topic(command_topic("hub-a1")) is None
    assert parse_topic("melophos/hub-a1/ack") is not None


def test_a_good_reply_is_read():
    reply = parse_reply(json.dumps({"id": GOOD_ID, "reply": {"ok": True, "active": "piano-61"}}).encode())
    assert reply.command_id == GOOD_ID and reply.body == {"ok": True, "active": "piano-61"}
    refusal = parse_reply(
        json.dumps({"id": GOOD_ID, "reply": {"ok": False, "message": "no such profile"}}).encode()
    )
    assert refusal.body["ok"] is False


@pytest.mark.parametrize(
    "raw",
    [
        b"not json",
        b"[]",
        json.dumps({"id": GOOD_ID}).encode(),
        json.dumps({"id": GOOD_ID, "reply": {"ok": True}, "extra": 1}).encode(),
        json.dumps({"id": "short", "reply": {"ok": True}}).encode(),
        json.dumps({"id": 5, "reply": {"ok": True}}).encode(),
        json.dumps({"id": GOOD_ID, "reply": {"ok": "yes"}}).encode(),
        json.dumps({"id": GOOD_ID, "reply": []}).encode(),
        json.dumps({"id": GOOD_ID, "reply": {"ok": False}}).encode(),
        json.dumps({"id": GOOD_ID, "reply": {"ok": False, "message": ""}}).encode(),
        json.dumps({"id": GOOD_ID, "reply": {"ok": False, "message": "m" * 201}}).encode(),
        b"{" + b" " * ACK_MAX_BYTES + b"}",
        b"\xff\xfe",
    ],
)
def test_a_bad_reply_is_refused(raw):
    with pytest.raises(BadReply):
        parse_reply(raw)


# ---- the broker's rules


@pytest.fixture()
def two_hubs(broker_admin):
    a, b = "hub-" + secrets.token_hex(5), "hub-" + secrets.token_hex(5)
    sa, sb = "mph_" + secrets.token_urlsafe(24), "mph_" + secrets.token_urlsafe(24)
    broker_admin.create_device(a, sa)
    broker_admin.create_device(b, sb)
    yield a, sa, b, sb
    broker_admin.delete_device(a)
    broker_admin.delete_device(b)


@pytest.fixture()
def server_login(broker_admin):
    user = "melophos-cmdtest-" + secrets.token_hex(3)
    password = "cmd-" + secrets.token_hex(12)
    # a group of its own: the server group's persistent sessions from other tests would take its share of messages
    broker_admin.ensure_ingest_user(user, password, clientid=user, group=TEST_GROUP)
    yield user, password
    broker_admin._run([{"command": "deleteClient", "username": user}], tolerate=("not found",))


def subscribe(client, filter_):
    _result, mid = client.subscribe(filter_, qos=1)
    deadline = time.monotonic() + 3
    while mid not in client.suback and time.monotonic() < deadline:
        time.sleep(0.01)
    assert mid in client.suback, f"no answer to the subscribe for {filter_}"  # a time-out is not a refusal
    return client.suback[mid]


def listening(client):
    got: list[tuple[str, bytes]] = []
    client.on_message = lambda c, u, m: got.append((m.topic, bytes(m.payload)))
    return got


def wait_until(check, seconds=5.0):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        value = check()
        if value:
            return value
        time.sleep(0.05)
    return check()


def test_a_hub_reads_its_own_command_topic_and_nothing_else(two_hubs, server_login):
    a, sa, b, _sb = two_hubs
    hub, ok = connect(a, sa)
    assert ok
    got = listening(hub)
    assert all(code < 128 for code in subscribe(hub, command_topic(a))), "a hub may read its own commands"
    for other in [
        command_topic(b),
        "melophos/+/cmd/profile",
        "melophos/#",
        f"melophos/{a}/cmd/#",
        f"melophos/{a}/ack",
    ]:
        assert all(code >= 128 for code in subscribe(hub, other)), other
    server, ok = connect(*server_login)
    assert ok
    assert publish(server, command_topic(a), b"to a") is True
    assert publish(server, command_topic(b), b"to b") is True
    assert wait_until(lambda: got) == [(command_topic(a), b"to a")]
    time.sleep(0.3)
    assert got == [(command_topic(a), b"to a")]  # never b's
    stop(hub)
    stop(server)


def test_only_the_server_may_send_a_command(two_hubs):
    a, sa, b, _sb = two_hubs
    hub, ok = connect(a, sa)
    assert ok
    for topic in [command_topic(a), command_topic(b)]:
        answer = publish(hub, topic)
        assert answer is False or hub.disconnects, topic
    stop(hub)


def test_a_hub_may_reply_on_its_own_reply_topic_only(two_hubs):
    a, sa, b, _sb = two_hubs
    hub, ok = connect(a, sa)
    assert ok
    assert publish(hub, f"melophos/{a}/ack") is True
    assert publish(hub, f"melophos/{b}/ack") is False
    stop(hub)


def test_the_server_hears_a_reply_on_its_own_subscription_and_never_its_own_commands(two_hubs, server_login):
    a, sa, _b, _sb = two_hubs
    server, ok = connect(*server_login)
    assert ok
    got = listening(server)
    assert all(code < 128 for code in subscribe(server, f"$share/{TEST_GROUP}/melophos/+/+"))
    hub, _ = connect(a, sa)
    assert publish(server, command_topic(a), b"a command") is True
    assert publish(hub, f"melophos/{a}/ack", b"a reply") is True
    assert wait_until(lambda: got) == [(f"melophos/{a}/ack", b"a reply")]
    time.sleep(0.3)
    assert got == [(f"melophos/{a}/ack", b"a reply")]
    stop(hub)
    stop(server)


# ---- the routes, with a stand-in hub on the real broker


class StandInHub:
    """Reads its command topic and answers each command with the reply `answer` gives, as the firmware does."""

    def __init__(self, device_id: str, secret: str, answer=None) -> None:
        self.device_id = device_id
        self.got: list[str] = []
        self.answer = answer or (lambda text: {"ok": True, "active": "", "profiles": []})
        self.client = mqtt.Client(CallbackAPIVersion.VERSION2, client_id=device_id, protocol=mqtt.MQTTv5)
        self.client.username_pw_set(device_id, broker_password(secret))
        ready = threading.Event()
        self.client.on_connect = lambda c, u, f, r, p: c.subscribe(command_topic(device_id), qos=1)
        self.client.on_subscribe = lambda *args: ready.set()
        self.client.on_message = self._on_message
        self.client.connect(BROKER_HOST, BROKER_PORT, keepalive=10)
        self.client.loop_start()
        assert ready.wait(5), "the stand-in hub could not subscribe"

    def _on_message(self, _c, _u, message) -> None:
        line = bytes(message.payload).decode()
        self.got.append(line)
        command_id, _expires, text = line.split(" ", 2)
        reply = self.answer(text)
        if reply is not None:
            body = json.dumps({"id": command_id, "reply": reply})
            self.client.publish(f"melophos/{self.device_id}/ack", body, qos=1)

    def stop(self) -> None:
        self.client.disconnect()
        self.client.loop_stop()


@pytest.fixture()
def relay(mqtt_client):
    assert wait_until(lambda: mqtt_client.app.state.ingest.subscribed)
    time.sleep(0.5)  # the subscription is acknowledged a moment after the flag flips
    owner = sign_up(mqtt_client)
    hub = new_hub(mqtt_client)
    assert (
        mqtt_client.post("/api/v1/devices/pair", json={"code": hub.code}, headers=owner.headers).status_code
        == 200
    )
    assert mqtt_client.get("/api/v1/device", headers=hub.headers).json()["paired"] is True
    return mqtt_client, owner, hub


def outcome(name):
    return REGISTRY.get_sample_value("melophos_mqtt_messages_total", {"outcome": name}) or 0.0


def path(hub, command_id=""):
    base = f"/api/v1/devices/{hub.device_id}/profile-commands"
    return f"{base}/{command_id}" if command_id else base


def test_a_switch_reaches_the_hub_and_its_reply_comes_back_to_the_owner(relay):
    client, owner, hub = relay
    stand_in = StandInHub(hub.device_id, hub.secret, lambda text: {"ok": True, "active": text.split(" ")[1]})
    try:
        before = time.time()
        sent = client.post(
            path(hub), json={"command": "switch", "profile_id": "piano-61"}, headers=owner.headers
        )
        assert sent.status_code == 202, sent.text
        body = sent.json()
        assert body["state"] == "pending" and body["reply"] is None and body["command"] == "switch"
        line = wait_until(lambda: stand_in.got)[0]
        command_id, expires, text = line.split(" ", 2)
        assert command_id == body["id"] and text == "switch piano-61"
        # whole seconds, about EXPIRY_SECONDS ahead
        assert before + EXPIRY_SECONDS - 2 <= int(expires) <= time.time() + EXPIRY_SECONDS + 1
        assert datetime.fromisoformat(body["expires_at"]).timestamp() == int(expires)
        answered = wait_until(
            lambda: (
                (r := client.get(path(hub, command_id), headers=owner.headers).json())["state"] == "answered"
                and r
            )
        )
        assert answered["reply"] == {"ok": True, "active": "piano-61"}
    finally:
        stand_in.stop()


def test_each_command_goes_as_the_serial_path_takes_it(relay):
    client, owner, hub = relay
    stand_in = StandInHub(hub.device_id, hub.secret)
    profile = '{"id":"keys","name":"Keys","type":"keyboard","notes":{"lowest":36,"highest":96},"geometry":{"white_key_mm":23.5},"leds":{"layout":"per-key"}}'
    try:
        for request in (
            {"command": "list"},
            {"command": "remove", "profile_id": "old-keys"},
            {"command": "put", "profile": profile},
        ):
            assert client.post(path(hub), json=request, headers=owner.headers).status_code == 202, request
        wait_until(lambda: len(stand_in.got) == 3)
        assert [line.split(" ", 2)[2] for line in stand_in.got] == [
            "list",
            "remove old-keys",
            f"put {profile}",
        ]
    finally:
        stand_in.stop()


def test_a_hub_refusal_reaches_the_owner_in_the_hubs_words(relay):
    client, owner, hub = relay
    words = "that profile could not be read from flash: put it again or remove it"
    stand_in = StandInHub(hub.device_id, hub.secret, lambda text: {"ok": False, "message": words})
    try:
        command_id = client.post(
            path(hub), json={"command": "switch", "profile_id": "x"}, headers=owner.headers
        ).json()["id"]
        answered = wait_until(
            lambda: (
                (r := client.get(path(hub, command_id), headers=owner.headers).json())["state"] == "answered"
                and r
            )
        )
        assert answered["reply"] == {"ok": False, "message": words}
    finally:
        stand_in.stop()


@pytest.mark.parametrize(
    "request_body",
    [
        {"command": "reboot"},
        {"command": "list", "profile_id": "piano-61"},
        {"command": "switch"},
        {"command": "switch", "profile_id": "Piano 61"},
        {"command": "switch", "profile_id": "p" * 33},
        {"command": "remove", "profile": "{}"},
        {"command": "put"},
        {"command": "put", "profile": "not json"},
        {"command": "put", "profile": "[1,2]"},
        {"command": "put", "profile": '{"id":"k"}\nswitch other'},
        {"command": "put", "profile": '{"name":"é"}'},
        {"command": "put", "profile": "{" + " " * 1100 + "}"},
        {"command": "put", "profile": "{}", "profile_id": "k"},
    ],
)
def test_a_command_the_hub_could_never_take_is_refused_before_it_is_sent(relay, request_body):
    client, owner, hub = relay
    response = client.post(path(hub), json=request_body, headers=owner.headers)
    assert response.status_code == 422, request_body


def test_only_the_owner_may_send_or_read_a_command(relay):
    client, owner, hub = relay
    stranger = sign_up(client)
    assert client.post(path(hub), json={"command": "list"}, headers=stranger.headers).status_code == 404
    command_id = client.post(path(hub), json={"command": "list"}, headers=owner.headers).json()["id"]
    assert client.get(path(hub, command_id), headers=stranger.headers).status_code == 404
    assert client.get(path(hub, command_id), headers=hub.headers).status_code in (401, 403)
    assert client.get(path(hub, "N" * 24), headers=owner.headers).status_code == 404


def test_a_second_reply_and_a_reply_from_another_hub_change_nothing(relay):
    client, owner, hub = relay
    other = new_hub(client)
    assert (
        client.post("/api/v1/devices/pair", json={"code": other.code}, headers=owner.headers).status_code
        == 200
    )
    assert client.get("/api/v1/device", headers=other.headers).json()["paired"] is True
    command_id = client.post(path(hub), json={"command": "list"}, headers=owner.headers).json()["id"]
    replayed = outcome("replayed")
    # the other hub answers a command it was never sent: counted and dropped
    intruder, ok = connect(other.device_id, broker_password(other.secret))
    assert ok
    assert publish(
        intruder,
        f"melophos/{other.device_id}/ack",
        json.dumps({"id": command_id, "reply": {"ok": True, "x": 1}}).encode(),
    )
    assert wait_until(lambda: outcome("replayed") > replayed)
    assert client.get(path(hub, command_id), headers=owner.headers).json()["state"] == "pending"
    stop(intruder)
    # the real hub answers twice: the first reply counts
    real, ok = connect(hub.device_id, broker_password(hub.secret))
    assert ok
    for n in (1, 2):
        body = json.dumps({"id": command_id, "reply": {"ok": True, "n": n}}).encode()
        assert publish(real, f"melophos/{hub.device_id}/ack", body)
    assert wait_until(lambda: outcome("replayed") > replayed + 1)
    assert client.get(path(hub, command_id), headers=owner.headers).json()["reply"] == {"ok": True, "n": 1}
    stop(real)


def test_a_command_nobody_answers_expires(relay):
    client, owner, hub = relay
    command_id = client.post(path(hub), json={"command": "list"}, headers=owner.headers).json()["id"]
    row = client.app.state.commands.get(hub.device_id, command_id)
    assert state_of(row) == "pending"
    assert state_of(row, now=row["expires_at"] + timedelta(seconds=31)) == "expired"
    assert (
        state_of(row, now=row["expires_at"] + timedelta(seconds=29)) == "pending"
    )  # a late reply may still come


def test_a_reply_long_after_the_expiry_is_not_stored(relay, settings):
    client, owner, hub = relay
    store: CommandStore = client.app.state.commands
    command_id, _ = store.create(hub.device_id, "list", now=datetime.now(UTC) - timedelta(minutes=5))
    replayed = outcome("replayed")
    real, ok = connect(hub.device_id, broker_password(hub.secret))
    assert ok
    assert publish(
        real, f"melophos/{hub.device_id}/ack", json.dumps({"id": command_id, "reply": {"ok": True}}).encode()
    )
    assert wait_until(lambda: outcome("replayed") > replayed)
    assert client.get(path(hub, command_id), headers=owner.headers).json()["state"] == "expired"
    stop(real)


def test_commands_for_one_hub_are_limited(relay):
    client, owner, hub = relay
    codes = [
        client.post(path(hub), json={"command": "list"}, headers=owner.headers).status_code for _ in range(21)
    ]
    assert codes[:20] == [202] * 20
    assert codes[20] == 429


def test_without_a_broker_the_route_says_so_and_keeps_nothing(client):
    owner = sign_up(client)
    hub = new_hub(client)
    assert (
        client.post("/api/v1/devices/pair", json={"code": hub.code}, headers=owner.headers).status_code == 200
    )
    response = client.post(path(hub), json={"command": "list"}, headers=owner.headers)
    assert response.status_code == 503
    with client.app.state.pool.connection() as conn:
        assert conn.execute("SELECT count(*) AS n FROM hub_commands").fetchone()["n"] == 0


def test_the_tidy_up_removes_commands_after_a_day(relay):
    client, _owner, hub = relay
    store: CommandStore = client.app.state.commands
    old, _ = store.create(hub.device_id, "list", now=datetime.now(UTC) - timedelta(days=2))
    new, _ = store.create(hub.device_id, "list")
    assert store.purge() == 1
    assert store.get(hub.device_id, old) is None and store.get(hub.device_id, new) is not None
