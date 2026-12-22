"""Tests for contract_check.py.

    python test/test_contract_check.py      # from firmware/, with pydantic installed

The golden MQTT messages started at 2026-01-01T00:00:00Z, the wall clock test_publish gives the hub. The server
refuses a started_at more than 366 days before its own clock, so contract_check.py checks the golden lines with
the server's clock pinned at that moment. GoldenLinesAtAnyDate moves the server's clock to 2030 and checks that the
golden lines still pass while the started_at window still refuses what it should. TheServerTakesWhatTheHubSends
holds the server's window to the hub's: a message the hub still sends must not be one the server refuses.

The other tests hold the pairing half of the check: the hub's rules are read from the firmware (a change there is
seen), the server's route options are read from its code and each reply is held to the hub's reader, the fields it
needs and the kinds it reads them in. TheVectorsComeFromWledPy rebuilds test/data/wled_vectors.txt with
make_wled_vectors.py and checks it matches the file byte for byte.
"""

import ast
import contextlib
import io
import json
import re
import sys
import unittest
from datetime import UTC, datetime, timedelta
from pathlib import Path
from unittest import mock

from pydantic import BaseModel, Field

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import contract_check  # noqa: E402
import make_wled_vectors  # noqa: E402

schemas = contract_check.schemas  # the server's app.schemas, which bounded_start reads the time through

FAR_AHEAD = datetime(2030, 6, 1, 12, 0, tzinfo=UTC)
GOLDEN = (HERE / "data" / "mqtt_golden.txt").read_text().splitlines()


def server_clock(moment: datetime):  # type: ignore[no-untyped-def]
    """Stops the clock app.schemas reads, the same one bounded_start asks for the time."""

    class Stopped(datetime):
        @classmethod
        def now(cls, tz=None):  # type: ignore[no-untyped-def, override]
            return moment.astimezone(tz) if tz is not None else moment.astimezone().replace(tzinfo=None)

    return mock.patch.object(schemas, "datetime", Stopped)


def golden(kind: str) -> str:
    return next(line for line in GOLDEN if line.startswith(kind + "\t"))


def failures(lines: list[str]) -> tuple[int, str]:
    """The lines checked at the golden moment only, without the window."""
    out = io.StringIO()
    with contextlib.redirect_stdout(out):
        count = contract_check.check_lines(lines, contract_check.GOLDEN_NOW)
    return count, out.getvalue()


def window(sources: dict[str, str] | None = None) -> tuple[int, str]:
    """The golden lines checked the way main() checks them: at the golden moment and at both ends of the window."""
    out = io.StringIO()
    with contextlib.redirect_stdout(out):
        count = contract_check.check_golden(GOLDEN, sources)
    return count, out.getvalue()


