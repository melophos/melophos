"""Plays a practice session as if a hub were connected.

Pair once, then play over HTTP or MQTT:

    melophos-sim --pair --server http://localhost:8000
    melophos-sim --profile profiles/piano-88.json
    melophos-sim --profile profiles/piano-88.json --mqtt localhost:1883

Pairing prints a code. Type it into the Studio signed in to your account and the simulator is your hub.
The credential is saved to --credentials (owner-only) and reused, with the server it was paired with.
"""

import argparse
import ipaddress
import json
import os
import random
import sys
import time
import urllib.request
from collections.abc import Callable
from datetime import UTC, datetime
from pathlib import Path
from typing import Any, NoReturn
from urllib.parse import urlsplit

import httpx

from .api import Client
from .credentials import Credentials
from .mqtt import BrokerRefused, BrokerUnreachable, run_session

MAJOR_SCALE = (0, 2, 4, 5, 7, 9, 11, 12)
DEFAULT_SERVER = "http://localhost:8000"
# the instrument profile schema's limit for an id (profiles/schema.json), which the hub and the server
# keep too
MAX_PROFILE_ID = 32


def playable_notes(profile: dict[str, Any]) -> tuple[int, int]:
    if profile["type"] == "keyboard":
        return profile["notes"]["lowest"], profile["notes"]["highest"]
    strings: list[int] = profile["strings"]
    return min(strings), max(strings) + int(profile["frets"])


def _whole(value: object, low: int, high: int) -> bool:
    return isinstance(value, int) and not isinstance(value, bool) and low <= value <= high


def check_profile(profile: object) -> dict[str, Any]:
    """The parts of an instrument profile the simulator reads, checked so a bad file is a message and not a
    traceback. The full rules are in profiles/schema.json."""
    if not isinstance(profile, dict):
        raise ValueError("the profile must be a JSON object")
    pid = profile.get("id")
    if not isinstance(pid, str) or not 1 <= len(pid) <= MAX_PROFILE_ID:
        raise ValueError(f"the profile needs an id of 1 to {MAX_PROFILE_ID} characters")
    kind = profile.get("type")
    if kind == "keyboard":
        notes = profile.get("notes")
        if not isinstance(notes, dict) or not all(
            _whole(notes.get(k), 0, 127) for k in ("lowest", "highest")
        ):
            raise ValueError("a keyboard profile needs notes.lowest and notes.highest from 0 to 127")
        if notes["lowest"] > notes["highest"]:
            raise ValueError("notes.lowest is above notes.highest")
    elif kind == "fretboard":
        strings = profile.get("strings")
        if not isinstance(strings, list) or not strings or not all(_whole(s, 0, 127) for s in strings):
            raise ValueError("a fretboard profile needs strings: a list of notes from 0 to 127")
        if not _whole(profile.get("frets"), 0, 127 - max(strings)):
            raise ValueError(
                "a fretboard profile needs frets: a whole number that keeps every note within 127"
            )
    else:
        raise ValueError(f"the profile type must be keyboard or fretboard, not {kind!r}")
    return profile


def load_profile(path: Path) -> dict[str, Any]:
    try:
        return check_profile(json.loads(path.read_text()))
    except OSError as error:
        raise SystemExit(f"cannot read the profile {path}: {error.strerror}") from None
    except (json.JSONDecodeError, UnicodeDecodeError) as error:
        raise SystemExit(f"the profile {path} is not JSON: {error}") from None
    except ValueError as error:
        raise SystemExit(f"the profile {path} is not usable: {error}") from None


def scale_session(
    profile: dict[str, Any],
    tonic: int = 60,
    tempo_bpm: int = 90,
    repeats: int = 2,
    seed: int | None = None,
) -> list[dict[str, Any]]:
    """A C major scale up and down, with human timing and velocity wobble. The notes come from the network, as
    the status message says, so each event names that source."""
    rng = random.Random(seed)
    lowest, highest = playable_notes(profile)
    beat_ms = 60_000 // tempo_bpm
    run = [tonic + step for step in MAJOR_SCALE]
    run += run[-2::-1]
    events: list[dict[str, Any]] = []
    t = 0
    for _ in range(repeats):
        for note in run:
            if not lowest <= note <= highest:
                continue
            on = max(0, t + rng.randint(-25, 25))
            events.append({"t_ms": on, "note": note, "velocity": rng.randint(55, 100), "source": "network"})
            events.append({"t_ms": on + int(beat_ms * 0.8), "note": note, "velocity": 0, "source": "network"})
            t += beat_ms
    return sorted(events, key=lambda e: e["t_ms"])


