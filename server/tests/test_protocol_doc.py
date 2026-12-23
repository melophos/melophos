"""docs/protocol.md must say what the server accepts: every example in it is checked against the server's models."""

import json
import re
from datetime import UTC, datetime, timedelta
from pathlib import Path
from typing import Annotated

import pytest
from pydantic import Field, TypeAdapter, ValidationError

from app.mqtt import MAX_BYTES, MODELS, parse_topic

DOC = Path(__file__).resolve().parents[2] / "docs" / "protocol.md"

pytestmark = pytest.mark.skipif(not DOC.is_file(), reason="docs/ is not part of this checkout")


def examples() -> list[tuple[str, str]]:
    text = DOC.read_text()
    return re.findall(r"<!-- example: (\w+) -->\n```json\n(.*?)\n```", text, re.S)


def test_every_kind_has_an_example_in_the_document():
    assert {kind for kind, _ in examples()} == set(MODELS)


@pytest.mark.parametrize(("kind", "body"), examples() or [("none", "")])
def test_each_example_is_accepted_by_the_servers_models(kind, body):
    assert parse_topic(f"melophos/hub-a1b2c3d4e5f6/{kind}") is not None
    assert len(body.encode()) <= MAX_BYTES[kind]
    # the dates in the document are only illustrative and the server accepts a start within the last year,
    # so the check puts the example start at a recent time and leaves every other field as written
    parsed = json.loads(body)
    if "started_at" in parsed:
        parsed["started_at"] = (datetime.now(UTC) - timedelta(hours=1)).isoformat()
    MODELS[kind].model_validate_json(json.dumps(parsed))
    assert parsed["boot"] >= 0


def test_every_model_field_is_described_in_the_document():
    text = DOC.read_text()
    for kind, model in MODELS.items():
        for name in model.model_fields:
            assert f"`{name}`" in text, f"{kind}.{name} is missing from docs/protocol.md"


def test_the_documented_limits_match_the_code():
    from app import mqtt

    text = DOC.read_text()
    assert f"{mqtt.MAX_NOTES_PER_BATCH:,}".replace(",", " ") in text
    assert f"{mqtt.MAX_SESSION_EVENTS:,}".replace(",", " ") in text
    assert "64 KiB" in text and "128 KiB" in text and "4 KiB" in text
    assert MAX_BYTES == {"notes": 64 * 1024, "status": 4 * 1024, "session": 128 * 1024}
    assert f"(0 to {mqtt.MAX_EVENTS_IN_SESSION_MESSAGE:,})".replace(",", " ") in text


def test_the_documented_message_allowances_match_the_code():
    from app import ingest
    from app.routers.sessions import SESSIONS_PER_HOUR

    text = DOC.read_text()
    assert f"Each hub may send {ingest.MESSAGE_RATE:g} messages a second on average." in text
    assert f"Its allowance holds up to {ingest.MESSAGE_CREDIT:,} messages".replace(",", " ") in text
    assert f"of its own of {ingest.SESSION_CREDIT} an hour with up to {ingest.SESSION_CREDIT} at once" in text
    assert f"at most {SESSIONS_PER_HOUR} new sessions in any hour" in text
    # the pace the document asks of a hub stays inside the average it promises
    assert "pace itself at one message every 110 ms" in text and ingest.MESSAGE_RATE > 1 / 0.110
    assert "any 10 seconds" not in text


def test_the_documented_quiet_close_matches_the_code():
    from app.store import QUIET_AFTER

    text = DOC.read_text()
    hours = QUIET_AFTER.total_seconds() / 3600
    assert f"closed by the server once it has had no message for {hours:g} hours" in text
    assert "A webhook receiver gets such a session at most twice, once for each `end_reason`." in text


def test_the_document_no_longer_calls_the_notes_body_an_array():
    assert "JSON array" not in DOC.read_text()


def test_an_example_with_a_flaw_would_be_caught():
    flawed = '{"boot": 7, "seq": 1, "session_ref": "s", "started_at": "2026-09-30T18:00:00", "profile_id": "p", "events": []}'
    with pytest.raises(ValueError):
        MODELS["notes"].model_validate_json(flawed)


