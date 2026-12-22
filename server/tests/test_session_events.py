"""Session start and end reach Home Assistant through the real test Mosquitto, on a login that can read nothing else."""

import json
import secrets
import time

import psycopg
import pytest
from fastapi.testclient import TestClient

from app import broker as dynsec
from app.config import Settings
from app.integrations import events as ev
from app.integrations.events import SessionEventRelay, discovery
from app.main import create_app
from app.security import broker_password

from .helpers import pair, send_session, sign_up
from .test_broker import connect, publish, stop

HA_USER = "ha-" + secrets.token_hex(4)
HA_PASSWORD = "test-ha-password-" + secrets.token_hex(8)


def wait_for(check, seconds=5.0):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        if check():
            return True
        time.sleep(0.05)
    return False


@pytest.fixture()
def ha_settings(mqtt_settings: Settings) -> Settings:
    return Settings(
        **{
            **mqtt_settings.__dict__,
            "home_assistant_mqtt_username": HA_USER,
            "home_assistant_mqtt_password": HA_PASSWORD,
        }
    )


@pytest.fixture()
def ha_client(ha_settings):
    with TestClient(create_app(ha_settings)) as client:
        assert wait_for(client.app.state.events.listening.is_set)
        sink = client.app.state.events.sinks[0]
        assert wait_for(sink.connected.is_set)
        yield client


def home_assistant():
    """Signs in as Home Assistant does and subscribes as it does: discovery and the state topics."""
    client, ok = connect(HA_USER, HA_PASSWORD, cid=HA_USER)
    assert ok
    client.got = []
    client.on_message = lambda c, u, m: client.got.append((m.topic, m.payload))
    for topic in ("homeassistant/#", "melophos/events/#"):
        info = client.subscribe(topic, qos=1)
        assert wait_for(lambda mid=info[1]: mid in client.suback)
        assert all(code < 0x80 for code in client.suback[info[1]]), topic
    return client


def paired_hub(client):
    """A paired hub whose broker login exists: the server makes it when the hub first asks for its status."""
    hub = pair(client, sign_up(client))
    assert client.get("/api/v1/device", headers=hub.headers).json()["paired"] is True
    return hub


def test_home_assistant_sees_discovery_and_session_start_and_end(ha_client, database_url):
    hub = pair(ha_client, sign_up(ha_client))
    ha = home_assistant()
    try:
        # Home Assistant announcing itself online makes the server send discovery again, since nothing is retained
        assert publish(ha, "homeassistant/status", b"online") is True
        wanted = {topic for topic, _ in discovery(hub.device_id)}
        assert wait_for(lambda: wanted <= {t for t, _ in ha.got})
        sensor = next(json.loads(p) for t, p in ha.got if t.endswith("_practising/config"))
        assert sensor["state_topic"] == f"melophos/events/{hub.device_id}/session"
        assert sensor["unique_id"] == f"melophos_{hub.device_id}_practising"

        with psycopg.connect(database_url, autocommit=True) as conn:
            row = conn.execute(
                "INSERT INTO practice_sessions (device_id, profile_id, started_at) VALUES (%s, 'p', now()) RETURNING id",
                (hub.device_id,),
            ).fetchone()
            conn.execute("UPDATE practice_sessions SET ended_at = now() WHERE id = %s", (row[0],))
        send_session(ha_client, hub)

        def events():
            return [json.loads(p) for t, p in ha.got if t == f"melophos/events/{hub.device_id}/session"]

        assert wait_for(lambda: len(events()) == 3)
        assert [e["event"] for e in events()] == ["session.started", "session.finished", "session.finished"]
        assert events()[0] == {
            "event": "session.started",
            "session_id": str(row[0]),
            "device_id": hub.device_id,
        }
    finally:
        stop(ha)