def build_session(profile: dict[str, Any], seed: int | None = None) -> dict[str, Any]:
    return {
        "profile_id": profile["id"],
        "started_at": datetime.now(UTC).isoformat(),
        "mode": "free",
        "events": scale_session(profile, seed=seed),
    }


DEFAULT_CREDENTIALS = Path.home() / ".melophos-sim.json"
POLL_S = 3.0  # docs/protocol.md, pairing step 3


def is_loopback(host: str) -> bool:
    if host.lower() in ("localhost", "localhost."):
        return True
    try:
        return ipaddress.ip_address(host).is_loopback
    except ValueError:
        return False


def warn_if_plain(server: str) -> None:
    """The device secret is in every HTTP call, so plain http is only for this machine."""
    try:
        parts = urlsplit(server)
    except ValueError:
        return  # server_url refuses it with a message first
    if parts.scheme == "http" and not is_loopback(parts.hostname or ""):
        print(
            f"warning: {server} is plain http, so the device secret crosses the network unencrypted. "
            "Use https outside development",
            file=sys.stderr,
        )


def split_host_port(value: str, default_port: int) -> tuple[str, int]:
    """HOST, HOST:PORT, [IPv6] or [IPv6]:PORT. A bad value is a ValueError that says what is wrong."""
    try:
        parts = urlsplit(f"//{value}")
        port = parts.port
    except ValueError as error:
        raise ValueError(f"{value!r} is not HOST:PORT ({error})") from None
    host = parts.hostname
    if port == 0:
        raise ValueError(f"{value!r} is not HOST:PORT (the port must be from 1 to 65535)")
    if not host or parts.username is not None or parts.path or parts.query or parts.fragment:
        raise ValueError(f"{value!r} is not HOST:PORT (an IPv6 address goes in brackets, as [::1]:1883)")
    return host, default_port if port is None else port


def bypassed(host: str, no_proxy: str) -> bool:
    """Whether NO_PROXY names the host: "*", the host itself or a domain it is under."""
    host = host.lower().strip("[]")
    for entry in (e.strip().lower() for e in no_proxy.split(",")):
        name = entry.lstrip(".").rsplit(":", 1)[0] if entry.count(":") == 1 else entry.lstrip(".").strip("[]")
        if entry == "*" or (name and (host == name or host.endswith("." + name))):
            return True
    return False


def device_client(server: str, device_id: str | None = None, device_secret: str | None = None) -> Client:
    """A client for the hub's own calls, which carry the device secret. A proxy from the environment is used
    only over https to another machine: over plain http it would receive the secret in clear and for this
    machine it is only a detour."""
    parts = urlsplit(server)
    host = parts.hostname or ""
    plain = parts.scheme == "http"
    proxies = urllib.request.getproxies_environment()
    proxied = bool(proxies.get("http") or proxies.get("all")) and not bypassed(host, proxies.get("no", ""))
    if plain and not is_loopback(host) and proxied:
        print(
            f"warning: the proxy set in the environment is not used for {server}, since over plain http "
            "it would receive the device secret in clear. Use https to go through it",
            file=sys.stderr,
        )
    return Client(
        server,
        device_id=device_id,
        device_secret=device_secret,
        trust_env=not (plain or is_loopback(host)),
    )


def http_failure(error: httpx.HTTPError) -> str:
    """docs/protocol.md: a 401 means the secret was changed or the hub removed. A 429 carries Retry-After."""
    if isinstance(error, httpx.HTTPStatusError):
        status = error.response.status_code
        if status == 401:
            return (
                "the server no longer accepts this hub's credential (401): pair again with "
                "melophos-sim --pair --force or give another --credentials file"
            )
        if status in (429, 503):
            wait = error.response.headers.get("Retry-After")
            after = f" after {wait} seconds" if wait else " later"
            return f"the server is busy or limiting this hub ({status}): try again{after}"
        return f"the server answered {status} to {error.request.url.path}"
    return f"cannot reach the server: {error}"


