"""WLED room lights through the JSON API, so any stock WLED controller works. A DDP encoder for the realtime stream.

Each note asks for a colour by pitch class, so the same note always asks for the same colour, with a brightness from
velocity. A stock WLED scales DDP data by its own brightness and gamma corrects only JSON colours, so what the lights
show depends on its settings: docs/integrations.md names the ones that make the two paths match.

Where the server may send: WLED sits on the local network, which app/outbound.py refuses on purpose. The choice
here is deliberate and narrow. The address comes only from WLED_HOST, which only the operator sets, never from an
account. It must resolve to a private network (10/8, 172.16/12, 192.168/16, fc00::/7) or loopback. Link-local
(which holds cloud metadata at 169.254.169.254), carrier-grade NAT, multicast, reserved and public addresses are
refused, so the setting cannot turn the server into a way to reach the internet or the metadata service. The
connection goes to the checked address, so the name cannot change between the check and the send.

DDP follows http://www.3waylabs.com/ddp/: a 10-byte header, then pixel data.

    byte 0   flags     0x40 (version 1), plus 0x01 (push) on the last packet of a frame
    byte 1   sequence  1 to 15 in the low four bits, one more for every packet, 0 means not used
    byte 2   data type 0x0B: type RGB (001) with 8 bits per element (011)
    byte 3   id        1, the default output device
    4 to 7   offset    in bytes into the frame, big-endian
    8 and 9  length    of the data in this packet, big-endian

A frame longer than 1440 bytes (480 RGB pixels) is split across packets of whole pixels. The hub's encoder
(firmware/lib/ddp) makes the same bytes from the same input: both are checked against
firmware/test/data/wled_vectors.txt, with the colour scaled as (c * b + 127) / 255 and a release clearing the frame.
"""

import argparse
import ipaddress
import json
import logging
import socket
import struct
import sys
import threading
import time
from collections.abc import Callable, Iterable

from ..outbound import Resolver, SendResult, post_json, system_resolver

log = logging.getLogger("melophos.lights")

DDP_PORT = 4048
DDP_HEADER = 10
DDP_MAX_DATA = 1440
DDP_VERSION_1 = 0x40
DDP_PUSH = 0x01
DDP_TYPE_RGB8 = 0x0B
DDP_ID_DEFAULT = 1
# the longest frame the hub splits, 4 096 lights, so both sides refuse the same frames
DDP_MAX_FRAME = 4096 * 3
# how often a held frame is sent again: well inside WLED's 2.5 second realtime timeout, even with a packet lost
# with the keep-alive's 0.25 s poll a refresh goes out at most about 1.05 s apart, so even with one refresh lost
# the gap stays under WLED's 2.5 s realtime timeout
DDP_REFRESH_SECONDS = 0.8

_ALLOWED_NETS = [
    ipaddress.ip_network(n)
    for n in ("10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16", "fc00::/7", "127.0.0.0/8", "::1/128")
]


class UnsafeLights(ValueError):
    """WLED_HOST is not an address the server will send to. The server refuses to start."""


class LightsUnresolved(UnsafeLights):
    """WLED_HOST is a name that did not resolve when the server started. The server runs without lights."""


def note_to_hue(note: int) -> int:
    return round((note % 12) / 12 * 65535)


def state_for_note(note: int, velocity: int) -> dict[str, object]:
    # the brightness is written out here and not taken from velocity_brightness, because the hub's contract check
    # runs this function on its own (firmware/test/contract_check.py)
    brightness = max(8, min(255, velocity * 2))
    hue = note_to_hue(note)
    return {"on": True, "bri": brightness, "seg": [{"col": [list(_hue_to_rgb(hue))]}]}


def velocity_brightness(velocity: int) -> int:
    """Twice the velocity with a floor of 8, so the softest press still shows. The JSON path's `bri`."""
    return max(8, min(255, velocity * 2))


def scale_colour(colour: tuple[int, int, int], level: int) -> tuple[int, int, int]:
    """A colour at a brightness, rounded half up in integers as the hub does: (c * b + 127) // 255."""
    r, g, b = colour
    return (r * level + 127) // 255, (g * level + 127) // 255, (b * level + 127) // 255


def colour_for_note(note: int, velocity: int) -> tuple[int, int, int]:
    """The colour with brightness folded in, for DDP, which has no separate brightness. A release is black."""
    if velocity <= 0:
        return 0, 0, 0
    return scale_colour(_hue_to_rgb(note_to_hue(note)), velocity_brightness(velocity))


def _hue_to_rgb(hue16: int) -> tuple[int, int, int]:
    h = hue16 / 65535 * 6
    sector = int(h) % 6
    frac = h - int(h)
    rising, falling = round(255 * frac), round(255 * (1 - frac))
    return [
        (255, rising, 0),
        (falling, 255, 0),
        (0, 255, rising),
        (0, falling, 255),
        (rising, 0, 255),
        (255, 0, falling),
    ][sector]