def test_the_worked_broker_password_example_is_what_the_server_and_the_client_compute():
    import sys

    from app.security import broker_password

    block = re.search(r"<!-- example: broker-password -->\n```json\n(.*?)\n```", DOC.read_text(), re.S)
    assert block, "the document needs the worked example"
    example = json.loads(block.group(1))
    assert broker_password(example["device_secret"]) == example["broker_password"]
    assert (
        len(example["broker_password"]) == 64
        and example["broker_password"] == example["broker_password"].lower()
    )
    client_dir = Path(__file__).resolve().parents[2] / "client"
    sys.path.insert(0, str(client_dir))
    from melophos_client.mqtt import broker_password as hub_side

    assert hub_side(example["device_secret"]) == example["broker_password"]


def test_the_broker_packet_limit_carries_the_largest_body_with_its_topic_and_headers():
    from app.mqtt import MAX_TOPIC_LENGTH

    start = (Path(__file__).resolve().parents[1] / "deploy" / "mosquitto" / "start.sh").read_text()
    limits = [int(n) for n in re.findall(r"^max_packet=(\d+)$", start, re.M)]
    assert len(limits) == 1, limits
    # the same limit on the plain and the TLS listener
    assert start.count("max_packet_size") == 2 and start.count('echo "max_packet_size $max_packet"') == 2
    # a PUBLISH is a fixed header (5 bytes at most), the topic with its 2-byte length, a 2-byte packet id and the
    # MQTT 5 properties. 512 bytes is far more than the properties take
    needed = max(MAX_BYTES.values()) + MAX_TOPIC_LENGTH + 2 + 5 + 2
    assert limits[0] >= needed + 512


def test_the_profile_id_rule_is_the_profile_schema_rule_in_every_model_and_the_document():
    from app.schemas import PracticeSessionIn

    schema = json.loads((DOC.parents[1] / "profiles" / "schema.json").read_text())
    limit, pattern = schema["properties"]["id"]["maxLength"], schema["properties"]["id"]["pattern"]
    # the schema ends its pattern with (?!\n) because $ in some engines matches before a final line break. The
    # models' engine has no look-ahead and its $ only matches at the very end, so they carry the pattern without it
    # and the ids below prove the two still agree
    assert pattern.endswith("$(?!\\n)"), pattern
    plain = pattern.removesuffix("(?!\\n)")
    # the hub messages and the HTTP session route take the same ids, so the two paths cannot disagree
    for kind, model in {**MODELS, "HTTP session": PracticeSessionIn}.items():
        field = model.model_fields.get("profile_id")
        if field is not None:
            assert any(getattr(m, "max_length", None) == limit for m in field.metadata), kind
            assert any(getattr(m, "pattern", None) == plain for m in field.metadata), kind
    rule = TypeAdapter(Annotated[str, Field(max_length=limit, pattern=plain)])
    for good in ("piano-88", "a", "a" * limit):
        assert rule.validate_python(good) == good
    for bad in ("piano-88\n", "Piano", "a--b", "-a", "a-", ""):
        assert re.fullmatch(pattern, bad) is None, bad
        with pytest.raises(ValidationError):
            rule.validate_python(bad)
    with pytest.raises(ValidationError):
        rule.validate_python("a" * (limit + 1))
    rule = f"| `profile_id` | string | 1 to {limit} characters, lower case letters and digits joined by single dashes"
    assert rule in DOC.read_text()


def test_the_firmware_rule_in_the_document_is_the_models():
    from app.mqtt import FIRMWARE_PATTERN, StatusMessage

    field = StatusMessage.model_fields["firmware"]
    assert any(getattr(m, "pattern", None) == FIRMWARE_PATTERN for m in field.metadata)
    assert any(getattr(m, "max_length", None) == 32 for m in field.metadata)
    assert "| `firmware` | string | 1 to 32 printable ASCII characters (space to `~`)" in DOC.read_text()


NETCTL = Path(__file__).resolve().parents[2] / "firmware" / "lib" / "netctl" / "netctl.cpp"


@pytest.mark.skipif(not NETCTL.is_file(), reason="firmware/ is not part of this checkout")
def test_the_hubs_broker_refusal_line_is_the_one_the_document_quotes():
    # a hub owner searches the document for the line the serial port shows. The two must not drift apart
    said = re.search(r'say\("(mqtt: the broker refused[^"]*)"\)', NETCTL.read_text())
    assert said is not None
    assert f"`{said.group(1)}`" in DOC.read_text()
