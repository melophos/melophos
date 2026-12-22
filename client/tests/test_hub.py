"""The simulator behaves as docs/protocol.md asks of a hub: server, pairing, credential, broker and limits."""

import ast
import contextlib
import http.server
import json
import os
import random
import socket
import stat
import threading
import time
from collections import OrderedDict
from pathlib import Path
from types import SimpleNamespace
from urllib.parse import urlsplit

import httpx
import pytest

from melophos_client import credentials, mqtt, simulator
from melophos_client.api import Client
from melophos_client.credentials import Credentials

ROOT = Path(__file__).resolve().parents[2]

PIANO_61 = {"id": "piano-61", "type": "keyboard", "notes": {"lowest": 36, "highest": 96}}


def mocked(monkeypatch, handler, seen=None):
    """Replaces the simulator's Client with one on a mock transport, recording the base address of each."""

    def make(server, **kwargs):
        if seen is not None:
            seen.append(server)
        return Client(server, transport=httpx.MockTransport(handler), **kwargs)

    monkeypatch.setattr(simulator, "Client", make)


@pytest.fixture
def profile(tmp_path):
    path = tmp_path / "piano-61.json"
    path.write_text(json.dumps(PIANO_61))
    return path


@pytest.fixture
def paired(tmp_path):
    path = tmp_path / "creds.json"
    Credentials("http://paired.test", "hub-1", "mph_secret").save(path)
    return path


def stored(_request):
    return httpx.Response(201, json={"id": "s1", "summary": {"notes_played": 30, "duration_ms": 20_000}})


def test_another_server_is_refused_without_force_since_it_would_get_the_secret(monkeypatch, profile, paired):
    seen = []
    mocked(monkeypatch, stored, seen)
    with pytest.raises(SystemExit, match="paired with http://paired.test.*--force"):
        simulator.main(
            ["--profile", str(profile), "--credentials", str(paired), "--server", "http://other.test"]
        )
    assert seen == []
    simulator.main(
        ["--profile", str(profile), "--credentials", str(paired), "--server", "http://other.test", "--force"]
    )
    assert seen == ["http://other.test"]


def test_without_the_server_option_the_paired_server_is_used(monkeypatch, profile, paired):
    seen = []
    mocked(monkeypatch, stored, seen)
    simulator.main(["--profile", str(profile), "--credentials", str(paired)])
    assert seen == ["http://paired.test"]


def test_pairing_over_a_saved_credential_is_refused_without_force(monkeypatch, paired):
    before = paired.read_text()
    mocked(monkeypatch, lambda r: pytest.fail("no request may be sent"))
    with pytest.raises(SystemExit, match="hub-1.*--force"):
        simulator.main(["--pair", "--credentials", str(paired)])
    assert paired.read_text() == before


def test_pairing_with_force_replaces_the_saved_credential(monkeypatch, paired):
    def handler(request):
        if request.url.path == "/api/v1/pairing":
            return httpx.Response(
                201, json={"device_id": "hub-2", "device_secret": "mph_new", "code": "A", "expires_in": 600}
            )
        return httpx.Response(200, json={"paired": True, "claimed_by": "o***@example.test"})

    mocked(monkeypatch, handler)
    simulator.main(["--pair", "--force", "--credentials", str(paired), "--server", "http://localhost:8000"])
    assert Credentials.load(paired).device_id == "hub-2"


def test_the_owner_who_claimed_the_hub_is_shown(monkeypatch, tmp_path, capsys):
    def handler(request):
        if request.url.path == "/api/v1/pairing":
            return httpx.Response(
                201, json={"device_id": "hub-3", "device_secret": "mph_s", "code": "A", "expires_in": 600}
            )
        return httpx.Response(200, json={"paired": True, "claimed_by": "o***@example.test"})

    mocked(monkeypatch, handler)
    simulator.pair("http://server.test", tmp_path / "c.json", wait_s=5, poll_s=0)
    assert "claimed by o***@example.test" in capsys.readouterr().out


def test_an_expired_code_discards_the_identity(monkeypatch, tmp_path):
    def handler(request):
        if request.url.path == "/api/v1/pairing":
            return httpx.Response(
                201, json={"device_id": "hub-7", "device_secret": "mph_s", "code": "A", "expires_in": 600}
            )
        return httpx.Response(200, json={"paired": False})

    mocked(monkeypatch, handler)
    path = tmp_path / "c.json"
    with pytest.raises(SystemExit, match="expired"):
        simulator.pair("http://server.test", path, wait_s=0.05, poll_s=0.01)
    assert not path.exists()


def test_the_pairing_poll_is_every_three_seconds():
    assert simulator.POLL_S == 3.0


def test_an_existing_credentials_file_is_narrowed_to_owner_only(tmp_path):
    path = tmp_path / "creds.json"
    path.write_text("{}")
    os.chmod(path, 0o644)
    Credentials("http://s", "hub-1", "mph_secret").save(path)
    assert stat.S_IMODE(path.stat().st_mode) == 0o600


def test_a_credentials_path_that_is_a_link_is_refused(tmp_path):
    target = tmp_path / "elsewhere.json"
    target.write_text("{}")
    link = tmp_path / "creds.json"
    link.symlink_to(target)
    with pytest.raises(PermissionError, match="link"):
        Credentials("http://s", "hub-1", "mph_secret").save(link)
    assert target.read_text() == "{}"