def frame_for_note(note: int, velocity: int, pixels: int) -> bytes:
    return bytes(colour_for_note(note, velocity)) * pixels


def ddp_packet(sequence: int, offset: int, data: bytes, push: bool) -> bytes:
    """One packet, as the hub's ddpEncode writes it. Refuses what it refuses: a sequence above 15, more than 1440
    bytes or an offset that would pass 2^32."""
    if not 0 <= sequence <= 15:
        raise ValueError("the DDP sequence number is 0 to 15")
    if len(data) > DDP_MAX_DATA:
        raise ValueError("a DDP packet carries at most 1440 bytes")
    if offset < 0 or offset + len(data) > 0x100000000:
        raise ValueError("the DDP offset is a 32-bit number")
    flags = DDP_VERSION_1 | (DDP_PUSH if push else 0)
    return struct.pack(">BBBBIH", flags, sequence, DDP_TYPE_RGB8, DDP_ID_DEFAULT, offset, len(data)) + data


def next_sequence(sequence: int) -> int:
    """1 to 15 and round again, never 0."""
    return sequence % 15 + 1


def ddp_packets(data: bytes, last_sequence: int = 0) -> list[bytes]:
    """One frame of 8-bit RGB as DDP packets, the way the hub's DdpSender sends it. Each packet takes the next
    sequence after `last_sequence`. Only the last packet carries push, so the frame shows at once. An empty frame
    is one push with no data."""
    if not 0 <= last_sequence <= 15:
        raise ValueError("the DDP sequence number is 0 to 15")
    if len(data) % 3:
        raise ValueError("RGB data is three bytes a pixel")
    if len(data) > DDP_MAX_FRAME:
        raise ValueError("a frame holds at most 4096 lights")
    packets = []
    sequence = last_sequence
    offset = 0
    while True:
        chunk = data[offset : offset + DDP_MAX_DATA]
        sequence = next_sequence(sequence)
        last = offset + len(chunk) == len(data)
        packets.append(ddp_packet(sequence, offset, chunk, last))
        offset += len(chunk)
        if last:
            return packets


def light_target(host: str, resolver: Resolver = system_resolver) -> tuple[str, int | None]:
    """The checked address and the port from WLED_HOST (`name`, `name:port`, `[v6]:port` or a literal address)."""
    text = host.strip()
    port: int | None = None
    if text.startswith("["):
        inner, _, rest = text[1:].partition("]")
        text = inner
        if rest.startswith(":"):
            port = _port(rest[1:])
        elif rest:
            raise UnsafeLights("WLED_HOST has something after the address that is not a port")
    elif text.count(":") == 1:
        text, _, raw = text.partition(":")
        port = _port(raw)
    if not text or any(ord(c) < 33 or c in "/?#@" for c in text):
        raise UnsafeLights("WLED_HOST must be a host name or an address, without a path")
    try:
        addresses = [str(ipaddress.ip_address(text))]
    except ValueError:
        try:
            addresses = resolver(text, port or 80)
        except ValueError as error:
            raise LightsUnresolved(f"WLED_HOST: {error}") from error
    if not addresses:
        raise LightsUnresolved("WLED_HOST does not resolve")
    for address in addresses:
        ip = ipaddress.ip_address(address.split("%", 1)[0])
        if isinstance(ip, ipaddress.IPv6Address) and ip.ipv4_mapped is not None:
            ip = ip.ipv4_mapped
        if not any(ip in net for net in _ALLOWED_NETS if net.version == ip.version):
            raise UnsafeLights(
                "WLED_HOST must be on the local network (a private or loopback address), it resolved to "
                + str(ip)
            )
    return addresses[0], port


def _port(text: str) -> int:
    # isdigit alone takes superscripts and other scripts' digits, which int() then refuses or reads
    if not (text.isascii() and text.isdigit()) or not 0 < int(text) < 65536:
        raise UnsafeLights("WLED_HOST has a port that is not valid")
    return int(text)


def _http_host(address: str, port: int | None) -> str:
    shown = f"[{address}]" if ":" in address else address
    return f"{shown}:{port}" if port else shown


class WledJson:
    """POSTs state to `/json/state` on the checked address."""

    def __init__(self, host: str, resolver: Resolver = system_resolver) -> None:
        self.address, self.port = light_target(host, resolver)

    def send(self, state: dict[str, object]) -> SendResult:
        url = f"http://{_http_host(self.address, self.port)}/json/state"
        body = json.dumps(state, separators=(",", ":")).encode()
        # allow_private is safe here only because light_target has already limited the address to the local network
        # and the URL holds the literal address, so nothing is resolved again
        return post_json(url, body, {"User-Agent": "melophos-lights/1"}, allow_private=True)