class GoldenLinesAtAnyDate(unittest.TestCase):
    def test_the_check_passes_with_the_server_clock_in_2030(self) -> None:
        out = io.StringIO()
        with server_clock(FAR_AHEAD), contextlib.redirect_stdout(out):
            code = contract_check.main()
        self.assertEqual(code, 0, out.getvalue())

    def test_the_2030_clock_is_the_one_the_models_read(self) -> None:
        # without the pin the golden session is refused at this clock, so the test above is not passing by luck
        payload = golden("session").split("\t", 1)[1]
        with server_clock(FAR_AHEAD), self.assertRaisesRegex(ValueError, "366 days"):
            contract_check.MODELS["session"].model_validate_json(payload)

    def test_a_golden_line_the_server_refuses_is_still_refused(self) -> None:
        notes = golden("notes")
        broken = notes.replace('"note":64', '"note":200', 1)  # past 127
        self.assertNotEqual(notes, broken)
        # spaces between the fields keep a status the model takes, so only the size limit can refuse it
        status = golden("status")
        limit = contract_check.MAX_BYTES["status"]
        filler = limit - len(status.split("\t", 1)[1].encode())
        at_the_limit = status.replace(',"seq"', "," + " " * filler + '"seq"', 1)
        over_it = status.replace(',"seq"', "," + " " * (filler + 1) + '"seq"', 1)
        self.assertEqual(len(at_the_limit.split("\t", 1)[1].encode()), limit)
        with server_clock(FAR_AHEAD):
            self.assertEqual(failures([notes])[0], 0)
            count, out = failures([broken])
            self.assertEqual(count, 1, out)
            self.assertIn("refused", out)
            self.assertEqual(failures([at_the_limit]), (0, "status: accepted\n"))
            count, out = failures([over_it])
        self.assertEqual(count, 1, out)
        self.assertIn("over the server's size limit", out)

    def test_a_start_more_than_366_days_before_the_golden_date_is_refused(self) -> None:
        start = '"started_at":"2026-01-01T00:00:00Z"'
        for kind in ("notes", "session"):
            line = golden(kind)
            self.assertIn(start, line)
            at_the_edge = line.replace(start, '"started_at":"2024-12-31T00:00:00Z"')  # 366 days before
            past_it = line.replace(start, '"started_at":"2024-12-30T23:59:59Z"')  # one second more
            a_day_ahead = line.replace(start, '"started_at":"2026-01-02T00:00:00Z"')  # the last start taken
            too_far_ahead = line.replace(start, '"started_at":"2026-01-02T00:00:01Z"')  # one second more
            with server_clock(FAR_AHEAD):
                self.assertEqual(failures([at_the_edge])[0], 0, kind)
                count, out = failures([past_it])
                self.assertEqual(count, 1, out)
                self.assertIn("366 days", out)
                self.assertEqual(failures([a_day_ahead])[0], 0, kind)
                self.assertEqual(failures([too_far_ahead])[0], 1, kind)

    def test_the_server_clock_is_given_back_after_the_check(self) -> None:
        # run outside any stopped clock, so a pin left behind shows here
        self.assertEqual(failures(GOLDEN)[0], 0)
        self.assertIs(schemas.datetime, datetime)
        self.assertEqual(window()[0], 0)
        self.assertIs(schemas.datetime, datetime)

    def test_the_pinned_moment_is_test_publishs_wall_clock(self) -> None:
        source = (HERE / "test_publish" / "test_main.cpp").read_text()
        body = source[source.index("void test_payloads_match_the_golden_files") :]
        found = re.search(r"wall\.epoch = (\d+);", body)
        assert found is not None
        self.assertEqual(datetime.fromtimestamp(int(found.group(1)), UTC), contract_check.GOLDEN_NOW)


def after(past: timedelta) -> str:
    """How check_golden names the kMaxPastS end of the hub's window."""
    return f"{contract_check.duration(past)} after the start (kMaxPastS)"


def before(future: timedelta) -> str:
    """How check_golden names the kMaxFutureS end of the hub's window."""
    return f"{contract_check.duration(future)} before the start (kMaxFutureS)"


