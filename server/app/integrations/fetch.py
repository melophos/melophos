"""Outbound requests that need the reply body, built on the same checks as app/outbound.py.

The Spotify client calls fixed hosts, but it still goes through `check_url`, so every resolved address must be public
and the connection goes to an address that was checked. Each checked address is tried in turn, IPv4 first, until one
connects: a container with no IPv6 route must still reach a host that has both. Redirects are never followed, the
whole call has one deadline enforced by a timer and the body is read only up to a cap.
"""

import re
import socket
import ssl
import threading
import time
from collections.abc import Callable
from contextlib import suppress
from dataclasses import dataclass, field

from ..outbound import (
    CONNECT_TIMEOUT,
    DEADLINE_SECONDS,
    Connector,
    Resolver,
    TlsWrapper,
    UnsafeDestination,
    _connect,
    _wrap_tls,
    check_url,
    system_resolver,
)

MAX_BODY_BYTES = 2 * 1024 * 1024
MAX_HEADER_BYTES = 32 * 1024
_DIGITS = re.compile(rb"[0-9]{1,15}")
_HEX = re.compile(rb"[0-9A-Fa-f]{1,15}")


class FetchError(RuntimeError):
    """The request did not get a usable answer. The message is safe to log and never holds a token."""


@dataclass(frozen=True)
class Reply:
    status: int
    body: bytes
    headers: dict[str, str] = field(default_factory=dict)


def request(
    method: str,
    url: str,
    *,
    body: bytes = b"",
    headers: dict[str, str] | None = None,
    allow_private: bool = False,
    resolver: Resolver = system_resolver,
    connector: Connector = _connect,
    tls_wrapper: TlsWrapper = _wrap_tls,
    max_bytes: int = MAX_BODY_BYTES,
) -> Reply:
    try:
        dest = check_url(url, allow_private=allow_private, resolver=resolver)
    except UnsafeDestination as error:
        raise FetchError(f"blocked: {error}") from error
    deadline = time.monotonic() + DEADLINE_SECONDS
    host_header = dest.host if dest.port in (80, 443) else f"{dest.host}:{dest.port}"
    lines = [f"{method} {dest.path} HTTP/1.1", f"Host: {host_header}", "Connection: close"]
    lines.append("Accept-Encoding: identity")
    if body or method in ("POST", "PUT"):
        lines.append(f"Content-Length: {len(body)}")
    for name, value in (headers or {}).items():
        # a header that is quietly dropped can be the Authorization one, so a line break refuses the whole call
        if any(c in name + value for c in "\r\n\0"):
            raise FetchError("a header holds a line break")
        lines.append(f"{name}: {value}")
    raw_request = ("\r\n".join(lines) + "\r\n\r\n").encode() + body

    def left() -> float:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError("deadline")
        return remaining

    sock: socket.socket | None = None
    timer: threading.Timer | None = None
    data = bytearray()
    try:
        sock = _first_to_connect(connector, dest.addresses, dest.port, left)
        plain = sock

        def kill() -> None:
            with suppress(OSError):
                plain.shutdown(socket.SHUT_RDWR)
            with suppress(OSError):
                plain.close()

        timer = threading.Timer(left(), kill)
        timer.daemon = True
        timer.start()
        if dest.scheme == "https":
            sock = tls_wrapper(sock, dest.host, left())
        view = memoryview(raw_request)
        while view:
            sock.settimeout(left())
            sent = sock.send(view)
            view = view[sent:]
        limit = max_bytes + MAX_HEADER_BYTES
        while len(data) <= limit:
            sock.settimeout(left())
            chunk = sock.recv(65536)
            if not chunk:
                break
            data.extend(chunk)
    except TimeoutError as error:
        raise FetchError("timed out") from error
    except (OSError, ssl.SSLError) as error:
        if time.monotonic() >= deadline:
            raise FetchError("timed out") from error
        raise FetchError(f"connection failed: {type(error).__name__}") from error
    finally:
        if timer is not None:
            timer.cancel()
        if sock is not None:
            with suppress(OSError):
                sock.close()
    if time.monotonic() >= deadline:
        raise FetchError("timed out")
    return parse_reply(bytes(data), max_bytes)


def _first_to_connect(
    connector: Connector, addresses: list[str], port: int, left: Callable[[], float]
) -> socket.socket:
    """The first checked address that answers, IPv4 before IPv6. Every try shares the call's one deadline."""
    ordered = sorted(addresses, key=lambda a: ":" in a)
    last: OSError | None = None
    for address in ordered:
        # outside the try, so a spent deadline ends the call instead of moving on to the next address
        wait = min(CONNECT_TIMEOUT, left())
        try:
            return connector(address, port, wait)
        except OSError as error:
            last = error
    raise last if last is not None else OSError("no address to connect to")


def parse_reply(data: bytes, max_bytes: int = MAX_BODY_BYTES) -> Reply:
    head, sep, rest = data.partition(b"\r\n\r\n")
    if not sep or len(head) > MAX_HEADER_BYTES:
        raise FetchError("the reply had no complete header")
    status_line, *header_lines = head.split(b"\r\n")
    match = re.match(rb"HTTP/1\.[01] (\d{3})", status_line)
    if match is None:
        raise FetchError("the reply was not HTTP")
    headers: dict[str, str] = {}
    for line in header_lines:
        name, _, value = line.decode("latin-1").partition(":")
        headers[name.strip().lower()] = value.strip()
    if "chunked" in headers.get("transfer-encoding", "").lower():
        body = _dechunk(rest, max_bytes)
    elif "content-length" in headers:
        raw_length = headers["content-length"].encode("latin-1")
        # int() takes signs, spaces and underscores, none of which HTTP allows
        if _DIGITS.fullmatch(raw_length) is None:
            raise FetchError("the reply length is not a number")
        length = int(raw_length)
        if length > max_bytes:
            raise FetchError("the reply is larger than the server reads")
        if len(rest) < length:
            raise FetchError("the reply ended early")
        body = rest[:length]
    else:
        body = rest
    if len(body) > max_bytes:
        raise FetchError("the reply is larger than the server reads")
    return Reply(int(match.group(1)), body, headers)


def _dechunk(data: bytes, max_bytes: int) -> bytes:
    # read by offset into one buffer: slicing the rest off after every chunk copies the reply once per chunk
    out = bytearray()
    at = 0
    while True:
        end = data.find(b"\r\n", at)
        if end < 0:
            raise FetchError("the reply ended inside a chunk")
        size_text = data[at:end].split(b";", 1)[0].strip(b" \t")
        if _HEX.fullmatch(size_text) is None:
            raise FetchError("a chunk size is not a number")
        size = int(size_text, 16)
        at = end + 2
        if size == 0:
            return bytes(out)
        if len(out) + size > max_bytes:
            raise FetchError("the reply is larger than the server reads")
        if len(data) - at < size + 2:
            raise FetchError("the reply ended inside a chunk")
        out += data[at : at + size]
        at += size + 2
