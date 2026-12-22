"""Session start and end, told to Home Assistant over MQTT and to WLED room lights.

The database announces each start and end with NOTIFY (migration 015), whether the session came over HTTP or MQTT,
so nothing is stored for this. One server process relays them: the relay holds an advisory lock while it listens,
so replicas of the server never send an event twice and another one takes over if the holder stops.

What Home Assistant gets, on a broker login that can read only these topics:
- `melophos/events/<device_id>/session`: `{"event": "session.started" | "session.finished", "session_id",
  "device_id"}`, never retained
- discovery under `homeassistant/<component>/melophos/<device_id>_<what>/config`: a "Practising" binary sensor and
  a "Session" event entity per paired hub. The broker keeps no retained messages, so discovery is sent when the
  relay connects, again when Home Assistant announces itself online (at most once every 30 seconds) and before the
  first event of a hub it has not announced yet. That first event waits until 2 seconds after the announcement, so
  Home Assistant has made the entities before the event arrives

Announcing runs on a thread of its own, never on paho's network thread, so a flood of birth messages cannot hold up
the session events behind it.
"""

import contextlib
import json
import logging
import os
import queue
import threading
import time
from collections.abc import Callable
from typing import Any, Protocol

import psycopg
from fastapi import FastAPI

from ..broker import (
    EVENTS_ROLE,
    HA_STATUS_TOPIC,
    HOME_ASSISTANT_ROLE,
    DynsecBroker,
    ensure_event_roles,
    ensure_login,
    event_topic,
)
from ..config import Settings
from .wled import LightsUnresolved, UnsafeLights, WledJson

log = logging.getLogger("melophos.events")

CHANNEL = "melophos_session_events"
RELAY_LOCK = 727_015  # the advisory lock key the relaying process holds
RETRY_SECONDS = 5.0
# how long stop() waits for the relay thread: longer than any one dispatch can take (a hub's first Home Assistant
# event waits FIRST_EVENT_SECONDS and the lights never block it), so sinks are closed only once nothing uses them
STOP_SECONDS = 30.0
# session events waiting for the lights. A dead controller can take a whole outbound deadline a send, so the oldest
# waiting state is dropped rather than letting the queue grow
LIGHTS_QUEUE = 8
# Home Assistant's birth message is answered at most this often
BIRTH_SECONDS = 30.0
# a hub's first event waits this long after its discovery, so Home Assistant has made the entities by then
FIRST_EVENT_SECONDS = 2.0
# a lost finish turns the Practising sensor unavailable after this long instead of leaving it on for good
EXPIRE_AFTER_SECONDS = 6 * 3600
ORIGIN = {"name": "MELOPHOS", "support_url": "https://github.com/melophos/melophos"}


class Sink(Protocol):
    def handle(self, event: dict[str, Any]) -> None: ...

    def close(self) -> None: ...


def discovery(device_id: str) -> list[tuple[str, dict[str, Any]]]:
    """Home Assistant MQTT discovery for one hub: a binary sensor that is on while a session runs and an event
    entity that fires on each start and end. Only the device id is used, never a name an account chose."""
    state_topic = event_topic(device_id)
    device = {
        "identifiers": [f"melophos_{device_id}"],
        "name": f"MELOPHOS {device_id}",
        "manufacturer": "MELOPHOS",
        "model": "Hub",
    }
    return [
        (
            f"homeassistant/binary_sensor/melophos/{device_id}_practising/config",
            {
                "name": "Practising",
                "unique_id": f"melophos_{device_id}_practising",
                "state_topic": state_topic,
                "value_template": "{{ 'ON' if value_json.event == 'session.started' else 'OFF' }}",
                "device_class": "running",
                "expire_after": EXPIRE_AFTER_SECONDS,
                "device": device,
                "origin": ORIGIN,
            },
        ),
        (
            f"homeassistant/event/melophos/{device_id}_session/config",
            {
                "name": "Session",
                "unique_id": f"melophos_{device_id}_session",
                "state_topic": state_topic,
                "event_types": ["session.started", "session.finished"],
                "value_template": '{ "event_type": "{{ value_json.event }}" }',
                "device": device,
                "origin": ORIGIN,
            },
        ),
    ]