class TheServerTakesWhatTheHubSends(unittest.TestCase):
    """The hub sends a message whose start is up to kMaxPastS behind its clock or kMaxFutureS ahead of it and holds
    back one further out. The real window is held inside the server's, not to fixed numbers, so narrowing it passes
    and widening it past the server's fails: exact numbers come only from sources a test writes. The golden notes
    and session start at the golden moment, so each drift below is two refusals and the status line none."""

    def test_the_hubs_window_is_no_wider_than_the_servers_at_either_end(self) -> None:
        past, future = contract_check.hub_window()
        self.assertLessEqual(past, schemas.MAX_PAST)
        self.assertLessEqual(future, schemas.MAX_FUTURE)

    def test_both_ends_of_the_hubs_window_pass_today(self) -> None:
        past, future = contract_check.hub_window()
        count, out = window()
        self.assertEqual(count, 0, out)
        self.assertIn(f"with its clock {after(past)} or {before(future)}", out)

    def test_a_server_that_forgets_a_second_sooner_than_the_hub_fails(self) -> None:
        past = contract_check.hub_window()[0]
        with mock.patch.object(schemas, "MAX_PAST", past - timedelta(seconds=1)):
            count, out = window()
        self.assertEqual(count, 2, out)
        self.assertEqual(out.count(f"with its clock {after(past)} but the server refused"), 2, out)

    def test_a_server_that_looks_a_second_less_far_ahead_than_the_hub_fails(self) -> None:
        future = contract_check.hub_window()[1]
        with mock.patch.object(schemas, "MAX_FUTURE", future - timedelta(seconds=1)):
            count, out = window()
        self.assertEqual(count, 2, out)
        self.assertEqual(out.count(f"with its clock {before(future)} but the server refused"), 2, out)

    def test_a_hub_that_keeps_messages_longer_than_the_server_fails(self) -> None:
        days = schemas.MAX_PAST // timedelta(days=1) + 1  # a day longer than the server keeps them
        longer = changed("lib/publish/mqttlink.h", r"kMaxPastS = [^;]+;", f"kMaxPastS = {days}LL * 86400;")
        past = contract_check.hub_window(longer)[0]
        self.assertEqual(past, timedelta(days=days))
        count, out = window(longer)
        self.assertEqual(count, 2, out)
        self.assertEqual(out.count(f"with its clock {after(past)} but the server refused"), 2, out)

    def test_a_hub_that_sends_starts_further_ahead_than_the_server_takes_fails(self) -> None:
        hours = schemas.MAX_FUTURE // timedelta(hours=1) + 1  # an hour further ahead than the server takes
        ahead = changed("lib/publish/mqttlink.h", r"kMaxFutureS = [^;]+;", f"kMaxFutureS = {hours} * 3600;")
        future = contract_check.hub_window(ahead)[1]
        self.assertEqual(future, timedelta(hours=hours))
        count, out = window(ahead)
        self.assertEqual(count, 2, out)
        self.assertEqual(out.count(f"with its clock {before(future)} but the server refused"), 2, out)

    def test_a_span_is_named_in_its_largest_whole_unit(self) -> None:
        # the texts above are built with duration, so its wording is held here
        named = {
            timedelta(days=366): "366 days",
            timedelta(days=1): "1 day",
            timedelta(hours=25): "25 hours",
            timedelta(minutes=90): "90 minutes",
            timedelta(seconds=1): "1 second",
        }
        for span, text in named.items():
            self.assertEqual(contract_check.duration(span), text)

    def test_a_window_the_check_cannot_read_stops_it(self) -> None:
        wider = changed("lib/publish/mqttlink.cpp", r"nowWall - kMaxPastS", "nowWall - 2 * kMaxPastS")
        with self.assertRaisesRegex(SystemExit, "isStale"):
            contract_check.hub_window(wider)
        named = changed("lib/publish/mqttlink.h", r"kMaxFutureS = [^;]+;", "kMaxFutureS = kDay;")
        with self.assertRaisesRegex(SystemExit, "kMaxFutureS"):
            contract_check.hub_window(named)


PAIRING = "lib/pairing/pairing.cpp"
WAITING = {
    "device_id": "hub-0123456789",
    "paired": False,
    "server_time": 1767225600,
    "server_time_synced": None,
    "last_boot": None,
    "claimed_by": None,
    "undo_until": None,
}
CLAIMED = {**WAITING, "paired": True, "last_boot": 12, "claimed_by": "a***@example.com", "undo_until": "2026-01-01T00:15:00Z"}


def changed(rel: str, pattern: str, new: str) -> dict[str, str]:
    """One firmware file with the one match of pattern replaced, for hub_limits to read in the file's place."""
    text, count = re.subn(pattern, new, (HERE.parent / rel).read_text())
    assert count == 1, (rel, pattern, count)
    return {rel: text}


def pairing_rule(hub: dict[str, object], field: str) -> dict[str, object]:
    return hub["calls"]["POST /api/v1/pairing"]["rules"][field]  # type: ignore[index, no-any-return]


