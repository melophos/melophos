"""Publishes a session the way a hub does: status, notes batches every 250 ms of playing, then the session."""

import hashlib
import hmac
import json
import time
from collections import deque
from collections.abc import Callable
from dataclasses import dataclass, field
from datetime import UTC, datetime
from typing import Any

import paho.mqtt.client as mqtt
from paho.mqtt.enums import CallbackAPIVersion

BATCH_MS = 250
ACK_TIMEOUT = 5.0
CONNECT_TIMEOUT = 10.0
# docs/protocol.md: a notes message holds 1 to 1 000 events. The server allows a hub 10 messages a second on
# average and up to 2 400 at once after a quiet spell. It asks a hub to pace itself at one message every
# 110 ms
MAX_EVENTS_PER_MESSAGE = 1000
# the pacer sends at most RATE_MESSAGES in any PACE_WINDOW_S seconds: one every 110 ms, under the server's
# average with room to spare, so the simulator never leans on the credit a real hub keeps for a backlog
RATE_MESSAGES = 1
PACE_WINDOW_S = 0.110


class BrokerRefused(Exception):
    """The broker refused the login: the login is wrong or removed or the hub is not claimed yet."""


class BrokerUnreachable(Exception):
    """The broker closed the connection or never answered the login, so nothing is known about the login."""


@dataclass
class PublishReport:
    sent: int = 0
    refused: list[str] = field(default_factory=list)  # topics the broker refused, by reason
    session_ref: str = ""