class DdpSender:
    """Sends frames over UDP to port 4048 of the checked address. The sequence goes up by one a packet, 1 to 15.

    WLED leaves realtime mode 2.5 seconds after the last packet (its default timeout) and goes back to its own
    effect. So a frame with any light lit is sent again every DDP_REFRESH_SECONDS while it is held, which keeps a
    held note lit. A cleared frame is sent once and not repeated, so the lights go back to WLED's own state about
    2.5 seconds after the last note ends. `refresh` does one check and `keep_alive` runs it on a thread."""

    def __init__(
        self,
        host: str,
        resolver: Resolver = system_resolver,
        port: int | None = None,
        clock: Callable[[], float] = time.monotonic,
    ) -> None:
        # a port in WLED_HOST is the controller's HTTP port, never its DDP port
        self.address, _http_port = light_target(host, resolver)
        self.port = port or DDP_PORT
        family = socket.AF_INET6 if ":" in self.address else socket.AF_INET
        self._sock = socket.socket(family, socket.SOCK_DGRAM)
        self._sequence = 0
        self._clock = clock
        self._held = b""
        self._sent_at = 0.0
        self._lock = threading.Lock()
        self._stop = threading.Event()
        self._thread: threading.Thread | None = None

    def send_frame(self, data: bytes) -> int:
        with self._lock:
            return self._send(data)

    def _send(self, data: bytes) -> int:
        packets = ddp_packets(data, self._sequence)
        before = self._sequence
        try:
            for packet in packets:
                self._sock.sendto(packet, (self.address, self.port))
                self._sequence = packet[1]
        except OSError:
            # the hub gives the sequence back too: WLED drops a packet whose sequence is behind the last it saw, so
            # a frame cut off partway would otherwise lose the start of the next one
            self._sequence = before
            raise
        self._held = data if any(data) else b""
        self._sent_at = self._clock()
        return len(packets)

    def refresh(self) -> int:
        """Send the held frame again if it is due. Returns the packets sent, 0 when nothing is held or due."""
        with self._lock:
            if not self._held or self._clock() - self._sent_at < DDP_REFRESH_SECONDS:
                return 0
            try:
                return self._send(self._held)
            finally:
                # a failed try counts as a try, so a dead network is retried at the refresh pace, not every poll
                self._sent_at = self._clock()

    def keep_alive(self, every: float = 0.25) -> None:
        def run() -> None:
            failing = False
            while not self._stop.wait(every):
                try:
                    sent = self.refresh()
                except Exception:
                    # an unplugged controller, a network change or anything else must not end the thread, the next
                    # try may work. Only the first failure of a run is logged, so a dead network does not fill the log
                    if not failing:
                        log.warning("refreshing the lights failed", exc_info=True)
                    failing = True
                else:
                    # a poll with nothing due proves nothing, only a frame that went out ends a run of failures
                    if sent and failing:
                        log.warning("refreshing the lights works again")
                        failing = False

        self._thread = threading.Thread(target=run, name="ddp-keep-alive", daemon=True)
        self._thread.start()

    def close(self) -> None:
        self._stop.set()
        if self._thread is not None:
            self._thread.join(timeout=2)
        self._sock.close()


def _scale() -> Iterable[int]:
    return (60, 62, 64, 65, 67, 69, 71, 72)


def main(argv: list[str] | None = None) -> int:
    """`python -m app.integrations.wled --host 192.168.1.50` plays a C major scale on real lights, once over the
    JSON API and once over DDP, so the owner can see both work. The last DDP note stays lit for 5 seconds. If it
    goes out after about 2.5 seconds the refresh is not reaching the controller."""
    parser = argparse.ArgumentParser(description="Play a scale on a WLED controller")
    parser.add_argument("--host", required=True)
    parser.add_argument("--pixels", type=int, default=30)
    args = parser.parse_args(argv)
    try:
        json_api, ddp = WledJson(args.host), DdpSender(args.host)
    except UnsafeLights as error:
        print(error, file=sys.stderr)
        return 2
    for note in _scale():
        result = json_api.send(state_for_note(note, 100))
        print(f"json {note}: {'ok' if result.ok else result.error}")
        time.sleep(0.3)
    for note in _scale():
        ddp.send_frame(frame_for_note(note, 100, args.pixels))
        print(f"ddp {note}: sent")
        time.sleep(0.3)
    # the last note is held for 5 seconds, twice WLED's realtime timeout, so the refresh can be seen working
    ddp.keep_alive()
    time.sleep(5)
    ddp.send_frame(frame_for_note(72, 0, args.pixels))
    print("ddp: held the last note for 5 seconds, then cleared it")
    ddp.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