class HubRulesComeFromTheFirmware(unittest.TestCase):
    def test_a_smaller_key_buffer_lowers_the_key_limit(self) -> None:
        cut = contract_check.hub_limits(changed("lib/jsonlite/jsonlite.cpp", r"char key\[\d+\];", "char key[16];"))
        self.assertGreater(contract_check.hub_limits()["key"], 15)  # type: ignore[operator]
        self.assertEqual(cut["key"], 15)

    def test_a_dash_dropped_from_the_code_rule_refuses_the_servers_codes(self) -> None:
        self.assertIsNone(contract_check.text_problem(pairing_rule(contract_check.hub_limits(), "code"), "ABCD-EFGH"))
        hub = contract_check.hub_limits(changed(PAIRING, r"\s*\|\|\s*c\[i\] == '-'", ""))
        self.assertIn("'-'", contract_check.text_problem(pairing_rule(hub, "code"), "ABCD-EFGH") or "")

    def test_the_id_rule_keeps_a_dash_off_the_front_and_follows_the_firmware(self) -> None:
        rule = pairing_rule(contract_check.hub_limits(), "device_id")
        self.assertIsNone(contract_check.text_problem(rule, "hub-0123456789"))
        self.assertIn("first", contract_check.text_problem(rule, "-hub0123456789") or "")
        digits = r"bool alnum = \(c >= 'a' && c <= 'z'\) \|\| \(c >= '0' && c <= '9'\);"
        hub = contract_check.hub_limits(changed("lib/identity/identity.cpp", digits, "bool alnum = (c >= 'a' && c <= 'z');"))
        self.assertIn("'0'", contract_check.text_problem(pairing_rule(hub, "device_id"), "hub-0123456789") or "")

    def test_a_string_kept_in_a_way_the_check_cannot_read_fails(self) -> None:
        copy = r"strncpy\(undoUntil, text, sizeof undoUntil - 1\);"
        same = contract_check.hub_limits(changed(PAIRING, copy, 'snprintf(undoUntil, sizeof undoUntil, "%s", text);'))
        self.assertEqual(same["fields"]["undo_until"], contract_check.hub_limits()["fields"]["undo_until"])  # type: ignore[index]
        hidden = contract_check.hub_limits(changed(PAIRING, copy, "memcpy(undoUntil, text, strlen(text) + 1);"))
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            count = contract_check.describe(hidden)
        self.assertEqual(count, 1, out.getvalue())
        self.assertIn("undo_until", out.getvalue())

    def test_a_status_one_function_refuses_is_refused_for_the_call(self) -> None:
        # poll() alone taking 202: the pooled statuses would read 200 or 202 though no new hub would ever pair
        source = (HERE.parent / PAIRING).read_text()
        poll = source.index("void PairingFsm::poll()")
        at = source.index("r.status == 200 && parse(", poll)
        hub = contract_check.hub_limits({PAIRING: source[:at] + "r.status == 202" + source[at + len("r.status == 200") :]})
        get = hub["calls"]["GET /api/v1/device"]  # type: ignore[index]
        self.assertEqual(get["ok"], [])  # type: ignore[index]
        self.assertEqual(get["by"]["poll"], [202])  # type: ignore[index]
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            count = contract_check.check_routes(hub, contract_check.server_routes())
        self.assertGreater(count, 0)
        self.assertIn("the server answers 200 and PairingFsm::poll takes only 202", out.getvalue())

    def test_the_transport_cap_must_read_as_it_does_now(self) -> None:
        own = changed("src/tls_transport.cpp", r"BoundedBody body\(out\.body, sizeof out\.body\);", "BoundedBody body(out.body, 256);")
        with self.assertRaisesRegex(SystemExit, "the transport's reply cap"):
            contract_check.hub_limits(own)
        sum_ = changed("lib/tlscheck/tlscheck.cpp", r"length > cap_ - 1 - length_", "length > cap_ - length_")
        with self.assertRaisesRegex(SystemExit, "BoundedBody"):
            contract_check.hub_limits(sum_)

    def test_a_limit_written_twice_stops_the_check(self) -> None:
        # a second copy of the line could hold a different cap, so one match is required, not at least one
        line = "BoundedBody body(out.body, sizeof out.body);"
        twice = changed("src/tls_transport.cpp", re.escape(line), line + "\n    " + line)
        with self.assertRaisesRegex(SystemExit, "the transport's reply cap"):
            contract_check.hub_limits(twice)

    def test_a_field_the_hub_uses_that_no_reply_carries_fails(self) -> None:
        hub = contract_check.hub_limits()
        uses = hub["calls"]["GET /api/v1/device"]["uses"]  # type: ignore[index]
        self.assertIn("server_time_synced", uses)
        whole = {"GET /api/v1/device": set(uses)}
        self.assertEqual(contract_check.missing_fields(hub, whole), 0)
        renamed = {"GET /api/v1/device": (set(uses) - {"server_time_synced"}) | {"time_synced"}}
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            count = contract_check.missing_fields(hub, renamed)
        self.assertEqual(count, 1, out.getvalue())
        self.assertIn("the hub uses server_time_synced from the reply, but no reply the server builds carries it", out.getvalue())

    def test_the_hubs_own_copy_of_a_field_limits_what_it_keeps(self) -> None:
        self.assertEqual(contract_check.hub_limits()["fields"]["claimed_by"], 79)  # type: ignore[index]
        small = changed("lib/pairing/pairing.h", r"char claimedBy_\[\d+\]", "char claimedBy_[40]")
        self.assertEqual(contract_check.hub_limits(small)["fields"]["claimed_by"], 39)  # type: ignore[index]

    def test_statuses_and_the_wait_come_from_the_firmware(self) -> None:
        hub = contract_check.hub_limits(changed(PAIRING, r"r\.status != \d+", "r.status != 299"))
        self.assertEqual(hub["calls"]["POST /api/v1/pairing"]["ok"], [299])  # type: ignore[index]
        hub = contract_check.hub_limits(changed(PAIRING, r"r\.retryAfterS < \d+", "r.retryAfterS < 100"))
        self.assertEqual(hub["calls"]["POST /api/v1/pairing"]["retry_after"]["high"], 99)  # type: ignore[index]