def test_the_home_assistant_login_reads_nothing_else_and_publishes_nothing_else(ha_client, broker_admin):
    hub = paired_hub(ha_client)
    ha, _ = connect(HA_USER, HA_PASSWORD, cid=HA_USER)
    ha.got = []
    ha.on_message = lambda c, u, m: ha.got.append(m.topic)
    try:
        for topic in (
            "#",
            "melophos/+/+",
            f"melophos/{hub.device_id}/notes",
            "$CONTROL/dynamic-security/v1/response",
        ):
            info = ha.subscribe(topic, qos=1)
            assert wait_for(lambda mid=info[1]: mid in ha.suback)
            assert all(code >= 0x80 for code in ha.suback[info[1]]), topic
        for topic in (
            f"melophos/{hub.device_id}/notes",
            f"melophos/events/{hub.device_id}/session",
            f"homeassistant/binary_sensor/melophos/{hub.device_id}_practising/config",
            "$CONTROL/dynamic-security/v1",
        ):
            assert publish(ha, topic, b"{}") is not True, topic
        # a hub publishing its notes never reaches Home Assistant
        hub_client, ok = connect(hub.device_id, broker_password(hub.secret))
        assert ok
        assert publish(hub_client, f"melophos/{hub.device_id}/notes", b"{}") is True
        stop(hub_client)
        time.sleep(0.5)
        assert not [t for t in ha.got if t.startswith(f"melophos/{hub.device_id}/")]
    finally:
        stop(ha)


def test_a_hub_cannot_publish_events_or_discovery(ha_client):
    hub = paired_hub(ha_client)
    client, ok = connect(hub.device_id, broker_password(hub.secret))
    assert ok
    try:
        assert publish(client, f"melophos/events/{hub.device_id}/session", b"{}") is not True
        assert (
            publish(client, f"homeassistant/event/melophos/{hub.device_id}_session/config", b"{}") is not True
        )
    finally:
        stop(client)


def test_only_one_relay_listens_at_a_time(settings, database_url):
    class Collect:
        def __init__(self):
            self.events = []

        def handle(self, event):
            self.events.append(event)

        def close(self):
            return None

    first, second = Collect(), Collect()
    a = SessionEventRelay(database_url, [first]).start()
    try:
        assert wait_for(a.listening.is_set)
        b = SessionEventRelay(database_url, [second]).start()
        try:
            time.sleep(0.5)
            assert not b.listening.is_set()
            with psycopg.connect(database_url, autocommit=True) as conn:
                conn.execute(
                    "SELECT pg_notify('melophos_session_events', %s)",
                    (json.dumps({"event": "session.started", "session_id": "s", "device_id": "d"}),),
                )
            assert wait_for(lambda: len(first.events) == 1)
            assert second.events == []
            a.stop()
            # the second one takes over once the first lets go
            assert wait_for(b.listening.is_set, seconds=10)
        finally:
            b.stop()
    finally:
        a.stop()


def test_a_relay_ignores_payloads_that_are_not_session_events():
    got = []

    class Collect:
        def handle(self, event):
            got.append(event)

        def close(self):
            return None

    relay = SessionEventRelay("postgresql://unused", [Collect()])
    for payload in ("not json", "[]", json.dumps({"event": "session.deleted"})):
        relay.dispatch(payload)
    assert got == []


def test_home_assistant_needs_the_broker_and_a_strong_password(settings):
    for changes, needle in (
        ({"home_assistant_mqtt_username": "ha", "home_assistant_mqtt_password": HA_PASSWORD}, "MQTT_HOST"),
        (
            {
                "home_assistant_mqtt_username": "ha",
                "home_assistant_mqtt_password": "change-me",
                "mqtt_host": "x",
            },
            "HOME_ASSISTANT_MQTT_PASSWORD",
        ),
    ):
        with pytest.raises(RuntimeError, match=needle):
            create_app(Settings(**{**settings.__dict__, **changes}))


# ---- the second review round


class Collect:
    def __init__(self):
        self.events = []

    def handle(self, event):
        self.events.append(event)

    def close(self):
        return None


@pytest.fixture()
def ha_broker(broker_admin):
    """The two event roles and logins made the way the server makes them, with an events login of this test's own,
    so nothing here takes over a connection a running app holds."""
    events_user = "evt-" + secrets.token_hex(4)
    events_password = secrets.token_urlsafe(24)
    dynsec.ensure_event_roles(broker_admin)
    dynsec.ensure_login(broker_admin, HA_USER, HA_PASSWORD, dynsec.HOME_ASSISTANT_ROLE, clientid=HA_USER)
    dynsec.ensure_login(broker_admin, events_user, events_password, dynsec.EVENTS_ROLE, clientid=events_user)
    yield events_user, events_password
    broker_admin._run([{"command": "deleteClient", "username": events_user}], tolerate=("not found",))