def retry_after(response: httpx.Response, floor: float) -> float:
    try:
        return max(floor, float(response.headers.get("Retry-After", "")))
    except ValueError:
        return floor


class _NoAnswer(Exception):
    """A status poll that did not get an answer: the server was busy or out of reach."""


def _status(client: Client) -> dict[str, Any]:
    """One status poll. A busy or unreachable server is not an answer, so the caller keeps waiting."""
    try:
        answer = client.device_status()
    except httpx.TransportError as error:
        raise _NoAnswer(str(error), 0.0) from None
    except httpx.HTTPStatusError as error:
        if error.response.status_code in (429, 503):
            raise _NoAnswer(str(error), retry_after(error.response, 0.0)) from None
        raise
    except ValueError:
        raise SystemExit(
            "the server's answer to the status poll is not JSON: check --server points at a MELOPHOS server. "
            "The identity is kept, so pair again with --force once it does"
        ) from None
    if not isinstance(answer, dict):
        raise SystemExit(
            "the server's answer to the status poll is not one this simulator knows: check --server points "
            "at a MELOPHOS server. The identity is kept, so pair again with --force once it does"
        )
    return answer


def pair(
    server: str,
    path: Path,
    wait_s: float | None = None,
    poll_s: float = POLL_S,
    sleep: Callable[[float], None] = time.sleep,
) -> Credentials:
    """Gets an identity and waits for the owner to type its code. The wait lasts the code's own `expires_in`
    unless `wait_s` is given."""
    client = device_client(server)
    try:
        try:
            started = client.start_pairing()
            creds = Credentials(server, str(started["device_id"]), str(started["device_secret"]))
            expires_in = int(started["expires_in"])
            code = started["code"]
        except (ValueError, KeyError, TypeError):
            raise SystemExit("the server's pairing answer is not one this simulator knows") from None
        # written at once, as firmware writes it to flash: the secret is shown only in this answer
        try:
            creds.save(path)
        except OSError as error:
            raise SystemExit(
                f"cannot save the credential to {path}: {error.strerror or error}. The code was not shown, "
                "so this identity is dropped: fix the path and pair again"
            ) from None
        print(f"pairing code {code} (valid {expires_in // 60} minutes)")
        print("type it into the Studio, signed in to your account")
        deadline = time.monotonic() + (expires_in if wait_s is None else wait_s)
        answered: dict[str, Any] | None = None
        while True:
            last = time.monotonic() >= deadline
            try:
                answered = _status(client)
                wait = poll_s
            except _NoAnswer as busy:
                # docs/protocol.md: a busy or unreachable server is waited out, never taken as an expired code
                answered = None
                wait = max(poll_s, float(busy.args[1]))
            if answered is not None and answered.get("paired"):
                print(f"paired as {creds.device_id}")
                if answered.get("claimed_by"):
                    # docs/protocol.md: the hub shows who claimed it, so a stranger's claim is noticed
                    print(f"claimed by {answered['claimed_by']}")
                return creds
            # the last poll is made after the deadline, so a code typed in the final seconds still counts
            if last:
                break
            sleep(min(wait, max(0.0, deadline - time.monotonic())))
    finally:
        client.close()
    if answered is None:
        raise SystemExit(
            f"the server could not be reached when the code expired, so the identity in {path} is kept. "
            "If the code was typed in, the hub is paired: otherwise pair again with --force"
        )
    # the server said the identity was never claimed, so it is discarded and the next pairing starts again
    try:
        path.unlink(missing_ok=True)
    except OSError as error:
        raise SystemExit(
            f"the code expired before it was typed in and the unused identity in {path} could not be removed "
            f"({error.strerror or error}): pair again with --pair --force"
        ) from None
    raise SystemExit("the code expired before it was typed in: run --pair again")


def server_url(value: str) -> str:
    """An http or https address with a host. A bad one is a ValueError that says what is wrong."""
    try:
        parts = urlsplit(value)
        # urlsplit leaves the port unread and reading it is what checks it
        _ = parts.port
    except ValueError as error:
        raise ValueError(f"{value!r} is not a server address ({error})") from None
    if parts.scheme not in ("http", "https") or not parts.hostname:
        raise ValueError(f"{value!r} is not a server address: give one such as https://melophos.example")
    return value