class RepliesAreHeldToTheHub(unittest.TestCase):
    def setUp(self) -> None:
        self.hub = contract_check.hub_limits()
        self.get = self.hub["calls"]["GET /api/v1/device"]  # type: ignore[index]

    def problems(self, doc: dict[str, object]) -> list[str]:
        body = json.dumps(doc, separators=(",", ":")).encode()
        return contract_check.reply_problems("reply", body, self.hub) + contract_check.field_problems("reply", doc, self.get, self.hub)

    def test_a_reply_that_fills_the_buffer_but_for_its_end_byte_passes_and_one_more_fails(self) -> None:
        # the buffer size is read here on its own, so a check that forgot the end byte would show
        found = re.search(r"char body\[(\d+)\]", (HERE.parent / "lib/pairing/pairing.h").read_text())
        assert found is not None
        buffer = int(found.group(1))
        doc = json.dumps(CLAIMED, separators=(",", ":")).encode()
        fits = b"{" + b" " * (buffer - 1 - len(doc)) + doc[1:]  # spaces a JSON reader skips
        self.assertEqual(len(fits), buffer - 1)
        self.assertEqual(contract_check.reply_problems("reply", fits, self.hub), [])
        over = contract_check.reply_problems("reply", b" " + fits, self.hub)
        self.assertEqual(over, [f"reply: {buffer} bytes, the hub reads at most {buffer - 1}"])

    def test_a_string_escape_fails(self) -> None:
        body = json.dumps({**WAITING, "note": 'a "b"'}, separators=(",", ":")).encode()
        self.assertIn(b'\\"', body)
        problems = contract_check.reply_problems("reply", body, self.hub)
        self.assertTrue(any("a string escape, which the hub refuses" in p for p in problems), problems)

    def test_a_string_at_the_readers_limit_passes_and_one_byte_more_fails(self) -> None:
        # a field the hub does not keep, so only the reader's own limit applies
        limit = self.hub["string"]
        at = json.dumps({**WAITING, "note": "x" * limit}, separators=(",", ":")).encode()  # type: ignore[operator]
        self.assertEqual(contract_check.reply_problems("reply", at, self.hub), [])
        over = json.dumps({**WAITING, "note": "x" * (limit + 1)}, separators=(",", ":")).encode()  # type: ignore[operator]
        self.assertEqual(
            contract_check.reply_problems("reply", over, self.hub),
            [f"reply: note: {limit + 1} bytes, the hub's reader refuses a string over {limit}"],  # type: ignore[operator]
        )

    def test_a_waiting_and_a_claimed_reply_pass(self) -> None:
        self.assertEqual(self.problems(WAITING), [])
        self.assertEqual(self.problems(CLAIMED), [])

    def test_a_field_the_hub_needs_must_be_there(self) -> None:
        for field in ("paired", "server_time"):
            self.assertIn(f"reply: no {field}, which the hub cannot do without", self.problems({k: v for k, v in WAITING.items() if k != field}))
        for field in ("claimed_by", "undo_until", "last_boot"):
            self.assertEqual(self.problems({k: v for k, v in WAITING.items() if k != field}), [])  # not while waiting
            self.assertIn(f"reply: no {field}, which the hub cannot do without", self.problems({k: v for k, v in CLAIMED.items() if k != field}))

    def test_a_field_in_a_kind_the_hub_skips_fails(self) -> None:
        self.assertTrue(self.problems({**WAITING, "server_time": "1767225600"}))
        self.assertTrue(self.problems({**WAITING, "paired": "false"}))
        self.assertTrue(self.problems({**CLAIMED, "claimed_by": 1}))

    def test_null_reads_as_absent_only_where_the_hub_can_do_without_the_field(self) -> None:
        self.assertEqual(self.problems({**CLAIMED, "last_boot": None, "server_time_synced": None}), [])
        self.assertTrue(self.problems({**CLAIMED, "claimed_by": None}))
        self.assertTrue(self.problems({**WAITING, "server_time": None}))

    def test_keys_are_held_to_the_readers_limits(self) -> None:
        longest = "k" * self.hub["key"]  # type: ignore[operator]
        self.assertEqual(self.problems({**WAITING, longest: 1}), [])
        for key in (longest + "k", "a.b", "a[0]", ""):
            self.assertTrue(self.problems({**WAITING, key: 1}), repr(key))
        twice = b'{"device_id":"hub-0123456789","paired":false,"paired":false,"server_time":1767225600}'
        self.assertTrue(contract_check.reply_problems("reply", twice, self.hub))

    def test_replies_are_written_by_alias_as_the_framework_writes_them(self) -> None:
        class Reply(BaseModel):
            claimed_by: str = Field(serialization_alias="claimant")

        for body in contract_check.encodings(Reply(claimed_by="a")):
            self.assertEqual(json.loads(body), {"claimant": "a"})
        for body in contract_check.encodings(Reply(claimed_by="a"), {"by_alias": False}):
            self.assertEqual(json.loads(body), {"claimed_by": "a"})