def config_topics(ha):
    return [t for t, _ in ha.got if t.endswith("/config")]


def test_discovery_names_the_components_and_the_states_exactly():
    hub = "hub-0123456789"
    (sensor_topic, sensor), (event_topic, event) = discovery(hub)
    assert sensor_topic == f"homeassistant/binary_sensor/melophos/{hub}_practising/config"
    assert event_topic == f"homeassistant/event/melophos/{hub}_session/config"
    assert sensor["value_template"] == "{{ 'ON' if value_json.event == 'session.started' else 'OFF' }}"
    assert sensor["expire_after"] == ev.EXPIRE_AFTER_SECONDS
    assert event["event_types"] == ["session.started", "session.finished"]
    assert sensor["origin"]["name"] == event["origin"]["name"] == "MELOPHOS"


def test_the_home_assistant_login_cannot_use_another_client_id(ha_client, mqtt_settings):
    hub = paired_hub(ha_client)
    for cid in (
        f"{mqtt_settings.mqtt_username}-{mqtt_settings.mqtt_instance}",
        ev.events_login(mqtt_settings),
        hub.device_id,
    ):
        client, ok = connect(HA_USER, HA_PASSWORD, cid=cid)
        stop(client)
        assert not ok, cid
    client, ok = connect(HA_USER, HA_PASSWORD, cid=HA_USER)
    stop(client)
    assert ok


def test_the_events_login_cannot_use_another_client_id(ha_settings, broker_admin):
    login = ev.events_login(ha_settings)
    # deleted first, so a client id left on the broker by an earlier start cannot make this pass
    broker_admin._run([{"command": "deleteClient", "username": login}], tolerate=("not found",))
    with TestClient(create_app(ha_settings)) as client:
        assert wait_for(client.app.state.events.sinks[0].connected.is_set)
        other, ok = connect(login, ha_settings.mqtt_password, cid="evt-" + secrets.token_hex(4))
        stop(other)
        assert not ok


@pytest.mark.parametrize(
    "name", ["melophos-server", "melophos-server-main", "melophos-server-main-events", "hub-abc", "admin"]
)
def test_a_home_assistant_name_that_is_another_login_is_refused(mqtt_settings, name):
    clash = Settings(
        **{
            **mqtt_settings.__dict__,
            "mqtt_admin_username": "admin",
            "home_assistant_mqtt_username": name,
            "home_assistant_mqtt_password": HA_PASSWORD,
        }
    )
    with pytest.raises(RuntimeError, match="HOME_ASSISTANT_MQTT_USERNAME must be a name of its own"):
        create_app(clash)


def test_a_login_of_another_role_is_never_taken_over(broker_admin):
    dynsec.ensure_event_roles(broker_admin)
    hub, secret = "hub-" + secrets.token_hex(5), "mph_" + secrets.token_urlsafe(24)
    ingest, ingest_password = "ing-" + secrets.token_hex(4), secrets.token_urlsafe(24)
    broker_admin.create_device(hub, secret)
    broker_admin.ensure_ingest_user(ingest, ingest_password, clientid=ingest)
    try:
        for name in (hub, ingest):
            with pytest.raises(dynsec.BrokerError, match="already exists for something else"):
                dynsec.ensure_login(
                    broker_admin, name, HA_PASSWORD, dynsec.HOME_ASSISTANT_ROLE, clientid=name
                )
        # both still sign in with their own passwords
        for name, password in ((hub, secret), (ingest, ingest_password)):
            client, ok = connect(name, password, cid=name)
            stop(client)
            assert ok, name
    finally:
        broker_admin.delete_device(hub)
        broker_admin._run([{"command": "deleteClient", "username": ingest}], tolerate=("not found",))