def batches(
    events: list[dict[str, Any]], window_ms: int = BATCH_MS, limit: int = MAX_EVENTS_PER_MESSAGE
) -> list[list[dict[str, Any]]]:
    """Group time-ordered events into windows of `window_ms`, one message each. A window with more than
    `limit` events is split, since the server skips a whole notes message that holds more."""
    grouped: dict[int, list[dict[str, Any]]] = {}
    for event in sorted(events, key=lambda e: e["t_ms"]):
        grouped.setdefault(event["t_ms"] // window_ms, []).append(event)
    return [grouped[k][i : i + limit] for k in sorted(grouped) for i in range(0, len(grouped[k]), limit)]


class Pacer:
    """Holds each message back until it is no more than the `count`-th in any `window_s` seconds, counted the
    way the server counts: a message stays in the window until more than `window_s` seconds have passed."""

    def __init__(
        self,
        count: int = RATE_MESSAGES,
        window_s: float = PACE_WINDOW_S,
        clock: Callable[[], float] = time.monotonic,
        sleep: Callable[[float], None] = time.sleep,
    ) -> None:
        self._count, self._window = count, window_s
        self._clock, self._sleep = clock, sleep
        self._sent: deque[float] = deque()

    def wait(self) -> None:
        now = self._clock()
        while self._sent and now - self._sent[0] > self._window:
            self._sent.popleft()
        if len(self._sent) >= self._count:
            # until the oldest has left the window, then a millisecond more so it has left by the strict rule
            self._sleep(self._sent[0] + self._window - now + 0.001)
            self._sent.popleft()
            now = self._clock()
        self._sent.append(now)


def encode(payload: dict[str, Any]) -> bytes:
    return json.dumps(payload, separators=(",", ":")).encode()


def broker_password(device_secret: str) -> str:
    """The broker password: HMAC-SHA256 keyed with the device secret over the ASCII text `mqtt`, as 64 lower
    case hex characters. The HTTP API wants the device secret itself, so this value is useless there."""
    return hmac.new(device_secret.encode(), b"mqtt", hashlib.sha256).hexdigest()


class HubLink:
    """One MQTT connection signed in as the hub. The broker's rules decide what it may publish."""

    def __init__(
        self, host: str, port: int, device_id: str, secret: str, tls: bool = False, ca_file: str | None = None
    ) -> None:
        self.device_id = device_id
        self._connected = False
        self._refused: str | None = None
        self._closed: str | None = None
        self._client = mqtt.Client(CallbackAPIVersion.VERSION2, client_id=device_id, protocol=mqtt.MQTTv5)
        self._client.username_pw_set(device_id, broker_password(secret))
        if tls:
            # the certificate is checked against the host name. ca_file names the authority to trust when the
            # system does not know it (your own authority or the self-signed certificate itself)
            self._client.tls_set(ca_certs=ca_file)
        self._acks: dict[int, bool] = {}  # message id to "the broker accepted it"
        self._client.on_publish = self._on_publish
        self._client.on_connect = self._on_connect
        self._client.on_disconnect = self._on_disconnect
        self._host, self._port = host, port

    def _on_publish(self, _c: mqtt.Client, _u: object, mid: int, reason: object, _p: object) -> None:
        self._acks[mid] = not getattr(reason, "is_failure", False)

    def _on_connect(self, _c: mqtt.Client, _u: object, _f: object, reason: object, _p: object) -> None:
        if getattr(reason, "is_failure", False):
            self._refused = str(reason)
        else:
            self._connected = True

    def _on_disconnect(self, _c: mqtt.Client, _u: object, _f: object, reason: object, _p: object) -> None:
        if not self._connected:
            self._closed = str(reason)

    def __enter__(self) -> "HubLink":
        self._client.connect(self._host, self._port, keepalive=30)
        self._client.loop_start()
        # the broker answers the login once. a refusal is final for this connection, so it is reported at once
        # rather than as every publish timing out. a closed connection ends the wait too
        deadline = time.monotonic() + CONNECT_TIMEOUT
        while (
            not self._connected
            and self._refused is None
            and self._closed is None
            and time.monotonic() < deadline
        ):
            time.sleep(0.005)
        if not self._connected:
            # read before the link is torn down: with the loop stopped paho sends our own disconnect at once
            # and reports it as the connection closing, which would hide a broker that never answered
            refused, closed = self._refused, self._closed
            self._client.loop_stop()
            self._client.disconnect()
            if refused is not None:
                raise BrokerRefused(f"the broker refused the login ({refused})")
            if closed is not None:
                raise BrokerUnreachable(f"the broker closed the connection before answering ({closed})")
            raise BrokerUnreachable(f"the broker did not answer the login within {CONNECT_TIMEOUT:.0f} s")
        return self

    def __exit__(self, *_exc: object) -> None:
        self._client.disconnect()
        self._client.loop_stop()

    def publish(self, topic: str, payload: dict[str, Any] | bytes) -> bool:
        """Publish at QoS 1 and wait for the broker. False means the broker refused it."""
        # compact: a full notes batch of 1 000 events stays under the server's 64 KiB only without spaces
        body = payload if isinstance(payload, bytes) else encode(payload)
        info = self._client.publish(topic, body, qos=1)
        deadline = time.monotonic() + ACK_TIMEOUT
        while info.mid not in self._acks and time.monotonic() < deadline:
            time.sleep(0.005)
        return self._acks.get(info.mid, False)


def run_session(
    host: str,
    port: int,
    device_id: str,
    secret: str,
    boot: int,
    profile_id: str,
    events: list[dict[str, Any]],
    firmware: str = "sim-0.1.0",
    mode: str = "free",
    tls: bool = False,
    ca_file: str | None = None,
    pacer: Pacer | None = None,
) -> PublishReport:
    started = datetime.now(UTC)
    ref = f"sim-{boot}-{int(started.timestamp())}"
    report = PublishReport(session_ref=ref)
    seq = {"status": 0, "notes": 0, "session": 0}

    def stamp(kind: str) -> dict[str, int]:
        seq[kind] += 1
        return {"boot": boot, "seq": seq[kind]}

    with HubLink(host, port, device_id, secret, tls=tls, ca_file=ca_file) as link:
        messages: list[tuple[str, dict[str, Any]]] = [
            (
                "status",
                {
                    **stamp("status"),
                    "firmware": firmware,
                    "profile_id": profile_id,
                    "inputs": ["network"],
                    "dropped_events": 0,
                },
            )
        ]
        for batch in batches(events):
            messages.append(
                (
                    "notes",
                    {
                        **stamp("notes"),
                        "session_ref": ref,
                        "started_at": started.isoformat(),
                        "profile_id": profile_id,
                        "events": batch,
                    },
                )
            )
        messages.append(
            (
                "session",
                {
                    **stamp("session"),
                    "session_ref": ref,
                    "started_at": started.isoformat(),
                    "profile_id": profile_id,
                    "mode": mode,
                },
            )
        )
        pacer = pacer or Pacer()
        for kind, payload in messages:
            topic = f"melophos/{device_id}/{kind}"
            pacer.wait()
            if link.publish(topic, payload):
                report.sent += 1
            else:
                report.refused.append(topic)
    return report
