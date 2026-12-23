"""The simulator's MQTT bodies against the server's own models, as firmware/test/contract_check.py does
for the hub's.

A change on either side that breaks the contract fails here: the server skips a body it cannot read and sends
nothing back, so the simulator would never learn of it.
"""

import json
import re
import sys
from datetime import UTC, datetime
from pathlib import Path

import pytest
from pydantic import ValidationError

from melophos_client import mqtt, simulator

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "server"))

from app.mqtt import BIG, MAX_BYTES, MODELS, parse_topic  # noqa: E402
from app.schemas import NoteEvent  # noqa: E402

DEVICE = "hub-a1b2c3d4e5f6"
PIANO_61 = {"id": "piano-61", "type": "keyboard", "notes": {"lowest": 36, "highest": 96}}


class _Recorder:
    """Stands in for the broker link: keeps every message and accepts it."""

    def __init__(self, *_a, **_k):
        self.messages: list[tuple[str, bytes]] = []

    def __enter__(self):
        _Recorder.last = self
        return self

    def __exit__(self, *_exc):
        pass

    def publish(self, topic, payload):
        self.messages.append((topic, payload if isinstance(payload, bytes) else mqtt.encode(payload)))
        return True


def check(kind: str, body: bytes):
    """Validates a body as the server does, then insists that every key is one the server knows. The models
    ignore unknown fields, so a renamed optional field would otherwise pass here and be dropped there."""
    model = MODELS[kind].model_validate_json(body)
    data = json.loads(body)
    assert set(data) <= set(MODELS[kind].model_fields), (kind, set(data) - set(MODELS[kind].model_fields))
    for event in data.get("events", []):
        assert set(event) <= set(NoteEvent.model_fields), (kind, set(event) - set(NoteEvent.model_fields))
    return model


def longest(kind: str, name: str) -> int:
    """The server's own limit on the length of a text field of a message."""
    return next(m.max_length for m in MODELS[kind].model_fields[name].metadata if hasattr(m, "max_length"))


def published(monkeypatch, events, profile_id="piano-61") -> list[tuple[str, bytes]]:
    monkeypatch.setattr(mqtt, "HubLink", _Recorder)
    report = mqtt.run_session(
        "broker.test",
        1883,
        DEVICE,
        "mph_secret",
        7,
        profile_id,
        events,
        pacer=mqtt.Pacer(clock=lambda: 0.0, sleep=lambda _s: None),
    )
    assert report.sent == len(_Recorder.last.messages) and not report.refused
    return _Recorder.last.messages


def test_every_simulated_message_is_accepted_by_the_server_models(monkeypatch):
    messages = published(monkeypatch, simulator.scale_session(PIANO_61, seed=1))
    kinds = [topic.rsplit("/", 1)[1] for topic, _ in messages]
    assert kinds[0] == "status" and kinds[-1] == "session" and "notes" in kinds
    for topic, body in messages:
        parsed = parse_topic(topic)
        assert parsed is not None and parsed.device_id == DEVICE, topic
        assert len(body) <= MAX_BYTES[parsed.kind], topic
        model = check(parsed.kind, body)
        if parsed.kind == "notes":
            assert all(e.source.value == "network" for e in model.events)


def test_full_batches_at_the_largest_values_still_fit_the_models(monkeypatch):
    # 2 500 events in one quarter second, each field at its largest: split into batches of 1 000 that stay
    # under the server's size limit
    last = 21_600_000
    events = [{"t_ms": last, "note": 127, "velocity": 127, "source": "network"}] * 2_500
    messages = published(monkeypatch, events)
    notes = [body for topic, body in messages if topic.endswith("/notes")]
    assert [len(json.loads(b)["events"]) for b in notes] == [1000, 1000, 500]
    for topic, body in messages:
        kind = topic.rsplit("/", 1)[1]
        assert len(body) <= MAX_BYTES[kind], (kind, len(body))
        check(kind, body)
        # the same bodies widened: boot and seq just under 2^53, session_ref as long as the server takes,
        # profile_id as long as the simulator allows and a start time with microseconds and an offset.
        # firmware, inputs and dropped_events keep the simulator's own values
        data = json.loads(body)
        data.update(boot=BIG - 1, seq=BIG - 1)
        if "session_ref" in data:
            data["session_ref"] = "s" * longest(kind, "session_ref")
        if "profile_id" in data:
            data["profile_id"] = "p" * simulator.MAX_PROFILE_ID
        if "started_at" in data:
            data["started_at"] = data["started_at"][:19] + ".999999+00:00"
        widest = mqtt.encode(data)
        assert len(widest) <= MAX_BYTES[kind], (kind, len(widest))
        check(kind, widest)


def test_the_broker_password_matches_the_documented_example():
    protocol = (ROOT / "docs" / "protocol.md").read_text()
    block = re.search(r"<!-- example: broker-password -->\s*```json\s*(\{.*?\})\s*```", protocol, re.S)
    assert block, "docs/protocol.md has no broker-password example"
    example = json.loads(block.group(1))
    assert mqtt.broker_password(example["device_secret"]) == example["broker_password"]


def test_a_profile_id_as_long_as_the_simulator_allows_is_one_the_server_takes(monkeypatch):
    # the simulator refuses an id longer than the hub keeps. the server must take every id it allows, since
    # it would drop such a session without a word. the server may allow more, so this is no equality
    for kind in MODELS:
        assert longest(kind, "profile_id") >= simulator.MAX_PROFILE_ID, kind
    widest = "p" * simulator.MAX_PROFILE_ID
    assert simulator.check_profile({**PIANO_61, "id": widest})
    for bad in ("", widest + "p"):
        with pytest.raises(ValueError, match="id of 1 to"):
            simulator.check_profile({**PIANO_61, "id": bad})
    for topic, body in published(monkeypatch, simulator.scale_session(PIANO_61, seed=1), widest):
        check(topic.rsplit("/", 1)[1], body)


HUB_PROFILE = ROOT / "firmware" / "lib" / "profile" / "profile.h"


@pytest.mark.skipif(not HUB_PROFILE.is_file(), reason="firmware/ is not part of this checkout")
def test_the_simulators_profile_id_limit_is_the_hubs():
    # the test above claims the simulator stops where the hub does. this reads the hub's limit, limits::kIdMax
    found = re.search(r"const size_t kIdMax = (\d+);", HUB_PROFILE.read_text())
    assert found, "kIdMax is no longer in firmware/lib/profile/profile.h: update this test"
    assert simulator.MAX_PROFILE_ID == int(found.group(1)) == 32


def test_a_body_the_server_refuses_is_caught_here():
    # the check itself can fail: an event with no velocity is not a note event. the start is now, so the
    # velocity is the only fault on whatever day this runs
    body = json.dumps(
        {
            "boot": 1,
            "seq": 1,
            "session_ref": "r",
            "started_at": datetime.now(UTC).isoformat(),
            "profile_id": "p",
            "events": [{"t_ms": 0, "note": 60}],
        }
    )
    with pytest.raises(ValidationError) as refused:
        MODELS["notes"].model_validate_json(body)
    assert [error["loc"] for error in refused.value.errors()] == [("events", 0, "velocity")]