def test_a_login_is_bound_to_its_client_id_and_its_password_follows_the_setting(broker_admin):
    dynsec.ensure_event_roles(broker_admin)
    name = "evt-" + secrets.token_hex(4)
    first, second = "test-first-" + secrets.token_hex(8), "test-second-" + secrets.token_hex(8)
    # an older login with no client id, as an earlier version left it
    broker_admin._run(
        [
            {
                "command": "createClient",
                "username": name,
                "password": first,
                "roles": [{"rolename": dynsec.EVENTS_ROLE}],
            }
        ]
    )
    try:
        dynsec.ensure_login(broker_admin, name, second, dynsec.EVENTS_ROLE, clientid=name)
        for password, cid, want in (
            (first, name, False),
            (second, "other-" + name, False),
            (second, name, True),
        ):
            client, ok = connect(name, password, cid=cid)
            stop(client)
            assert ok is want, (password, cid)
    finally:
        broker_admin._run([{"command": "deleteClient", "username": name}], tolerate=("not found",))


def test_the_events_login_writes_discovery_only_under_its_own_node(ha_broker):
    user, password = ha_broker
    client, ok = connect(user, password, cid=user)
    assert ok
    try:
        assert publish(client, "homeassistant/binary_sensor/melophos/hub-x_practising/config") is True
        for topic in (
            "homeassistant/binary_sensor/other/hub-x_practising/config",
            "homeassistant/switch/lights/config",
            "melophos/hub-x/notes",
        ):
            assert publish(client, topic) is not True, topic
    finally:
        stop(client)


def test_a_rule_taken_out_of_the_list_leaves_the_broker(broker_admin):
    dynsec.ensure_event_roles(broker_admin)
    broker_admin._run(
        [dynsec.DynsecBroker._acl(dynsec.EVENTS_ROLE, "publishClientSend", "homeassistant/#")],
        tolerate=("already",),
    )
    dynsec.ensure_event_roles(broker_admin)
    role = broker_admin._send([{"command": "getRole", "rolename": dynsec.EVENTS_ROLE}])[0]["data"]["role"]
    assert ("publishClientSend", "homeassistant/#") not in {(a["acltype"], a["topic"]) for a in role["acls"]}


def test_discovery_goes_out_on_connect_on_a_birth_and_before_a_new_hubs_first_event(ha_broker):
    user, password = ha_broker
    ha = home_assistant()
    sink = ev.MqttEvents(dynsec_host(), dynsec_port(), user, password, lambda: ["hub-known"])
    try:
        known = {t for t, _ in discovery("hub-known")}
        # on connect, with no birth message at all
        assert wait_for(lambda: known <= set(config_topics(ha)))
        ha.got.clear()
        # Home Assistant restarting: its birth message brings discovery again
        assert publish(ha, "homeassistant/status", b"online") is True
        assert wait_for(lambda: known <= set(config_topics(ha)))
        # a new hub's first event comes after its discovery and about 2 seconds later
        ha.got.clear()
        sink.handle({"event": "session.started", "session_id": "s1", "device_id": "hub-new"})
        state = "melophos/events/hub-new/session"
        assert wait_for(lambda: state in [t for t, _ in ha.got])
        order = [t for t, _ in ha.got]
        assert {t for t, _ in discovery("hub-new")} <= set(order[: order.index(state)])
    finally:
        sink.close()
        stop(ha)


def test_a_new_hubs_first_event_waits_for_its_discovery(ha_broker):
    user, password = ha_broker
    sink = ev.MqttEvents(dynsec_host(), dynsec_port(), user, password, lambda: [])
    try:
        assert wait_for(sink.connected.is_set)
        began = time.monotonic()
        sink.handle({"event": "session.started", "session_id": "s1", "device_id": "hub-fresh"})
        assert time.monotonic() - began >= ev.FIRST_EVENT_SECONDS - 0.1
        began = time.monotonic()
        sink.handle({"event": "session.finished", "session_id": "s1", "device_id": "hub-fresh"})
        assert time.monotonic() - began < 0.5
    finally:
        sink.close()