def test_http_401_and_429_are_messages_not_tracebacks(monkeypatch, profile, paired):
    mocked(monkeypatch, lambda r: httpx.Response(401))
    with pytest.raises(SystemExit, match="pair again with melophos-sim --pair --force"):
        simulator.main(["--profile", str(profile), "--credentials", str(paired)])
    mocked(monkeypatch, lambda r: httpx.Response(429, headers={"Retry-After": "30"}))
    with pytest.raises(SystemExit, match="after 30 seconds"):
        simulator.main(["--profile", str(profile), "--credentials", str(paired)])


def test_plain_http_to_another_machine_warns_and_to_this_one_does_not(capsys):
    for loud in (
        "http://192.0.2.10:8000",
        "http://localhost.evil.test:8000",
        "http://localhost-proxy.test",
        "http://127.0.0.1.nip.io",
        "http://[::ffff:192.0.2.10]",
    ):
        simulator.warn_if_plain(loud)
        assert "plain http" in capsys.readouterr().err, loud
    for quiet in (
        "http://localhost:8000",
        "http://127.0.0.1:8000",
        "http://[::1]:8000",
        "https://example.test",
    ):
        simulator.warn_if_plain(quiet)
        assert capsys.readouterr().err == "", quiet


@pytest.mark.parametrize(
    ("value", "expected"),
    [
        ("broker.test", ("broker.test", 1883)),
        ("broker.test:1884", ("broker.test", 1884)),
        ("[::1]:8883", ("::1", 8883)),
        ("[2001:db8::1]", ("2001:db8::1", 1883)),
    ],
)
def test_host_and_port_are_read_including_ipv6(value, expected):
    assert simulator.split_host_port(value, 1883) == expected


@pytest.mark.parametrize("value", ["broker.test:port", "broker.test:99999", "::1:1883", ":1883", "a/b:1"])
def test_a_bad_host_or_port_is_a_usage_message(value, profile, paired, capsys):
    with pytest.raises(SystemExit) as stop:
        simulator.main(["--profile", str(profile), "--credentials", str(paired), "--mqtt", value])
    assert stop.value.code == 2
    assert "--mqtt" in capsys.readouterr().err


@pytest.mark.parametrize(
    "bad",
    [
        "not json",
        "[]",
        json.dumps({"type": "keyboard", "notes": {"lowest": 36, "highest": 96}}),
        json.dumps({"id": "p", "type": "keyboard", "notes": {"lowest": 36}}),
        json.dumps({"id": "p", "type": "keyboard", "notes": {"lowest": 96, "highest": 36}}),
        json.dumps({"id": "p", "type": "fretboard", "strings": [], "frets": 22}),
        json.dumps({"id": "p", "type": "fretboard", "strings": [40], "frets": 200}),
        json.dumps({"id": "p", "type": "drum"}),
    ],
)
def test_a_bad_profile_is_a_message_not_a_traceback(bad, tmp_path):
    path = tmp_path / "p.json"
    path.write_text(bad)
    with pytest.raises(SystemExit, match="profile"):
        simulator.main(["--profile", str(path), "--dry-run"])


def test_a_missing_profile_is_a_message(tmp_path):
    with pytest.raises(SystemExit, match="cannot read the profile"):
        simulator.main(["--profile", str(tmp_path / "none.json"), "--dry-run"])


def test_every_event_names_the_network_as_its_source():
    events = simulator.scale_session(PIANO_61, seed=1)
    assert {e["source"] for e in events} == {"network"}


def test_a_batch_never_holds_more_than_the_protocol_allows():
    events = [{"t_ms": 0, "note": 60, "velocity": 50}] * 2_500
    grouped = mqtt.batches(events)
    assert [len(g) for g in grouped] == [1000, 1000, 500]
    assert sum(grouped, []) == events


def server_limiter():
    """The server's own rate rule, `_limited` in server/app/ingest.py, lifted out with the constants it reads.
    Importing the module would need its database driver, so the function is compiled from its source."""
    tree = ast.parse((ROOT / "server" / "app" / "ingest.py").read_text())
    names = {"MESSAGE_RATE", "MESSAGE_CREDIT", "SESSION_CREDIT", "SESSION_RATE", "MAX_TRACKED_DEVICES"}
    constants = [
        n
        for n in tree.body
        if isinstance(n, ast.Assign) and any(isinstance(t, ast.Name) and t.id in names for t in n.targets)
    ]
    method = next(
        f
        for c in tree.body
        if isinstance(c, ast.ClassDef)
        for f in c.body
        if isinstance(f, ast.FunctionDef) and f.name == "_limited"
    )
    namespace: dict = {}
    exec(compile(ast.Module(body=[*constants, method], type_ignores=[]), "ingest.py", "exec"), namespace)
    return namespace


def paced_sends(count):
    """Send times of `count` messages offered back to back through the default pacer."""
    now = [0.0]

    def sleep(s):
        now[0] += s

    pacer = mqtt.Pacer(clock=lambda: now[0], sleep=sleep)
    sent = []
    for _ in range(count):
        pacer.wait()
        sent.append(now[0])
        now[0] += 0.001
    return sent