def load_credentials(path: Path) -> Credentials:
    # the folder comes first, as when pairing: in a folder that cannot be searched Python 3.12 and 3.13 raise
    # from every look at the file itself
    if path.parent.is_dir() and not os.access(path.parent, os.X_OK):
        raise SystemExit(
            f"the folder {path.parent} cannot be searched, so the credentials in it cannot be read"
        )
    if not path.exists() and not path.is_symlink():
        raise SystemExit(f"no credentials at {path}: run melophos-sim --pair first")
    if path.is_dir():
        raise SystemExit(f"{path} is a folder: give the credentials file with --credentials")
    if path.exists() and not path.is_file():
        # a pipe would hold the read for ever
        raise SystemExit(f"{path} is not a regular file: give the credentials file with --credentials")
    try:
        creds = Credentials.load(path)
        # the server field may have been edited by hand. httpx would end a bad one in a traceback
        server_url(creds.server)
    except OSError as error:
        raise SystemExit(f"cannot read the credentials at {path}: {error.strerror or error}") from None
    except (ValueError, KeyError, TypeError, AttributeError, OverflowError):
        raise SystemExit(
            f"the credentials at {path} are damaged: pair again with --pair --force or give another file"
        ) from None
    return creds


def stopped() -> NoReturn:
    """Ctrl-C while a session is on its way: what was sent cannot be known, so the run says so and ends."""
    print("stopped: the session may not have reached the server", file=sys.stderr)
    raise SystemExit(130) from None