def test_a_flood_of_birth_messages_is_answered_once(ha_broker):
    user, password = ha_broker
    ha = home_assistant()
    hubs = [f"hub-{i:010d}" for i in range(20)]
    sink = ev.MqttEvents(dynsec_host(), dynsec_port(), user, password, lambda: hubs)
    try:
        assert wait_for(lambda: len(config_topics(ha)) >= 2 * len(hubs))
        time.sleep(0.5)
        ha.got.clear()
        for _ in range(50):
            ha.publish("homeassistant/status", b"online", qos=0)
        time.sleep(3.0)
        # one answer: each hub's two configs once, not fifty times
        assert len(config_topics(ha)) == 2 * len(hubs)
        # and session events are not held up behind it
        began = time.monotonic()
        sink.handle({"event": "session.started", "session_id": "s", "device_id": hubs[0]})
        assert wait_for(lambda: f"melophos/events/{hubs[0]}/session" in [t for t, _ in ha.got], seconds=2)
        assert time.monotonic() - began < 2
    finally:
        sink.close()
        stop(ha)


def test_only_paired_hubs_are_announced(client):
    paired = pair(client, sign_up(client))
    from .helpers import new_hub

    waiting = new_hub(client)
    found = ev.paired_devices(client.app)()
    assert paired.device_id in found and waiting.device_id not in found


def test_a_second_end_of_a_session_is_not_announced_again(settings, database_url, client):
    hub = pair(client, sign_up(client))
    got = Collect()
    relay = SessionEventRelay(database_url, [got]).start()
    try:
        assert wait_for(relay.listening.is_set)
        with psycopg.connect(database_url, autocommit=True) as conn:
            row = conn.execute(
                "INSERT INTO practice_sessions (device_id, profile_id, started_at) VALUES (%s, 'p', now()) RETURNING id",
                (hub.device_id,),
            ).fetchone()
            conn.execute("UPDATE practice_sessions SET ended_at = now() WHERE id = %s", (row[0],))
            conn.execute(
                "UPDATE practice_sessions SET ended_at = now() + interval '1 second' WHERE id = %s", (row[0],)
            )
        assert wait_for(lambda: len(got.events) == 2)
        time.sleep(1.0)
        assert [e["event"] for e in got.events] == ["session.started", "session.finished"]
    finally:
        relay.stop()


def test_the_old_home_assistant_settings_are_warned_about(ha_settings, monkeypatch, caplog):
    monkeypatch.setenv("HOME_ASSISTANT_URL", "http://ha.invalid:8123")
    with caplog.at_level("WARNING", logger="melophos.events"), TestClient(create_app(ha_settings)):
        pass
    assert any("HOME_ASSISTANT_URL is set but no longer used" in r.getMessage() for r in caplog.records)


def dynsec_host():
    from .conftest import BROKER_HOST

    return BROKER_HOST


def dynsec_port():
    from .conftest import BROKER_PORT

    return BROKER_PORT


def test_a_birth_inside_the_window_is_answered_once_at_its_end(ha_broker, monkeypatch):
    monkeypatch.setattr(ev, "BIRTH_SECONDS", 2.0)
    user, password = ha_broker
    ha = home_assistant()
    hubs = ["hub-0000000001", "hub-0000000002"]
    per_answer = 2 * len(hubs)
    sink = ev.MqttEvents(dynsec_host(), dynsec_port(), user, password, lambda: hubs)
    try:
        assert wait_for(lambda: len(config_topics(ha)) >= per_answer)
        time.sleep(0.5)
        ha.got.clear()
        # Home Assistant reloads twice, one second apart: the second lands inside the window
        assert publish(ha, "homeassistant/status", b"online") is True
        began = time.monotonic()
        assert wait_for(lambda: len(config_topics(ha)) == per_answer)
        time.sleep(1.0)
        assert publish(ha, "homeassistant/status", b"online") is True
        time.sleep(0.3)
        assert len(config_topics(ha)) == per_answer  # not answered at once
        assert wait_for(lambda: len(config_topics(ha)) == 2 * per_answer, seconds=4)
        assert time.monotonic() - began >= ev.BIRTH_SECONDS - 0.2  # but at the end of the window
        # a flood inside the next window still brings exactly one more answer
        for _ in range(30):
            ha.publish("homeassistant/status", b"online", qos=0)
        assert wait_for(lambda: len(config_topics(ha)) == 3 * per_answer, seconds=5)
        time.sleep(ev.BIRTH_SECONDS + 1.0)
        assert len(config_topics(ha)) == 3 * per_answer
    finally:
        sink.close()
        stop(ha)
