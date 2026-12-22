"""WLED: the note mapping, DDP bytes as the spec lays them out, the UDP and JSON senders and where they may send."""

import json
import logging
import socket
import threading
import time
from pathlib import Path

import psycopg
import pytest
from fastapi.testclient import TestClient

from app.config import Settings
from app.integrations import events, wled
from app.main import create_app
from app.outbound import SendResult

from .helpers import pair, send_session, sign_up
from .receiver import Receiver

# written out from the DDP spec by hand, not produced by the encoder: flags, sequence, type, id, offset, length, data.
# The hub's encoder makes the same bytes, see test_every_shared_vector_gives_the_hubs_bytes below
VECTORS = [
    # note, velocity, one pixel as a DDP packet with sequence 1 and push
    (60, 100, "41 01 0b 01 00000000 0003 c80000"),  # C: red at 200
    (64, 64, "41 01 0b 01 00000000 0003 008000"),  # E: green at 128
    (67, 127, "41 01 0b 01 00000000 0003 007ffe"),  # G: 0 127 255 at 254
    (61, 1, "41 01 0b 01 00000000 0003 080400"),  # C sharp at the floor of 8
    (69, 100, "41 01 0b 01 00000000 0003 6400c8"),  # A: 127 0 255 at 200, the hub's own fill example
    (71, 0, "41 01 0b 01 00000000 0003 000000"),  # a release clears the frame
]
SHARED = Path(__file__).resolve().parents[2] / "firmware" / "test" / "data" / "wled_vectors.txt"


def packet(text: str) -> bytes:
    return bytes.fromhex(text.replace(" ", ""))


@pytest.mark.parametrize(("note", "velocity", "expected"), VECTORS)
def test_ddp_packets_are_byte_exact(note, velocity, expected):
    frame = wled.frame_for_note(note, velocity, 1)
    assert wled.ddp_packets(frame) == [packet(expected)]


def test_the_hubs_own_packet_examples_come_out_the_same():
    # firmware/test/test_ddp: one packet with an offset and a push with no data
    data = bytes([0xFF, 0x00, 0x00, 0x00, 0x80, 0xFF])
    assert wled.ddp_packet(3, 0x01020304, data, True) == packet("41 03 0b 01 01020304 0006 ff0000 0080ff")
    assert wled.ddp_packet(0, 0, b"", True) == packet("41 00 0b 01 00000000 0000")
    long = wled.ddp_packet(15, 0, b"\x11" * 1440, False)
    assert (len(long), long[0], long[1], long[8], long[9]) == (1450, 0x40, 0x0F, 0x05, 0xA0)


def test_a_long_frame_is_split_into_whole_pixels_with_push_only_on_the_last_packet():
    frame = bytes(range(150)) * 20  # 1000 pixels, 3000 bytes
    packets = wled.ddp_packets(frame, last_sequence=14)
    assert [p[:10] for p in packets] == [
        packet("40 0f 0b 01 00000000 05a0"),
        packet("40 01 0b 01 000005a0 05a0"),  # the sequence goes on to 1, never 0
        packet("41 02 0b 01 00000b40 0078"),
    ]
    assert b"".join(p[10:] for p in packets) == frame


def test_an_empty_frame_is_one_push_with_no_data():
    assert wled.ddp_packets(b"") == [packet("41 01 0b 01 00000000 0000")]


def test_frames_and_packets_the_hub_refuses_are_refused():
    with pytest.raises(ValueError):
        wled.ddp_packets(b"\x01\x02")  # not whole pixels
    with pytest.raises(ValueError):
        wled.ddp_packets(bytes(4097 * 3))  # past the hub's 4096 lights
    assert len(wled.ddp_packets(bytes(4096 * 3))) == 9
    for args in ((16, 0, b"\x00" * 3), (1, 0, b"\x00" * 1443), (1, 0xFFFFFFFE, b"\x00" * 3)):
        with pytest.raises(ValueError):
            wled.ddp_packet(*args, False)
    assert len(wled.ddp_packet(1, 0xFFFFFFFC, b"\x00" * 3, False)) == 13


def test_scaling_rounds_half_up_like_the_hub():
    assert wled.scale_colour((255, 127, 0), 255) == (255, 127, 0)
    assert wled.scale_colour((255, 127, 0), 128) == (128, 64, 0)  # 63.75 rounds up
    assert wled.scale_colour((255, 127, 0), 8) == (8, 4, 0)
    assert wled.scale_colour((255, 127, 0), 0) == (0, 0, 0)