def refused_by_the_server(arrivals):
    limiter = server_limiter()
    clock = [0.0]
    server = SimpleNamespace(_clock=lambda: clock[0], _recent=OrderedDict())
    refused = 0
    for at in sorted(arrivals):
        clock[0] = at
        refused += limiter["_limited"](server, "hub-1")
    return refused


def test_the_clients_pacer_stays_inside_the_servers_rule():
    limiter = server_limiter()
    assert limiter["MESSAGE_RATE"] >= mqtt.RATE_MESSAGES / mqtt.PACE_WINDOW_S
    assert limiter["MESSAGE_CREDIT"] >= mqtt.RATE_MESSAGES


def test_paced_messages_all_pass_the_servers_own_rate_rule():
    sent = paced_sends(300)
    assert refused_by_the_server(sent) == 0
    # and still when the network delays each message by up to 0.45 s, which can bunch them on arrival
    rng = random.Random(7)
    assert refused_by_the_server([t + rng.uniform(0, 0.45) for t in sent]) == 0
    # the worst bunching: every other window's messages held up by 0.49 s and the rest not at all
    held = [t + (0.49 if int(t // mqtt.PACE_WINDOW_S) % 2 == 0 else 0.0) for t in sent]
    assert refused_by_the_server(held) == 0
    # the rule is real: a burst past a quiet hub's credit loses exactly what is past it
    credit = server_limiter()["MESSAGE_CREDIT"]
    assert refused_by_the_server([0.0] * (credit + 300)) == 300


def test_a_pacer_at_the_servers_own_rate_sends_on_the_buckets_edge():
    """The edge worked out from the server's numbers: a quiet hub may send MESSAGE_CREDIT at once and the next
    is refused. The empty bucket then earns one message in 1 / MESSAGE_RATE seconds, so a message a shade
    sooner is refused and one a shade later passes. A pacer set to that rate with no margin sends just past
    the edge each time."""
    limiter = server_limiter()
    credit, gap = limiter["MESSAGE_CREDIT"], 1 / limiter["MESSAGE_RATE"]
    burst = [0.0] * credit
    assert refused_by_the_server(burst) == 0
    assert refused_by_the_server([*burst, 0.0]) == 1
    assert refused_by_the_server([*burst, gap * 0.99]) == 1
    assert refused_by_the_server([*burst, gap * 1.01]) == 0
    now = [0.0]

    def sleep(s):
        now[0] += s

    pacer = mqtt.Pacer(count=1, window_s=gap, clock=lambda: now[0], sleep=sleep)
    # the last message of the burst goes through the pacer, so every later one is held for the bucket
    sent = burst[:-1]
    for _ in range(50):
        pacer.wait()
        sent.append(now[0])
    steps = [b - a for a, b in zip(sent[credit - 1 :], sent[credit:], strict=False)]
    assert all(gap < s < gap + 0.01 for s in steps)
    assert refused_by_the_server(sent) == 0


class _Reason:
    def __init__(self, failure, text="Not authorized"):
        self.is_failure = failure
        self._text = text

    def __str__(self):
        return self._text


class _FakeClient:
    """Stands in for paho's client: answers the login as the test says, from its network thread. As paho 2
    does, it reports the connection closed after a refused login and on the hub's own disconnect."""

    answer = _Reason(True)

    def __init__(self, *_a, **_k):
        self.on_connect = None
        self.on_publish = None
        self.on_disconnect = None
        self.stopped = False

    def username_pw_set(self, *_a):
        pass

    def connect(self, *_a, **_k):
        pass

    def loop_start(self):
        self.on_connect(self, None, None, self.answer, None)
        if self.answer.is_failure:
            self.on_disconnect(self, None, None, self.answer, None)

    def loop_stop(self):
        self.stopped = True

    def disconnect(self):
        self.on_disconnect(self, None, None, _Reason(False, "Normal disconnection"), None)


def test_a_refused_login_is_reported_at_once(monkeypatch):
    monkeypatch.setattr(mqtt.mqtt, "Client", _FakeClient)
    monkeypatch.setattr(mqtt, "ACK_TIMEOUT", 60.0)
    link = mqtt.HubLink("broker.test", 1883, "hub-1", "mph_secret")
    with pytest.raises(mqtt.BrokerRefused, match="Not authorized"):
        link.__enter__()


def test_an_accepted_login_opens_the_link(monkeypatch):
    monkeypatch.setattr(_FakeClient, "answer", _Reason(False, "Success"))
    monkeypatch.setattr(mqtt.mqtt, "Client", _FakeClient)
    with mqtt.HubLink("broker.test", 1883, "hub-1", "mph_secret") as link:
        assert link._connected


def test_a_limit_below_one_is_refused_before_sending_and_a_repeated_cursor_stops():
    seen = []

    def handler(request):
        seen.append(dict(request.url.params))
        # the same cursor every time, then an end after 10 pages so a client that loops still stops
        return httpx.Response(200, json={"items": [1], "next_cursor": "same" if len(seen) < 10 else None})

    c = Client("http://server.test", token="mpa_t", transport=httpx.MockTransport(handler))
    # the server answers a limit below 1 with 422, so the client names the mistake before sending
    with pytest.raises(ValueError, match="limit must be 1 or more"):
        c.sessions(limit=0)
    assert seen == []
    c.sessions(limit=1)
    assert seen[0] == {"limit": "1"}
    with pytest.raises(RuntimeError, match="twice"):
        list(c.iter_sessions())
    assert len(seen) == 3


def run(argv):
    """Runs the simulator and returns its exit: (code, message)."""
    with pytest.raises(SystemExit) as stop:
        simulator.main(argv)
    return stop.value.code


DAMAGED = [
    "{}",
    "not json",
    '{"server": "x"}',
    "[]",
    # a server field edited by hand into an address that cannot be used
    '{"server": "http://[::1", "device_id": "hub-1", "device_secret": "mph_s"}',
    '{"server": "ftp://s.test", "device_id": "hub-1", "device_secret": "mph_s"}',
    # json reads 1e400 as infinity, which has no whole number
    '{"server": "http://s.test", "device_id": "hub-1", "device_secret": "mph_s", "boot": 1e400}',
]


@pytest.mark.parametrize("content", DAMAGED)
def test_a_damaged_credentials_file_is_a_message(content, tmp_path, profile):
    path = tmp_path / "creds.json"
    path.write_text(content)
    code = run(["--profile", str(profile), "--credentials", str(path)])
    assert isinstance(code, str) and "damaged" in code


@pytest.mark.parametrize("content", ["not json", "[]", DAMAGED[-1]])
def test_pairing_over_a_damaged_credential_names_it_without_asking_the_server(content, monkeypatch, tmp_path):
    path = tmp_path / "creds.json"
    path.write_text(content)
    mocked(monkeypatch, lambda r: pytest.fail("no request may be sent"))
    code = run(["--pair", "--credentials", str(path)])
    assert isinstance(code, str) and "already holds a credential that cannot be read" in code


def test_credentials_that_are_a_folder_are_a_message(tmp_path, profile):
    # the temporary folder's own name holds the word "folder", so the whole phrase is checked
    code = run(["--profile", str(profile), "--credentials", str(tmp_path)])
    assert isinstance(code, str)
    assert code.endswith("is a folder: give the credentials file with --credentials")
    code = run(["--pair", "--credentials", str(tmp_path)])
    assert isinstance(code, str) and code.endswith("is a folder: give a file path with --credentials")


@pytest.mark.parametrize(
    "server", ["http://[::1", "", "ftp://x.test", "localhost:8000", "http://", "http://host:99999"]
)
def test_a_bad_server_address_is_a_usage_error(server, profile, paired, capsys):
    assert run(["--profile", str(profile), "--credentials", str(paired), "--server", server]) == 2
    assert "--server" in capsys.readouterr().err
    assert run(["--pair", "--credentials", str(paired), "--server", server]) == 2


@pytest.mark.parametrize("value", ["", "localhost:0"])
def test_an_empty_broker_or_port_zero_is_a_usage_error(value, profile, paired, capsys):
    assert run(["--profile", str(profile), "--credentials", str(paired), "--mqtt", value]) == 2
    assert "--mqtt" in capsys.readouterr().err


def test_the_server_option_with_mqtt_is_a_usage_error(profile, paired, capsys):
    argv = ["--profile", str(profile), "--credentials", str(paired), "--mqtt", "localhost:1883"]
    assert run([*argv, "--server", "http://localhost:8000"]) == 2
    assert "--server is for HTTP" in capsys.readouterr().err


def test_pairing_into_a_link_is_refused_before_the_server_is_asked(monkeypatch, tmp_path):
    target = tmp_path / "elsewhere.json"
    target.write_text("{}")
    link = tmp_path / "creds.json"
    link.symlink_to(target)
    mocked(monkeypatch, lambda r: pytest.fail("no request may be sent"))
    code = run(["--pair", "--force", "--credentials", str(link)])
    assert isinstance(code, str) and "symbolic link" in code


def pairing(polls):
    """A server that starts a pairing, then answers each status poll from `polls`: a dict, a status code, an
    exception to raise or text, sent as it is."""
    answers = iter(polls)

    def handler(request):
        if request.url.path == "/api/v1/pairing":
            return httpx.Response(
                201, json={"device_id": "hub-5", "device_secret": "mph_s", "code": "A", "expires_in": 600}
            )
        answer = next(answers)
        if isinstance(answer, BaseException):
            raise answer
        if isinstance(answer, int):
            return httpx.Response(answer, headers={"Retry-After": "7"})
        if isinstance(answer, str):
            return httpx.Response(200, text=answer)
        return httpx.Response(200, json=answer)

    return handler


def test_network_errors_503_and_429_while_polling_are_waited_out(monkeypatch, tmp_path):
    slept = []
    mocked(
        monkeypatch,
        pairing([httpx.ConnectError("down"), 503, 429, {"paired": False}, {"paired": True}]),
    )
    path = tmp_path / "c.json"
    creds = simulator.pair("http://server.test", path, wait_s=60, poll_s=0, sleep=slept.append)
    assert creds.device_id == "hub-5" and path.exists()
    # Retry-After is honoured on the 503 and the 429
    assert slept[1] == 7 and slept[2] == 7


def test_an_unreachable_server_at_the_end_keeps_the_identity(monkeypatch, tmp_path):
    mocked(monkeypatch, pairing([httpx.ConnectError("down")] * 3 + [503]))
    path = tmp_path / "c.json"
    with pytest.raises(SystemExit, match="kept"):
        simulator.pair("http://server.test", path, wait_s=0, poll_s=0, sleep=lambda _s: None)
    assert json.loads(path.read_text())["device_id"] == "hub-5"


def test_a_code_typed_in_the_last_seconds_still_counts(monkeypatch, tmp_path):
    # the deadline has passed by the first poll: that last poll still finds the hub paired
    mocked(monkeypatch, pairing([{"paired": True}]))
    path = tmp_path / "c.json"
    assert simulator.pair("http://server.test", path, wait_s=0, poll_s=0).device_id == "hub-5"
    assert path.exists()


def test_the_wait_lasts_the_codes_own_expiry(monkeypatch, tmp_path):
    now = [0.0]
    monkeypatch.setattr(simulator.time, "monotonic", lambda: now[0])

    def sleep(s):
        now[0] += s

    mocked(monkeypatch, pairing([{"paired": False}] * 1000))
    with pytest.raises(SystemExit, match="expired"):
        simulator.pair("http://server.test", tmp_path / "c.json", poll_s=3, sleep=sleep)
    assert now[0] == 600


def test_a_status_answer_that_is_not_json_is_a_message(monkeypatch, tmp_path):
    mocked(monkeypatch, pairing(["<html>"]))
    path = tmp_path / "c.json"
    with pytest.raises(SystemExit, match="not JSON"):
        simulator.pair("http://server.test", path, wait_s=5, poll_s=0)
    assert path.exists()


def test_a_401_while_polling_names_force_and_another_file(monkeypatch, tmp_path):
    mocked(monkeypatch, pairing([401]))
    code = run(["--pair", "--credentials", str(tmp_path / "c.json"), "--server", "http://localhost:8000"])
    assert isinstance(code, str) and "--force" in code and "--credentials" in code


def test_a_save_that_fails_midway_leaves_the_old_file_intact(tmp_path, monkeypatch):
    path = tmp_path / "creds.json"
    Credentials("http://s", "hub-1", "mph_old").save(path)

    def half(data, handle):
        handle.write('{"server": ')
        raise RuntimeError("disk full")

    monkeypatch.setattr(credentials.json, "dump", half)
    with pytest.raises(RuntimeError):
        Credentials("http://s", "hub-1", "mph_new").save(path)
    monkeypatch.undo()
    assert Credentials.load(path).device_secret == "mph_old"
    assert os.listdir(tmp_path) == ["creds.json"]


def test_a_save_is_owner_only_whatever_the_umask(tmp_path):
    old = os.umask(0)
    try:
        Credentials("http://s", "hub-1", "mph_secret").save(tmp_path / "creds.json")
    finally:
        os.umask(old)
    assert stat.S_IMODE((tmp_path / "creds.json").stat().st_mode) == 0o600


def test_a_pipe_at_the_path_is_refused_without_hanging(tmp_path):
    path = tmp_path / "creds.json"
    os.mkfifo(path)
    outcome = []

    def save():
        try:
            Credentials("http://s", "hub-1", "mph_secret").save(path)
            outcome.append(None)
        except Exception as error:
            outcome.append(error)

    worker = threading.Thread(target=save, daemon=True)
    worker.start()
    worker.join(5)
    assert not worker.is_alive(), "saving onto a pipe hung"
    assert isinstance(outcome[0], PermissionError)


def test_a_link_that_appears_after_the_check_never_receives_the_secret(tmp_path, monkeypatch):
    target = tmp_path / "elsewhere.json"
    target.write_text("{}")
    link = tmp_path / "creds.json"
    link.symlink_to(target)
    # the race: the path was checked while it was still a plain file
    monkeypatch.setattr(Path, "is_symlink", lambda self: False)
    Credentials("http://s", "hub-1", "mph_secret").save(link)
    monkeypatch.undo()
    assert target.read_text() == "{}"
    assert not link.is_symlink()
    assert stat.S_IMODE(link.stat().st_mode) == 0o600


class _Silent(_FakeClient):
    """A broker that never answers the login."""

    def loop_start(self):
        pass


class _Closing(_FakeClient):
    """A broker that closes the connection without answering the login."""

    def loop_start(self):
        self.on_disconnect(self, None, None, _Reason(True, "Unspecified error"), None)


def test_a_broker_that_never_answers_is_a_timeout_not_a_refusal(monkeypatch):
    monkeypatch.setattr(mqtt.mqtt, "Client", _Silent)
    monkeypatch.setattr(mqtt, "CONNECT_TIMEOUT", 0.05)
    with pytest.raises(mqtt.BrokerUnreachable, match="did not answer"):
        mqtt.HubLink("broker.test", 1883, "hub-1", "mph_secret").__enter__()


def test_a_broker_that_closes_ends_the_wait_at_once(monkeypatch):
    monkeypatch.setattr(mqtt.mqtt, "Client", _Closing)
    monkeypatch.setattr(mqtt, "CONNECT_TIMEOUT", 30.0)
    started = time.monotonic()
    with pytest.raises(mqtt.BrokerUnreachable, match="closed"):
        mqtt.HubLink("broker.test", 1883, "hub-1", "mph_secret").__enter__()
    assert time.monotonic() - started < 5


def test_an_unreachable_broker_is_a_message(monkeypatch, profile, paired):
    monkeypatch.setattr(mqtt.mqtt, "Client", _Silent)
    monkeypatch.setattr(mqtt, "CONNECT_TIMEOUT", 0.05)
    code = run(["--profile", str(profile), "--credentials", str(paired), "--mqtt", "localhost:1883"])
    assert isinstance(code, str) and "did not answer" in code and "refused" not in code


def test_a_credential_that_cannot_be_saved_is_a_message(monkeypatch, profile, paired):
    def fail(self, path):
        raise PermissionError(13, "Permission denied")

    monkeypatch.setattr(Credentials, "save", fail)
    code = run(["--profile", str(profile), "--credentials", str(paired), "--mqtt", "localhost:1883"])
    assert isinstance(code, str) and "cannot save" in code


def test_pairing_into_a_folder_that_cannot_be_written_is_refused_first(monkeypatch, tmp_path):
    folder = tmp_path / "locked"
    folder.mkdir()
    folder.chmod(0o500)
    mocked(monkeypatch, lambda r: pytest.fail("no request may be sent"))
    try:
        code = run(["--pair", "--credentials", str(folder / "c.json"), "--server", "http://localhost:8000"])
    finally:
        folder.chmod(0o700)
    assert isinstance(code, str) and "cannot be written" in code


def test_a_pairing_that_cannot_be_saved_is_a_message(monkeypatch, tmp_path):
    def fail(self, path):
        raise OSError(28, "No space left on device")

    monkeypatch.setattr(Credentials, "save", fail)
    mocked(monkeypatch, pairing([]))
    code = run(["--pair", "--credentials", str(tmp_path / "c.json"), "--server", "http://localhost:8000"])
    assert isinstance(code, str) and "cannot save" in code


@pytest.mark.parametrize(
    "answer",
    [
        "not json",
        [],
        {"id": "s1"},
        {"id": "s1", "summary": "x"},
        {"id": "s1", "summary": {"notes_played": 30, "duration_ms": "20 s"}},
    ],
)
def test_a_session_answer_of_the_wrong_shape_is_a_message(answer, monkeypatch, profile, paired):
    def handler(_request):
        if isinstance(answer, str):
            return httpx.Response(201, text=answer)
        return httpx.Response(201, json=answer)

    mocked(monkeypatch, handler)
    code = run(["--profile", str(profile), "--credentials", str(paired)])
    assert code == "the server's answer to the session is not one this simulator knows"


@pytest.mark.parametrize("text", ["[]", '"x"', "7", "null"])
def test_a_status_answer_that_is_not_an_object_is_a_message(text, monkeypatch, tmp_path):
    mocked(monkeypatch, pairing([text]))
    path = tmp_path / "c.json"
    with pytest.raises(SystemExit, match="answer to the status poll is not one this simulator knows"):
        simulator.pair("http://server.test", path, wait_s=5, poll_s=0)
    assert path.exists()


def interrupted(argv):
    """Runs the simulator as `run` does. A Ctrl-C that escapes fails the test here, since one that reached
    pytest would stop the whole run."""
    try:
        return run(argv)
    except KeyboardInterrupt:
        pytest.fail("Ctrl-C ended in a traceback")


def test_ctrl_c_while_waiting_keeps_the_identity_and_exits_130(monkeypatch, tmp_path, capsys):
    mocked(monkeypatch, pairing([KeyboardInterrupt()]))
    path = tmp_path / "c.json"
    assert interrupted(["--pair", "--credentials", str(path), "--server", "http://localhost:8000"]) == 130
    assert capsys.readouterr().err.splitlines()[-1] == f"stopped: the identity in {path} is kept"
    assert Credentials.load(path).device_id == "hub-5"


def test_ctrl_c_before_an_identity_is_saved_says_none_was(monkeypatch, tmp_path, capsys):
    def handler(_request):
        raise KeyboardInterrupt

    mocked(monkeypatch, handler)
    path = tmp_path / "c.json"
    assert interrupted(["--pair", "--credentials", str(path), "--server", "http://localhost:8000"]) == 130
    assert capsys.readouterr().err.splitlines()[-1] == "stopped: no identity was saved"
    assert not path.exists()


@contextlib.contextmanager
def listening(answers):
    """A real HTTP server on this machine, in a thread. It records each request as (method, target,
    Authorization header) and answers from `answers`, keyed by path: (status, JSON body)."""
    seen = []

    class Handler(http.server.BaseHTTPRequestHandler):
        def answer(self):
            self.rfile.read(int(self.headers.get("Content-Length") or 0))
            seen.append((self.command, self.path, self.headers.get("Authorization")))
            status, body = answers.get(urlsplit(self.path).path, (200, {}))
            data = json.dumps(body).encode()
            self.send_response(status)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

        do_GET = do_POST = answer

        def log_message(self, *_args):
            pass

    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    try:
        yield f"http://127.0.0.1:{server.server_address[1]}", seen
    finally:
        server.shutdown()
        server.server_close()


def use_proxy(monkeypatch, proxy):
    """Sets HTTP_PROXY as a developer's shell might, with no other proxy setting."""
    for name in list(os.environ):
        if name.lower().endswith("_proxy"):
            monkeypatch.delenv(name)
    monkeypatch.setenv("HTTP_PROXY", proxy)


def test_a_server_on_this_machine_gets_the_secret_directly_whatever_the_proxy(monkeypatch, profile, tmp_path):
    stored = {"id": "s1", "summary": {"notes_played": 30, "duration_ms": 20_000}}
    answers = {"/api/v1/sessions": (201, stored)}
    with listening(answers) as (server, at_server), listening({}) as (proxy, at_proxy):
        use_proxy(monkeypatch, proxy)
        path = tmp_path / "creds.json"
        Credentials(server, "hub-1", "mph_secret").save(path)
        simulator.main(["--profile", str(profile), "--credentials", str(path)])
    assert at_proxy == []
    assert at_server == [("POST", "/api/v1/sessions", "Device hub-1:mph_secret")]


def test_pairing_with_a_server_on_this_machine_goes_round_the_proxy(monkeypatch, tmp_path):
    started = {"device_id": "hub-9", "device_secret": "mph_s", "code": "A", "expires_in": 600}
    answers = {"/api/v1/pairing": (201, started), "/api/v1/device": (200, {"paired": True})}
    with listening(answers) as (server, at_server), listening({}) as (proxy, at_proxy):
        use_proxy(monkeypatch, proxy)
        simulator.pair(server, tmp_path / "c.json", wait_s=5, poll_s=0)
    assert at_proxy == []
    assert [(method, target) for method, target, _ in at_server] == [
        ("POST", "/api/v1/pairing"),
        ("GET", "/api/v1/device"),
    ]


def test_a_proxy_that_would_carry_the_secret_over_plain_http_is_warned_of(monkeypatch, capsys):
    use_proxy(monkeypatch, "http://127.0.0.1:9")
    simulator.device_client("http://192.0.2.10:8000").close()
    assert "proxy" in capsys.readouterr().err
    for quiet in ("https://example.test", "http://localhost:8000", "http://[::1]:8000"):
        simulator.device_client(quiet).close()
        assert capsys.readouterr().err == "", quiet
    monkeypatch.setenv("NO_PROXY", "192.0.2.10")
    simulator.device_client("http://192.0.2.10:8000").close()
    assert capsys.readouterr().err == ""


def test_plain_http_to_another_machine_never_goes_through_a_proxy(monkeypatch):
    use_proxy(monkeypatch, "http://127.0.0.1:9")
    for server, trusted in [
        ("http://192.0.2.10:8000", False),
        ("http://localhost:8000", False),
        ("https://localhost:8000", False),
        ("https://example.test", True),
    ]:
        client = simulator.device_client(server)
        assert client._http.trust_env is trusted, server
        client.close()


def test_ctrl_c_while_a_session_is_sent_over_http_exits_130(monkeypatch, profile, tmp_path, capsys):
    def handler(_request):
        raise KeyboardInterrupt

    mocked(monkeypatch, handler)
    path = tmp_path / "creds.json"
    Credentials("http://localhost:8000", "hub-1", "mph_secret").save(path)
    assert interrupted(["--profile", str(profile), "--credentials", str(path)]) == 130
    assert capsys.readouterr().err.splitlines()[-1] == "stopped: the session may not have reached the server"


def test_ctrl_c_while_a_session_is_sent_over_mqtt_exits_130(monkeypatch, profile, tmp_path, capsys):
    def run_session(*_args, **_kwargs):
        raise KeyboardInterrupt

    monkeypatch.setattr(simulator, "run_session", run_session)
    path = tmp_path / "creds.json"
    Credentials("http://localhost:8000", "hub-1", "mph_secret").save(path)
    argv = ["--profile", str(profile), "--credentials", str(path), "--mqtt", "localhost:1883"]
    assert interrupted(argv) == 130
    assert capsys.readouterr().err.splitlines()[-1] == "stopped: the session may not have reached the server"


def in_time(fifo, call, *args):
    """Returns what `call(*args)` returned or raised, run in a thread. Opening a pipe to read waits for a
    writer for ever, so a call still running after 5 seconds is let go by opening the pipe and fails."""
    outcome = []

    def target():
        try:
            outcome.append(call(*args))
        except BaseException as error:
            outcome.append(error)

    worker = threading.Thread(target=target, daemon=True)
    worker.start()
    worker.join(5)
    if worker.is_alive():
        os.close(os.open(fifo, os.O_WRONLY | os.O_NONBLOCK))
        worker.join(5)
        pytest.fail("reading the credentials from a pipe hung")
    return outcome[0]


def test_a_pipe_at_the_credentials_path_is_refused_on_reading_too(monkeypatch, tmp_path, profile):
    path = tmp_path / "creds.json"
    os.mkfifo(path)
    assert isinstance(in_time(path, Credentials.load, path), PermissionError)
    code = in_time(path, run, ["--profile", str(profile), "--credentials", str(path)])
    assert code == f"{path} is not a regular file: give the credentials file with --credentials"
    # with --force the server would issue an identity before the save refused the path
    mocked(monkeypatch, lambda r: pytest.fail("no request may be sent"))
    for force in ([], ["--force"]):
        code = in_time(path, run, ["--pair", *force, "--credentials", str(path)])
        assert code == f"{path} is not a regular file: give a file path with --credentials", force


def as_before_3_14(monkeypatch, folder):
    """Python 3.12 and 3.13 raise PermissionError when a file in a folder that cannot be searched is looked
    at. 3.14 answers False, so the older behaviour is put back and a test holds on every supported version."""

    def strict(real):
        def look(self):
            if self.parent == folder:
                raise PermissionError(13, "Permission denied", str(self))
            return real(self)

        return look

    for name in ("exists", "is_dir", "is_file", "is_symlink"):
        monkeypatch.setattr(Path, name, strict(getattr(Path, name)))


def test_playing_from_a_folder_that_cannot_be_searched_is_a_message(monkeypatch, profile, tmp_path):
    folder = tmp_path / "unsearchable"
    folder.mkdir()
    Credentials("http://localhost:8000", "hub-1", "mph_secret").save(folder / "c.json")
    folder.chmod(0o200)
    mocked(monkeypatch, lambda r: pytest.fail("no request may be sent"))
    as_before_3_14(monkeypatch, folder)
    try:
        code = run(["--profile", str(profile), "--credentials", str(folder / "c.json")])
    finally:
        folder.chmod(0o700)
    assert isinstance(code, str) and "cannot be searched" in code


def test_pairing_into_a_folder_that_cannot_be_searched_is_refused_first(monkeypatch, tmp_path):
    folder = tmp_path / "unsearchable"
    folder.mkdir()
    folder.chmod(0o200)
    mocked(monkeypatch, lambda r: pytest.fail("no request may be sent"))
    as_before_3_14(monkeypatch, folder)
    try:
        code = run(["--pair", "--credentials", str(folder / "c.json"), "--server", "http://localhost:8000"])
    finally:
        folder.chmod(0o700)
    assert isinstance(code, str) and "cannot be written" in code


def test_an_expired_identity_that_cannot_be_removed_is_a_message(monkeypatch, tmp_path):
    def refuse(self, missing_ok=False):
        raise PermissionError(13, "Permission denied")

    mocked(monkeypatch, pairing([{"paired": False}]))
    monkeypatch.setattr(Path, "unlink", refuse)
    path = tmp_path / "c.json"
    with pytest.raises(SystemExit, match=r"could not be removed \(Permission denied\).*--force"):
        simulator.pair("http://server.test", path, wait_s=0, poll_s=0)


def test_a_copy_left_by_a_crashed_save_is_removed_at_the_next_save(tmp_path):
    path = tmp_path / "creds.json"
    # mkstemp names a copy .creds.json. then 8 of a to z, 0 to 9 and _ then .tmp
    stale = tmp_path / ".creds.json.ab12cd_9.tmp"
    fresh = tmp_path / ".creds.json.zz34ef_0.tmp"
    others = [
        tmp_path / name
        for name in (
            ".creds.json.tmp",
            ".creds.json.ab12cd9.tmp",
            # upper case is no name mkstemp gives. it differs from the stale one in more than case, since a
            # file system that ignores case would take the two for one file
            ".creds.json.QR56GH_1.tmp",
            ".other.json.ab12cd_9.tmp",
            "creds.json.ab12cd_9.tmp",
            ".creds.json.ab12cd_9.tmp.bak",
        )
    ]
    hour_ago = time.time() - 3600
    for left in (stale, fresh, *others):
        left.write_text('{"device_secret": "mph_ha')
        if left is not fresh:
            os.utime(left, (hour_ago, hour_ago))
    Credentials("http://s", "hub-1", "mph_secret").save(path)
    assert not stale.exists()
    # a copy written in the last minute may be another save's, still running
    assert fresh.exists()
    assert [left.name for left in others if not left.exists()] == []
    assert Credentials.load(path).device_secret == "mph_secret"


def test_a_real_broker_that_accepts_and_never_answers_is_a_timeout(monkeypatch):
    # the fake brokers once hid that paho's own disconnect read as the broker closing, so this one is real
    monkeypatch.setattr(mqtt, "CONNECT_TIMEOUT", 1.0)
    with socket.create_server(("127.0.0.1", 0)) as silent:
        started = time.monotonic()
        with pytest.raises(mqtt.BrokerUnreachable, match=r"did not answer the login within 1 s"):
            mqtt.HubLink("127.0.0.1", silent.getsockname()[1], "hub-1", "mph_secret").__enter__()
    assert time.monotonic() - started < 10


def test_a_refused_broker_login_says_how_to_pair_again(monkeypatch, profile, paired):
    monkeypatch.setattr(mqtt.mqtt, "Client", _FakeClient)
    code = run(["--profile", str(profile), "--credentials", str(paired), "--mqtt", "localhost:1883"])
    assert isinstance(code, str) and "refused the login" in code and "--pair --force" in code