def main(argv: list[str] | None = None) -> None:
    parser = argparse.ArgumentParser(
        prog="melophos-sim", description=__doc__, formatter_class=argparse.RawTextHelpFormatter
    )
    parser.add_argument("--profile", type=Path)
    parser.add_argument(
        "--server",
        help=f"the server to pair with ({DEFAULT_SERVER} if left out). When playing over HTTP the paired "
        "server is used: another one is refused unless --force is given, since it would receive the secret",
    )
    parser.add_argument("--credentials", type=Path, default=DEFAULT_CREDENTIALS)
    parser.add_argument(
        "--pair", action="store_true", help="get a pairing code and wait for the owner to type it"
    )
    parser.add_argument(
        "--force",
        action="store_true",
        help="with --pair, replace a credential that is already saved. When playing, send the credential to "
        "a --server it was not paired with",
    )
    parser.add_argument("--mqtt", metavar="HOST:PORT", help="publish over MQTT instead of HTTP")
    parser.add_argument(
        "--mqtt-tls",
        action="store_true",
        help="use TLS to the broker (port 8883). Plain 1883 is for development only",
    )
    parser.add_argument(
        "--mqtt-ca",
        metavar="FILE",
        help="the certificate authority to trust for the broker, if the system does not know it",
    )
    parser.add_argument("--seed", type=int)
    parser.add_argument("--dry-run", action="store_true", help="print the session instead of sending it")
    args = parser.parse_args(argv)

    if args.server is not None:
        try:
            server_url(args.server)
        except ValueError as error:
            parser.error(f"--server: {error}")
    mqtt_at: tuple[str, int] | None = None
    if args.mqtt is not None:
        if args.pair:
            parser.error("--mqtt is for playing: pairing is always over HTTP")
        if args.server is not None:
            parser.error("--server is for HTTP: with --mqtt the session goes to the broker given there")
        try:
            mqtt_at = split_host_port(args.mqtt, 8883 if args.mqtt_tls else 1883)
        except ValueError as error:
            parser.error(f"--mqtt: {error}")

    if args.pair:
        path = args.credentials
        # checked before the server is asked, since each request uses one of the hub's 20 an hour
        # the folder comes first: in a folder that cannot be searched Python 3.12 and 3.13 raise from every
        # look at the file itself, where 3.14 answers False
        if not path.parent.is_dir():
            raise SystemExit(f"the folder {path.parent} does not exist")
        # the save makes a new file in the folder and moves it over the old one, so it needs both
        if not os.access(path.parent, os.W_OK | os.X_OK):
            raise SystemExit(
                f"the folder {path.parent} cannot be written, so the credential could not be saved"
            )
        if path.is_symlink():
            raise SystemExit(f"{path} is a symbolic link: give the credentials file's real path")
        if path.is_dir():
            raise SystemExit(f"{path} is a folder: give a file path with --credentials")
        if path.exists() and not path.is_file():
            # the save refuses it too, but only after the server has issued an identity
            raise SystemExit(f"{path} is not a regular file: give a file path with --credentials")
        if path.exists() and not args.force:
            try:
                old = Credentials.load(path)
                held = f"hub {old.device_id} paired with {old.server}"
            except (OSError, ValueError, KeyError, TypeError, AttributeError, OverflowError):
                held = "a credential that cannot be read"
            raise SystemExit(
                f"{path} already holds {held}. Pairing again replaces it and that hub's identity "
                "is lost: add --force to go ahead or give another --credentials file"
            )
        server = args.server or DEFAULT_SERVER
        warn_if_plain(server)
        try:
            pair(server, path)
        except httpx.HTTPError as error:
            raise SystemExit(http_failure(error)) from None
        except KeyboardInterrupt:
            # once the code is shown the identity is saved, so typing the code in later still pairs it
            kept = f"the identity in {path} is kept" if path.exists() else "no identity was saved"
            print(f"stopped: {kept}", file=sys.stderr)
            raise SystemExit(130) from None
        return
    if args.profile is None:
        parser.error("--profile is required unless --pair is used")
    profile = load_profile(args.profile)
    session = build_session(profile, seed=args.seed)
    if args.dry_run:
        print(json.dumps(session, indent=2))
        return
    creds = load_credentials(args.credentials)

    if mqtt_at is not None:
        host, port = mqtt_at
        if not args.mqtt_tls:
            print(
                "warning: plain MQTT sends the device secret unencrypted, use --mqtt-tls outside development",
                file=sys.stderr,
            )
        creds.boot += 1  # a new run is a new power-up, so message counters start again
        try:
            creds.save(args.credentials)
        except OSError as error:
            raise SystemExit(
                f"cannot save the credential to {args.credentials}: {error.strerror or error}"
            ) from None
        try:
            report = run_session(
                host,
                port,
                creds.device_id,
                creds.device_secret,
                creds.boot,
                profile["id"],
                session["events"],
                tls=args.mqtt_tls,
                ca_file=args.mqtt_ca,
            )
        except BrokerRefused as error:
            hint = "check the hub has been claimed. If it has, pair again with melophos-sim --pair --force"
            raise SystemExit(f"{error}: {hint}") from None
        except BrokerUnreachable as error:
            raise SystemExit(
                f"{error}: check {host}:{port} is the broker and whether it wants --mqtt-tls"
            ) from None
        except OSError as error:
            raise SystemExit(f"cannot reach the broker at {host}:{port}: {error}") from None
        except KeyboardInterrupt:
            stopped()
        print(f"published {report.sent} messages for session {report.session_ref}")
        if report.refused:
            raise SystemExit(f"the broker refused: {', '.join(report.refused)}")
        return

    server = args.server or creds.server
    if args.server and args.server.rstrip("/") != creds.server.rstrip("/") and not args.force:
        # the device secret goes in every call, so it is sent only where it was made unless the owner says so
        raise SystemExit(
            f"this credential was paired with {creds.server}. Sending it to {args.server} would give that "
            "server the device secret: leave --server out or add --force"
        )
    warn_if_plain(server)
    client = device_client(server, creds.device_id, creds.device_secret)
    try:
        stored = client.post_session(session)
        summary = stored["summary"]
        seconds = summary["duration_ms"] / 1000
        line = f"session {stored['id']}: {summary['notes_played']} notes in {seconds:.1f} s"
    except httpx.HTTPError as error:
        raise SystemExit(http_failure(error)) from None
    except (ValueError, KeyError, TypeError):
        raise SystemExit("the server's answer to the session is not one this simulator knows") from None
    except KeyboardInterrupt:
        stopped()
    finally:
        client.close()
    print(line)


if __name__ == "__main__":
    main()