def shared_vectors() -> tuple[dict[int, list[int]], dict[int, int]]:
    pitches, brightness = {}, {}
    for line in SHARED.read_text().splitlines():
        if line.startswith("#") or not line.strip():
            continue
        kind, *values = line.split("\t")
        numbers = [int(v) for v in values]
        if kind == "pitch":
            pitches[numbers[0]] = numbers[1:]
        else:
            assert kind == "bright", line
            brightness[numbers[0]] = numbers[1]
    return pitches, brightness


@pytest.mark.skipif(not SHARED.is_file(), reason="firmware/ is not part of this checkout")
def test_every_shared_vector_gives_the_hubs_bytes():
    pitches, brightness = shared_vectors()
    assert len(pitches) == 17 and sorted(brightness) == list(range(128))
    for note, colour in pitches.items():
        assert wled.state_for_note(note, 64)["seg"] == [{"col": [colour]}], note
    for velocity, level in brightness.items():
        assert wled.state_for_note(60, velocity)["bri"] == level, velocity
        assert wled.velocity_brightness(velocity) == level, velocity
    # every shared colour at every velocity, as a two-light DDP frame, against the hub's arithmetic written out
    for note, (r, g, b) in pitches.items():
        for velocity, level in brightness.items():
            if velocity == 0:
                want = bytes(6)  # a note-off clears the frame on the hub
            else:
                want = (
                    bytes(((r * level + 127) // 255, (g * level + 127) // 255, (b * level + 127) // 255)) * 2
                )
            frame = wled.frame_for_note(note, velocity, 2)
            assert frame == want, (note, velocity)
            assert wled.ddp_packets(frame) == [packet("41 01 0b 01 00000000 0006") + want]


def test_same_pitch_class_same_colour_and_velocity_sets_brightness():
    assert wled.colour_for_note(60, 100) == wled.colour_for_note(72, 100) == wled.colour_for_note(48, 100)
    assert wled.state_for_note(60, 127)["bri"] == 254
    assert sum(wled.colour_for_note(60, 30)) < sum(wled.colour_for_note(60, 120))


def test_the_udp_sender_delivers_each_packet_with_the_next_sequence():
    receiver = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    receiver.bind(("127.0.0.1", 0))
    receiver.settimeout(2)
    sender = wled.DdpSender("127.0.0.1", port=receiver.getsockname()[1])
    try:
        sequences = []
        for i in range(16):
            frame = wled.frame_for_note(60 + i, 100, 4)
            assert sender.send_frame(frame) == 1
            got, _ = receiver.recvfrom(2048)
            assert got == wled.ddp_packet(got[1], 0, frame, True)
            sequences.append(got[1])
        assert sequences == [*range(1, 16), 1]
        long = bytes(range(240)) * 10  # 800 pixels, two packets
        assert sender.send_frame(long) == 2
        first, second = receiver.recvfrom(2048)[0], receiver.recvfrom(2048)[0]
        assert (first[0], first[1], second[0], second[1]) == (0x40, 2, 0x41, 3)
        assert first[10:] + second[10:] == long
    finally:
        sender.close()
        receiver.close()


class Clock:
    def __init__(self) -> None:
        self.now = 100.0

    def __call__(self) -> float:
        return self.now


def udp_receiver(timeout: float = 2.0) -> socket.socket:
    receiver = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    receiver.bind(("127.0.0.1", 0))
    receiver.settimeout(timeout)
    return receiver


def test_a_held_note_is_sent_again_inside_the_wled_timeout_and_a_cleared_frame_is_not():
    receiver, clock = udp_receiver(), Clock()
    sender = wled.DdpSender("127.0.0.1", port=receiver.getsockname()[1], clock=clock)
    held = wled.frame_for_note(60, 100, 4)
    try:
        sender.send_frame(held)
        assert receiver.recvfrom(2048)[0] == wled.ddp_packet(1, 0, held, True)
        clock.now += wled.DDP_REFRESH_SECONDS - 0.1
        assert sender.refresh() == 0  # not due yet
        clock.now += 0.11  # a hair past due, so float rounding cannot leave it just short
        assert sender.refresh() == 1  # due, well inside WLED's 2.5 seconds
        assert receiver.recvfrom(2048)[0] == wled.ddp_packet(2, 0, held, True)
        clock.now += wled.DDP_REFRESH_SECONDS + 0.01
        assert sender.refresh() == 1
        assert receiver.recvfrom(2048)[0] == wled.ddp_packet(3, 0, held, True)
        cleared = wled.frame_for_note(60, 0, 4)
        sender.send_frame(cleared)
        assert receiver.recvfrom(2048)[0] == wled.ddp_packet(4, 0, cleared, True)
        clock.now += 10
        assert sender.refresh() == 0  # a cleared frame lets WLED go back to its own state
    finally:
        sender.close()
        receiver.close()


def test_the_keep_alive_thread_keeps_a_held_note_lit_until_it_is_cleared():
    receiver = udp_receiver(timeout=3.0)
    sender = wled.DdpSender("127.0.0.1", port=receiver.getsockname()[1])
    held = wled.frame_for_note(64, 90, 3)
    try:
        sender.keep_alive(every=0.05)
        sender.send_frame(held)
        start = time.monotonic()
        sequences = [receiver.recvfrom(2048)[0][1] for _ in range(3)]
        assert sequences == [1, 2, 3]
        # three sends of the held frame: the first and two refreshes, at least a second apart each
        assert time.monotonic() - start >= 2 * wled.DDP_REFRESH_SECONDS - 0.1
        sender.send_frame(wled.frame_for_note(64, 0, 3))
        assert not any(receiver.recvfrom(2048)[0][10:])
        receiver.settimeout(wled.DDP_REFRESH_SECONDS * 1.5)
        with pytest.raises(TimeoutError):
            receiver.recvfrom(2048)
    finally:
        sender.close()
        receiver.close()


def test_the_json_sender_posts_state_to_the_controller():
    receiver = Receiver()
    try:
        port = receiver.server.server_port
        result = wled.WledJson(f"127.0.0.1:{port}").send(wled.state_for_note(64, 64))
        assert result.ok, result.error
        (got,) = receiver.requests
        assert got["path"] == "/json/state"
        assert json.loads(got["body"]) == {"on": True, "bri": 128, "seg": [{"col": [[0, 255, 0]]}]}
    finally:
        receiver.close()


@pytest.mark.parametrize("host", ["192.168.1.50", "10.0.0.2:8080", "[fd00::1]:80", "172.20.1.1", "127.0.0.1"])
def test_local_network_addresses_are_accepted(host):
    wled.light_target(host)


@pytest.mark.parametrize(
    "host",
    [
        "169.254.169.254",  # cloud metadata
        "[fe80::1]",
        "8.8.8.8",
        "100.64.0.1",
        "224.0.0.1",
        "0.0.0.0",
        "192.168.1.5/json",
        "user@192.168.1.5",
        "192.168.1.5:99999",
        "[::ffff:169.254.169.254]",
        "[fd00::1]x",
        "[fd00::1]80",
        "192.168.1.5:\u00b2",
        "192.168.1.5:\u0668\u0660",
        "192.168.1.5:+80",
    ],
)
def test_anything_off_the_local_network_is_refused(host):
    with pytest.raises(wled.UnsafeLights):
        wled.light_target(host)


def test_a_name_is_resolved_once_and_must_be_local():
    assert wled.light_target("wled.lan", resolver=lambda h, p: ["192.168.1.9"]) == ("192.168.1.9", None)
    with pytest.raises(wled.UnsafeLights):
        wled.light_target("wled.lan", resolver=lambda h, p: ["192.168.1.9", "93.184.216.34"])


def test_the_server_refuses_to_start_with_wled_host_off_the_local_network(settings):
    bad = Settings(**{**settings.__dict__, "wled_host": "169.254.169.254"})
    with pytest.raises(RuntimeError, match="WLED_HOST"), TestClient(create_app(bad)):
        pass


def wait_for(check, seconds=5.0):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        if check():
            return True
        time.sleep(0.05)
    return False


def test_the_lights_follow_session_start_and_end(settings, database_url):
    receiver = Receiver()
    lights = Settings(**{**settings.__dict__, "wled_host": f"127.0.0.1:{receiver.server.server_port}"})
    try:
        with TestClient(create_app(lights)) as client:
            assert wait_for(client.app.state.events.listening.is_set)
            hub = pair(client, sign_up(client))
            with psycopg.connect(database_url, autocommit=True) as conn:
                row = conn.execute(
                    "INSERT INTO practice_sessions (device_id, profile_id, started_at) VALUES (%s, 'p', now())"
                    " RETURNING id",
                    (hub.device_id,),
                ).fetchone()
                assert wait_for(lambda: len(receiver.requests) == 1)
                conn.execute("UPDATE practice_sessions SET ended_at = now() WHERE id = %s", (row[0],))
            assert wait_for(lambda: len(receiver.requests) == 2)
            send_session(client, hub)  # uploaded whole, so it only finishes
            assert wait_for(lambda: len(receiver.requests) == 3)
        states = [json.loads(r["body"])["on"] for r in receiver.requests]
        assert states == [True, False, False]
    finally:
        receiver.close()


# ---- the second review round


def test_a_port_in_wled_host_is_for_http_never_for_ddp():
    assert wled.DdpSender("wled.lan:80", resolver=lambda h, p: ["192.168.1.9"]).port == wled.DDP_PORT
    assert wled.DdpSender("192.168.1.9:8080").port == wled.DDP_PORT
    assert wled.DdpSender("192.168.1.9:8080", port=5000).port == 5000


class FailingSocket:
    """Takes packets until the one it is told to fail on."""

    def __init__(self, fail_on: int) -> None:
        self.fail_on = fail_on
        self.sent: list[bytes] = []

    def sendto(self, packet: bytes, _where: object) -> int:
        if len(self.sent) + 1 == self.fail_on:
            self.fail_on = 0
            raise OSError("network down")
        self.sent.append(packet)
        return len(packet)

    def close(self) -> None:
        return None


def test_a_frame_cut_off_partway_gives_its_sequence_back():
    sender = wled.DdpSender("127.0.0.1")
    sender._sock.close()
    stub = FailingSocket(fail_on=9)
    sender._sock = stub  # type: ignore[assignment]
    full = bytes(3) * 4096  # 4096 pixels, nine packets
    with pytest.raises(OSError):
        sender.send_frame(full)
    assert [p[1] for p in stub.sent] == list(range(1, 9))
    # the next frame starts where the last complete frame left off, as the hub does
    stub.sent.clear()
    sender.send_frame(wled.frame_for_note(60, 100, 1))
    assert stub.sent[0][1] == 1


def test_an_offset_may_reach_two_to_the_32_but_not_pass_it():
    wled.ddp_packet(1, 2**32 - 3, bytes(3), True)
    with pytest.raises(ValueError):
        wled.ddp_packet(1, 2**32 - 2, bytes(3), True)


def test_the_keep_alive_survives_any_error_and_logs_it(caplog):
    sender = wled.DdpSender("127.0.0.1")
    calls = {"n": 0}

    def flaky() -> int:
        calls["n"] += 1
        if calls["n"] == 1:
            raise RuntimeError("something unexpected")
        return 0

    sender.refresh = flaky  # type: ignore[method-assign]
    with caplog.at_level(logging.WARNING, logger="melophos.lights"):
        sender.keep_alive(every=0.01)
        try:
            assert wait_for(lambda: calls["n"] >= 3)
            assert sender._thread is not None and sender._thread.is_alive()
        finally:
            sender.close()
    assert any("refreshing the lights failed" in r.getMessage() for r in caplog.records)


def test_a_lost_refresh_still_lands_inside_the_wled_timeout():
    # a refresh is due every DDP_REFRESH_SECONDS and the keep-alive looks every 0.25 s, so two refreshes are at most
    # that far apart. With one of them lost the gap is twice that, which must stay under WLED's 2.5 s
    assert 2 * (wled.DDP_REFRESH_SECONDS + 0.25) < 2.5


class SlowLights:
    def __init__(self, seconds: float, ok: bool = True) -> None:
        self.seconds, self.ok = seconds, ok
        self.sent: list[dict] = []

    def send(self, state):
        time.sleep(self.seconds)
        self.sent.append(state)
        return SendResult(self.ok, 200 if self.ok else None, None if self.ok else "refused")


def test_a_slow_controller_never_holds_up_the_relay():
    slow = SlowLights(3.0)
    lights = events.WledLights(slow)
    try:
        began = time.monotonic()
        for kind in ("session.started", "session.finished"):
            lights.handle({"event": kind, "session_id": "s", "device_id": "d"})
        assert time.monotonic() - began < 0.5
    finally:
        lights.close(wait=0.1)


def test_a_dead_controller_cannot_grow_the_queue_without_end():
    lights = events.WledLights(SlowLights(30.0))
    try:
        # nine starts first, so dropping the newest instead would leave a start last however fast the worker takes
        # the first one. Then starts and ends alternate
        for i in range(101):
            kind = "session.started" if i < 9 or i % 2 == 0 else "session.finished"
            lights.handle({"event": kind, "session_id": "s", "device_id": "d"})
        lights.handle({"event": "session.finished", "session_id": "s", "device_id": "d"})
        assert lights._queue.qsize() <= events.LIGHTS_QUEUE
        # the oldest states are the ones dropped, so a controller that comes back ends on the newest: off
        assert lights._queue.queue[-1] == {"on": False, "transition": 7}
    finally:
        lights.close(wait=0.1)


def test_a_warning_is_logged_only_when_the_lights_refuse(caplog):
    for ok, warned in ((True, False), (False, True)):
        caplog.clear()
        sender = SlowLights(0.0, ok=ok)
        lights = events.WledLights(sender)
        with caplog.at_level(logging.WARNING, logger="melophos.events"):
            lights.handle({"event": "session.started", "session_id": "s", "device_id": "d"})
            assert wait_for(lambda s=sender: s.sent)
            lights.close()
        assert any("WLED did not take the state" in r.getMessage() for r in caplog.records) is warned


def test_stop_waits_for_a_dispatch_in_progress_before_closing_the_sinks():
    order: list[str] = []
    entered = threading.Event()

    class Slow:
        def handle(self, event):
            entered.set()
            time.sleep(1.5)
            order.append("handled")

        def close(self):
            order.append("closed")

    relay = events.SessionEventRelay("postgresql://unused", [Slow()])
    relay._thread = threading.Thread(
        target=relay.dispatch, args=(json.dumps({"event": "session.started", "device_id": "d"}),), daemon=True
    )
    relay._thread.start()
    assert entered.wait(2)
    relay.stop()
    assert order == ["handled", "closed"]
    assert events.STOP_SECONDS > events.FIRST_EVENT_SECONDS


def test_a_name_that_does_not_resolve_runs_the_server_without_lights(settings, caplog):
    unresolved = Settings(**{**settings.__dict__, "wled_host": "wled.invalid"})

    def nowhere(host, port):
        raise wled.UnsafeLights("the host name does not resolve")

    app = create_app(unresolved)
    app.state.resolver = nowhere
    with caplog.at_level(logging.WARNING, logger="melophos.events"), TestClient(app) as client:
        assert getattr(client.app.state, "events", None) is None
    assert any("running without lights" in r.getMessage() for r in caplog.records)
    with pytest.raises(wled.LightsUnresolved):
        wled.light_target("wled.invalid", resolver=lambda h, p: [])


def test_a_failed_start_closes_the_lights_it_already_made(monkeypatch, settings):
    closed: list[bool] = []
    real_close = events.WledLights.close

    def close(self, wait=2.0):
        closed.append(True)
        real_close(self, wait)

    def broken(*_args):
        raise RuntimeError("the broker refused")

    monkeypatch.setattr(events.WledLights, "close", close)
    monkeypatch.setattr(events, "_home_assistant", broken)
    lights = Settings(**{**settings.__dict__, "wled_host": "127.0.0.1:9"})
    with pytest.raises(RuntimeError, match="the broker refused"), TestClient(create_app(lights)):
        pass
    assert closed == [True]


def test_a_dead_network_is_logged_once_and_retried_at_the_refresh_pace(caplog):
    clock = Clock()
    sender = wled.DdpSender("127.0.0.1", clock=clock)
    sender._sock.close()
    attempts: list[float] = []

    class Dead:
        def sendto(self, _packet, _where):
            attempts.append(clock.now)
            raise OSError("network down")

        def close(self):
            return None

    sender._held = wled.frame_for_note(60, 100, 1)
    sender._sock = Dead()  # type: ignore[assignment]
    with caplog.at_level(logging.WARNING, logger="melophos.lights"):
        sender.keep_alive(every=0.01)
        try:
            for _ in range(20):
                clock.now += 0.25  # one poll's worth each time
                time.sleep(0.03)
        finally:
            sender.close()
    warnings = [r for r in caplog.records if "refreshing the lights failed" in r.getMessage()]
    assert len(warnings) == 1
    # 5 s of polls at the refresh pace, not one try a poll
    assert 3 <= len(attempts) <= 8