class MqttEvents:
    """The publisher. Its login may send only event and discovery topics and read Home Assistant's status."""

    def __init__(
        self,
        host: str,
        port: int,
        username: str,
        password: str,
        devices: Callable[[], list[str]],
        client_id: str | None = None,
    ) -> None:
        import paho.mqtt.client as mqtt
        from paho.mqtt.enums import CallbackAPIVersion

        self._devices = devices
        # each announced hub and when its discovery went out
        self._announced: dict[str, float] = {}
        self._lock = threading.Lock()
        self.connected = threading.Event()
        self._last_birth = float("-inf")
        # a birth inside the window is answered once at its end, so a second reload of Home Assistant is not missed
        self._deferred = False
        # set by paho's thread, served by the announcer thread below
        self._again = threading.Event()
        self._closing = threading.Event()
        self._announcer = threading.Thread(target=self._announce_loop, name="ha-discovery", daemon=True)
        self._announcer.start()
        self._client = mqtt.Client(
            CallbackAPIVersion.VERSION2, client_id=client_id or username, protocol=mqtt.MQTTv5
        )
        self._client.username_pw_set(username, password)
        self._client.on_connect = self._on_connect
        self._client.on_message = self._on_message
        self._client.on_disconnect = lambda *_args: self.connected.clear()
        self._client.reconnect_delay_set(min_delay=1, max_delay=30)
        self._client.connect_async(host, port, keepalive=30)
        self._client.loop_start()

    def _on_connect(self, client: Any, _u: object, _f: object, reason: object, _p: object) -> None:
        if getattr(reason, "is_failure", False):
            log.error("the broker refused the events login: %s", reason)
            return
        client.subscribe(HA_STATUS_TOPIC, qos=1)
        self.connected.set()
        self._again.set()

    def _on_message(self, _c: object, _u: object, message: Any) -> None:
        if message.topic != HA_STATUS_TOPIC or bytes(message.payload).strip() != b"online":
            return
        now = time.monotonic()
        with self._lock:
            if now - self._last_birth < BIRTH_SECONDS:
                self._deferred = True
                return
            self._last_birth = now
        self._again.set()

    def _announce_loop(self) -> None:
        while not self._closing.is_set():
            if self._again.wait(0.2):
                self._again.clear()
            else:
                now = time.monotonic()
                with self._lock:
                    due = self._deferred and now - self._last_birth >= BIRTH_SECONDS
                    if due:
                        self._deferred = False
                        self._last_birth = now
                if not due:
                    continue
            with self._lock:
                self._announced.clear()
            self.announce_all()

    def announce(self, device_id: str) -> float:
        """Sends a hub's discovery unless it went out already. Returns when it went out."""
        with self._lock:
            sent = self._announced.get(device_id)
            if sent is not None:
                return sent
            sent = self._announced[device_id] = time.monotonic()
        for topic, payload in discovery(device_id):
            self._client.publish(topic, json.dumps(payload, separators=(",", ":")), qos=1)
        return sent

    def announce_all(self) -> None:
        try:
            devices = self._devices()
        except Exception:
            log.exception("could not list the hubs to announce")
            return
        for device_id in devices:
            self.announce(device_id)

    def handle(self, event: dict[str, Any]) -> None:
        device_id = str(event["device_id"])
        wait = self.announce(device_id) + FIRST_EVENT_SECONDS - time.monotonic()
        if wait > 0:
            time.sleep(wait)
        body = {k: event[k] for k in ("event", "session_id", "device_id")}
        self._client.publish(event_topic(device_id), json.dumps(body, separators=(",", ":")), qos=1)

    def close(self) -> None:
        self._closing.set()
        self._client.disconnect()
        self._client.loop_stop()
        self._announcer.join(timeout=5)


class WledLights:
    """The room lights come on when a session starts and go off when it ends. Per-note colour waits on issue #188.

    Sends go through a short queue on a thread of their own, so a slow or dead controller never holds up the relay
    or Home Assistant's events."""

    def __init__(self, sender: Any) -> None:
        self._sender = sender
        self._queue: queue.Queue[dict[str, object] | None] = queue.Queue(maxsize=LIGHTS_QUEUE)
        self._thread = threading.Thread(target=self._run, name="wled-lights", daemon=True)
        self._thread.start()

    def handle(self, event: dict[str, Any]) -> None:
        started = event["event"] == "session.started"
        state: dict[str, object] = {"on": started, "transition": 7}
        while True:
            try:
                self._queue.put_nowait(state)
                return
            except queue.Full:
                with contextlib.suppress(queue.Empty):
                    self._queue.get_nowait()

    def _run(self) -> None:
        while True:
            state = self._queue.get()
            if state is None:
                return
            try:
                result = self._sender.send(state)
            except Exception:
                log.exception("sending to WLED failed")
                continue
            if not result.ok:
                log.warning("WLED did not take the state: %s", result.error)

    def close(self, wait: float = 2.0) -> None:
        with contextlib.suppress(queue.Full):
            self._queue.put(None, timeout=wait)
        self._thread.join(timeout=wait)