class RouteOptionsComeFromTheServer(unittest.TestCase):
    SOURCE = """
@router.get("/x", response_model_exclude_none=True, status_code=status.HTTP_202_ACCEPTED)
def x():
    return Thing()

@router.get("/y", response_class=PlainTextResponse)
def y():
    return Response(status_code=204)

@router.post("/z")
def z():
    if busy:
        raise HTTPException(status_code=429, headers={"Retry-After": "60"})
    return Thing()
"""

    def test_statuses_options_and_waits_are_read_from_a_route(self) -> None:
        tree = ast.parse(self.SOURCE)
        routes = {
            fn.name: contract_check.route(Path("routes.py"), tree, fn, fn.decorator_list[0])  # type: ignore[arg-type]
            for fn in tree.body
            if isinstance(fn, ast.FunctionDef)
        }
        self.assertEqual((routes["x"]["ok"], routes["x"]["options"], routes["x"]["problems"]), ([202], {"exclude_none": True}, []))
        self.assertEqual(routes["y"]["ok"], [204])  # a response returned whole keeps its own status
        self.assertEqual(routes["y"]["problems"], ["routes.py: y: the route sets response_class, which the check does not model"])
        self.assertEqual((routes["z"]["ok"], routes["z"]["retry_after"]), ([200], {429: ["60"]}))

    def test_the_hub_and_the_server_agree_on_every_call(self) -> None:
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            count = contract_check.check_routes(contract_check.hub_limits(), contract_check.server_routes())
        self.assertEqual(count, 0, out.getvalue())


class TheVectorsComeFromWledPy(unittest.TestCase):
    def test_the_generator_rebuilds_the_shared_vectors_byte_for_byte(self) -> None:
        # test_ddp holds the hub to this file, so it fails here when make_wled_vectors.py can no longer load wled.py
        # or when the file has fallen behind it
        self.assertEqual(make_wled_vectors.build().encode(), make_wled_vectors.OUT.read_bytes())


if __name__ == "__main__":
    unittest.main()