class SessionEventRelay:
    def __init__(self, database_url: str, sinks: list[Sink]) -> None:
        self._url = database_url
        self.sinks = sinks
        self._stop = threading.Event()
        self.listening = threading.Event()
        self._thread = threading.Thread(target=self._run, name="session-events", daemon=True)

    def start(self) -> "SessionEventRelay":
        self._thread.start()
        return self

    def stop(self) -> None:
        self._stop.set()
        if self._thread.is_alive():
            self._thread.join(timeout=STOP_SECONDS)
        if self._thread.is_alive():
            log.warning("the session event relay did not stop in time, its sinks are closed anyway")
        for sink in self.sinks:
            try:
                sink.close()
            except Exception:
                log.exception("closing an event sink failed")

    def _run(self) -> None:
        while not self._stop.is_set():
            try:
                self._listen()
            except (psycopg.Error, OSError):
                log.warning("the session event relay lost its database connection, retrying", exc_info=True)
            self.listening.clear()
            self._stop.wait(RETRY_SECONDS)

    def _listen(self) -> None:
        with psycopg.connect(self._url, autocommit=True, connect_timeout=5) as conn:
            # one relaying process across replicas. The lock is held for as long as this connection lives
            while not self._stop.is_set():
                row = conn.execute("SELECT pg_try_advisory_lock(%s)", (RELAY_LOCK,)).fetchone()
                if row and row[0]:
                    break
                self._stop.wait(RETRY_SECONDS)
            else:
                return
            conn.execute(f"LISTEN {CHANNEL}")
            self.listening.set()
            while not self._stop.is_set():
                for note in conn.notifies(timeout=1.0):
                    self.dispatch(note.payload)

    def dispatch(self, payload: str) -> None:
        try:
            event = json.loads(payload)
        except ValueError:
            return
        if not isinstance(event, dict) or event.get("event") not in ("session.started", "session.finished"):
            return
        for sink in self.sinks:
            try:
                sink.handle(event)
            except Exception:
                # one sink failing (lights unplugged, broker away) must never stop the others or the relay
                log.exception("an event sink failed")


def paired_devices(app: FastAPI) -> Callable[[], list[str]]:
    def load() -> list[str]:
        with app.state.pool.connection() as conn:
            rows = conn.execute("SELECT id FROM devices WHERE owner_id IS NOT NULL ORDER BY id").fetchall()
        return [str(r["id"]) for r in rows]

    return load


def events_login(settings: Settings) -> str:
    return f"{settings.mqtt_username}-{settings.mqtt_instance}-events"


def start_for(app: FastAPI) -> SessionEventRelay | None:
    """Start the relay when Home Assistant or WLED is configured. Nothing runs otherwise."""
    settings: Settings = app.state.settings
    sinks: list[Sink] = []
    broker = app.state.broker
    for old in ("HOME_ASSISTANT_URL", "HOME_ASSISTANT_TOKEN"):
        if os.getenv(old):
            log.warning(
                "%s is set but no longer used: Home Assistant now reads session events from the broker with"
                " HOME_ASSISTANT_MQTT_USERNAME and HOME_ASSISTANT_MQTT_PASSWORD. See docs/integrations.md",
                old,
            )
    # the lights first, so a hub's first Home Assistant event waiting for its discovery never holds them up
    if settings.wled_host:
        try:
            sinks.append(WledLights(WledJson(settings.wled_host, app.state.resolver)))
        except LightsUnresolved as error:
            # a name that does not resolve yet (the controller is off, the router has not given it a name) is no
            # reason to stop the whole server. Lights stay off until the next start
            log.warning("running without lights: %s", error)
        except UnsafeLights as error:
            # the operator set an address the server will not send to, so the start stops with the reason
            raise RuntimeError(f"refusing to start: {error}") from error
    try:
        _home_assistant(app, settings, broker, sinks)
    except BaseException:
        # nothing that was started may outlive a start that failed
        for sink in sinks:
            with contextlib.suppress(Exception):
                sink.close()
        raise
    if not sinks:
        return None
    relay = SessionEventRelay(settings.database_url, sinks).start()
    app.state.events = relay
    return relay


def _home_assistant(app: FastAPI, settings: Settings, broker: object, sinks: list[Sink]) -> None:
    if settings.home_assistant_mqtt_username and isinstance(broker, DynsecBroker):
        ensure_event_roles(broker)
        login = events_login(settings)
        ensure_login(broker, login, settings.mqtt_password, EVENTS_ROLE, clientid=login)
        # bound to its own name as client id, so this login can never connect as the ingest, events or a hub
        # client and end that client's session. Home Assistant must use the same client id
        ensure_login(
            broker,
            settings.home_assistant_mqtt_username,
            settings.home_assistant_mqtt_password,
            HOME_ASSISTANT_ROLE,
            clientid=settings.home_assistant_mqtt_username,
        )
        sinks.append(
            MqttEvents(
                settings.mqtt_host, settings.mqtt_port, login, settings.mqtt_password, paired_devices(app)
            )
        )
