"""Checks the contract between the hub and the server from both sides.

    python -m venv .venv && .venv/bin/pip install pydantic
    .venv/bin/python test/contract_check.py

1. test_publish compares the firmware's output with test/data/mqtt_golden.txt
   byte for byte. This script feeds the same lines to server/app/mqtt.py, so a
   change to either side that breaks the contract fails one of the two. The
   server's clock is pinned at the moment the golden lines were made (see
   GOLDEN_NOW), so the check gives the same answer on any date. The lines are
   checked again with the server's clock at each end of the hub's window
   (kMaxPastS and kMaxFutureS in lib/publish/mqttlink.h): a message the hub
   still sends must not be one the server refuses.
2. The hub's side of pairing is read from the firmware source: the calls it
   makes (src/tls_transport.cpp), the statuses it takes, the Retry-After it
   honours, the fields it reads and the JSON kinds it reads them in, the fields
   it cannot do without, how much of each string it keeps, its rules for the
   code, the device id and the secret and the limits of its JSON reader.
3. The server's side is read from its route code: the route each call
   reaches, the status it answers with, the Retry-After it sends with a 429 and
   the options that change how a reply is written. The replies are built by
   running the server's own route code with stand-ins for the database and the
   request. Worst cases are included: the longest email address the server
   accepts, the largest boot it stores, every clock status and 200 fresh
   identities. Each reply is written the way the web framework writes it and
   held to everything in 2.
4. The room light colours in server/app/integrations/wled.py are checked
   against test/data/wled_vectors.txt, the vectors test_ddp checks the hub with.

Only pydantic is needed: the server modules are read with ast and only the
functions and classes the replies use are run, so the database and web
packages do not have to be installed. When a pattern this script reads from
either side is no longer there, it stops and names it: update the script then.
"""

import ast
import json
import re
import sys
import types
from collections.abc import Iterator
from contextlib import contextmanager
from datetime import UTC, datetime, timedelta
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "server"))

import app.schemas as schemas  # noqa: E402
from app.mqtt import BIG, MAX_BYTES, MODELS, parse_topic  # noqa: E402

HUB = Path(__file__).resolve().parents[1]
SERVER = ROOT / "server" / "app"

DEVICE = "hub-a1b2c3d4e5f6"
# fresh identities built for the pairing reply. The id, the secret and the code are random, so many are built:
# every character the server can put in each then turns up (a hex digit is missed with odds below 1 in 10^50)
IDENTITIES = 200

# the golden messages were made with the hub's wall clock at 1767225600 (test_publish's wall.epoch), which is also
# their started_at. The server refuses a started_at more than 366 days before its own clock, so checked against
# the real clock the golden lines would be refused from 2 January 2027 on and the check would fail on every branch.
# They are checked with the server's clock pinned at the moment they were made instead: the real models and the
# real bounded_start still run, only the time they read is fixed. test_contract_check.py moves the clock to 2030
GOLDEN_NOW = datetime(2026, 1, 1, tzinfo=UTC)


@contextmanager
def server_clock_at(moment: datetime):  # type: ignore[no-untyped-def]
    """Pins the clock app.schemas reads for the length of the block. bounded_start calls datetime.now there, so
    replacing that one name pins the started_at window and nothing else."""
    real = schemas.datetime

    class Pinned(real):  # type: ignore[valid-type, misc]
        @classmethod
        def now(cls, tz=None):  # type: ignore[no-untyped-def, override]
            return moment.astimezone(tz) if tz is not None else moment.astimezone().replace(tzinfo=None)

    schemas.datetime = Pinned  # type: ignore[misc]
    try:
        yield
    finally:
        schemas.datetime = real  # type: ignore[misc]


def check_time_fields() -> int:
    """server_time must be in protocol.md and parsed by the hub. server_time_synced is tolerated as absent from the
    document until the server's builder adds it. Once the document carries it, its meaning must match the hub's:
    true means the server's clock is synchronised and is the authority, false means it is not yet and the hub must not
    correct its clock from it, absent or null counts as true."""
    failures = 0
    protocol = (ROOT / "docs" / "protocol.md").read_text()
    pairing = (Path(__file__).parents[1] / "lib" / "pairing" / "pairing.cpp").read_text()
    if "server_time" not in protocol:
        print("protocol.md does not name server_time")
        failures += 1
    if '"server_time"' not in pairing:
        print("the hub does not read server_time")
        failures += 1
    if "server_time_synced" in protocol:
        line = " ".join(l for l in protocol.splitlines() if "server_time_synced" in l).lower()
        if '"server_time_synced"' not in pairing:
            print("protocol.md names server_time_synced but the hub does not read it")
            failures += 1
        if "false" not in line or not any(w in line for w in ("synchronised", "synchronized", "not yet", "not set", "trust")):
            print("protocol.md's server_time_synced does not say what false means")
            failures += 1
        if "null" in line and "true" not in line:
            print("protocol.md's null reading must be treated as true by the hub")
            failures += 1
    else:
        print("server_time_synced: not in protocol.md yet (tolerated)")
    return failures


def load(path: Path, names: set[str], env: dict[str, object] | None = None) -> dict[str, object]:
    """Runs the named top-level definitions of a server module (and methods, as Class.method) without importing it.
    Absolute imports that fail (the web and database packages) are skipped: a definition that needs one fails
    loudly when it runs. Route decorators and annotations on functions are dropped, since they name the web
    framework and the request's dependencies. server_routes reads the decorators instead."""
    tree = ast.parse(path.read_text())
    ns: dict[str, object] = {"__name__": f"contract.{path.stem}"}
    ns.update(env or {})
    for node in tree.body:
        if isinstance(node, (ast.Import, ast.ImportFrom)) and not getattr(node, "level", 0):
            try:
                exec(compile(ast.Module([node], []), str(path), "exec"), ns)
            except ImportError:
                pass
    found: set[str] = set()

    def run(node: ast.stmt, name: str) -> None:
        if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef)):
            node.decorator_list = []
            node.returns = None
            for arg in [*node.args.posonlyargs, *node.args.args, *node.args.kwonlyargs]:
                arg.annotation = None
        exec(compile(ast.Module([node], []), str(path), "exec"), ns)
        found.add(name)

    for node in tree.body:
        if isinstance(node, (ast.FunctionDef, ast.ClassDef)) and node.name in names:
            run(node, node.name)
        elif isinstance(node, (ast.Assign, ast.AnnAssign)):
            targets = node.targets if isinstance(node, ast.Assign) else [node.target]
            for t in targets:
                if isinstance(t, ast.Name) and t.id in names:
                    run(node, t.id)
        if isinstance(node, ast.ClassDef):
            for item in node.body:
                key = f"{node.name}.{getattr(item, 'name', '')}"
                if isinstance(item, ast.FunctionDef) and key in names:
                    run(item, item.name)
                    ns[key] = ns.pop(item.name)
                    found.add(key)
    missing = names - found
    if missing:
        raise SystemExit(f"{path.name} no longer defines {', '.join(sorted(missing))}: update contract_check.py")
    return ns


# the hub's side, read from its C++ source


def uncommented(text: str) -> str:
    """The source with its comments taken out and quoted text kept, so no pattern matches inside a comment."""
    out = []
    i = 0
    while i < len(text):
        if text.startswith("//", i):
            end = text.find("\n", i)
            i = len(text) if end < 0 else end
        elif text.startswith("/*", i):
            end = text.find("*/", i + 2)
            i = len(text) if end < 0 else end + 2
            out.append(" ")
        elif text[i] in "\"'":
            j = i + 1
            while j < len(text) and text[j] != text[i]:
                j += 2 if text[j] == "\\" else 1
            out.append(text[i : j + 1])
            i = j + 1
        else:
            out.append(text[i])
            i += 1
    return "".join(out)


def closing(text: str, at: int) -> int:
    """The index just past the bracket that closes the one at text[at]. Quoted text is skipped."""
    opener = text[at]
    closer = {"(": ")", "{": "}", "[": "]"}[opener]
    depth = 0
    i = at
    while i < len(text):
        c = text[i]
        if c in "\"'":
            j = i + 1
            while j < len(text) and text[j] != c:
                j += 2 if text[j] == "\\" else 1
            i = j + 1
            continue
        if c == opener:
            depth += 1
        elif c == closer:
            depth -= 1
            if depth == 0:
                return i + 1
        i += 1
    raise SystemExit("the brackets in the firmware source do not balance: update contract_check.py")


def block(text: str, head: str, what: str) -> str:
    """The code inside the braces that follow the first match of head."""
    m = re.search(head, text)
    if m is None:
        raise SystemExit(f"{what} moved in the firmware source: update contract_check.py")
    start = text.index("{", m.end())
    return text[start + 1 : closing(text, start) - 1]


def found(pattern: str, text: str, what: str) -> re.Match[str]:
    m = re.search(pattern, text)
    if m is None:
        raise SystemExit(f"{what} moved in the firmware source: update contract_check.py")
    return m


def once(pattern: str, text: str, what: str) -> None:
    """Stops unless pattern is in text exactly once: a second copy could hold a different limit."""
    if len(re.findall(pattern, text)) != 1:
        raise SystemExit(f"{what} moved in the firmware source: update contract_check.py")


def guarded(code: str) -> list[tuple[str, str]]:
    """Every if statement in code, nested ones included, as its condition and the code it guards."""
    out = []
    for m in re.finditer(r"\bif\s*\(", code):
        end = closing(code, m.end() - 1)
        rest = code[end:]
        if rest.lstrip().startswith("{"):
            start = code.index("{", end)
            body = code[start + 1 : closing(code, start) - 1]
        else:
            body = rest[: rest.index(";") + 1]
        out.append((code[m.end() : end - 1], body))
    return out


def size_of(expr: str, arrays: dict[str, int]) -> int | None:
    """The value of a copy's size argument such as 'sizeof code - 1'. None when it is not that simple."""
    expr = re.sub(r"sizeof\s*\(?\s*(\w+)\s*\)?", lambda m: str(arrays.get(m.group(1), "?")), expr)
    m = re.fullmatch(r"\s*(\d+)\s*(?:([+-])\s*(\d+)\s*)?", expr)
    if m is None:
        return None
    n = int(m.group(1))
    if m.group(2):
        n += int(m.group(3)) if m.group(2) == "+" else -int(m.group(3))
    return n


def text_rule(code: str, var: str, what: str) -> dict[str, object]:
    """The characters a hub check lets through, read from comparisons of var with character literals: ranges
    (var >= 'a' && var <= 'z'), single characters (var == '-') and single characters it allows anywhere but first
    (var == '-' && i > 0)."""
    ranges = [list(r) for r in re.findall(rf"\(\s*{var}\s*>=\s*'(.)'\s*&&\s*{var}\s*<=\s*'(.)'\s*\)", code)]
    later = re.findall(rf"\(\s*{var}\s*==\s*'(.)'\s*&&\s*i\s*>\s*0\s*\)", code)
    anywhere = [c for c in re.findall(rf"{var}\s*==\s*'(.)'", code) if c not in later]
    if not ranges and not anywhere and not later:
        raise SystemExit(f"the hub's {what} rule moved in the firmware source: update contract_check.py")
    return {"ranges": ranges, "anywhere": "".join(anywhere), "not_first": "".join(later)}


def text_problem(rule: dict[str, object], value: str) -> str | None:
    """Why the hub would refuse value under rule. None when it takes it."""
    size = len(value.encode())
    if not rule["low"] <= size <= rule["high"]:  # type: ignore[operator]
        return f"{size} bytes, the hub takes {rule['low']} to {rule['high']}"
    for i, c in enumerate(value):
        ranges = rule["ranges"]  # type: ignore[assignment]
        if any(a <= c <= b for a, b in ranges) or c in rule["anywhere"] or (i > 0 and c in rule["not_first"]):  # type: ignore[operator, union-attr]
            continue
        return f"{c!r} first, which the hub refuses" if c in rule["not_first"] else f"{c!r}, which the hub refuses"  # type: ignore[operator]
    return None


def firmware(rel: str, sources: dict[str, str] | None) -> str:
    """A firmware file with its comments taken out. sources stands in for files (the tests change rules with it)."""
    text = (sources or {}).get(rel)
    return uncommented(text if text is not None else (HUB / rel).read_text())


def hub_limits(sources: dict[str, str] | None = None) -> dict[str, object]:
    """What the hub does with the pairing replies, read from its source so a change there is seen here."""
    pairing = firmware("lib/pairing/pairing.cpp", sources)
    header = firmware("lib/pairing/pairing.h", sources)
    jsonlite = firmware("lib/jsonlite/jsonlite.cpp", sources)
    identity = firmware("lib/identity/identity.cpp", sources)
    idlimits = {k: int(v) for k, v in re.findall(r"const size_t (\w+) = (\d+);", firmware("lib/identity/identity.h", sources))}
    transport = firmware("src/tls_transport.cpp", sources)

    # the JSON reader (lib/jsonlite) with the limits pairing.cpp gives it
    m = found(r"JsonLimits \w+\{(\d+), (\d+), (\d+), (\d+)\}", pairing, "the hub's reply limits")
    max_bytes, depth, max_string, max_array = map(int, m.groups())
    body = int(found(r"char body\[(\d+)\]", header, "the hub's reply buffer").group(1))
    # the transport reads a reply into that buffer and refuses a longer one whole: a cap of its own or a different
    # sum in BoundedBody would change what the hub takes, so both must still read as they do now
    once(r"\bBoundedBody body\(out\.body, sizeof out\.body\);", transport, "the transport's reply cap")
    tlscheck = firmware("lib/tlscheck/tlscheck.cpp", sources)
    once(r"\blength > cap_ - 1 - length_\b", tlscheck, "the reply buffer's bound in BoundedBody")
    found(r"n >= limits_\.maxString \|\| n \+ 1 >= cap", jsonlite, "the JSON reader's string limit")
    key = int(found(r"char key\[(\d+)\];", jsonlite, "the JSON reader's key buffer").group(1))
    found(r"string\(key, sizeof key\)", jsonlite, "the JSON reader's key copy")
    scratch = int(found(r"char scratch_\[(\d+)\];", jsonlite, "the JSON reader's string buffer").group(1))
    found(r"string\(scratch_, sizeof scratch_\)", jsonlite, "the JSON reader's string copy")
    refused = found(r'strpbrk\(key, "([^"]*)"\)', jsonlite, "the JSON reader's key characters").group(1)
    path_max = int(found(r"kPathMax = (\d+);", jsonlite, "the JSON reader's path limit").group(1))
    found(r"pathLen \+ add \+ 1 > kPathMax", jsonlite, "the JSON reader's path check")
    whole = int(found(r"kMaxWhole = (\d+)ull", jsonlite, "the JSON reader's number limit").group(1))
    places = int(found(r"\+\+places > (\d+)", jsonlite, "the JSON reader's decimal places").group(1))
    string_limit = min(max_string, scratch - 1)  # a string may fill its buffer but for the end byte

    # the fields the reply reader takes, each with the kinds it takes it in and how much of a string it keeps
    reply = block(pairing, r"struct IdentityReply\b", "the hub's pairing reply")
    arrays = {name: int(size) for name, size in re.findall(r"char (\w+)\[(\d+)\]", reply)}
    leaf = block(reply, r"bool leaf\(", "the hub's reply reader")
    reads: dict[str, dict[str, object]] = {}
    for m in re.finditer(r'strcmp\(path, "([^"]+)"\)\s*&&\s*kind == JsonKind::(\w+)\s*\)', leaf):
        start = leaf.index("{", m.end())
        code = leaf[start + 1 : closing(leaf, start) - 1]
        field = reads.setdefault(m.group(1), {"kinds": [], "members": [], "values": [], "keeps": None, "problem": None})
        field["kinds"].append(m.group(2))  # type: ignore[attr-defined]
        for member, value in re.findall(r"\b(\w+) = ([^;]+);", code):
            field["members"].append(member)  # type: ignore[attr-defined]
            if not re.fullmatch(r"\s*(true|false|-?\d+)\s*", value):
                field["values"].append(member)  # type: ignore[attr-defined]
        for copy, member, rest in re.findall(r"\b(strncpy|snprintf)\((\w+),([^;]*)\);", code):
            field["members"].append(member)  # type: ignore[attr-defined]
            field["values"].append(member)  # type: ignore[attr-defined]
            n = size_of(rest.split(",")[-1 if copy == "strncpy" else 0].rstrip(")"), arrays)
            room = arrays.get(member)
            if n is None or room is None:
                continue
            if copy == "strncpy" and n >= room:
                field["problem"] = f"strncpy may leave {member} with no end byte"
            elif copy == "snprintf" and n > room:
                field["problem"] = f"snprintf may write past the end of {member}"
            else:
                field["keeps"] = n if copy == "strncpy" else n - 1
        # any other copy into a member still fills the field, but how much it keeps is unknown: describe() fails it
        for member in re.findall(r"\b\w+\(\s*(\w+)\s*,", code):
            if member in arrays and member not in field["members"]:  # type: ignore[operator]
                field["members"].append(member)  # type: ignore[attr-defined]
                field["values"].append(member)  # type: ignore[attr-defined]
    if not reads:
        raise SystemExit("the hub's reply reader moved in the firmware source: update contract_check.py")
    for path in reads:
        if "." in path or "[" in path:
            raise SystemExit(f"the hub reads a nested field ({path}): update contract_check.py")
    by_member = {member: path for path, field in reads.items() for member in field["members"]}  # type: ignore[attr-defined]
    # the pairing state machine copies some fields into arrays of its own (pairing.h): the smaller copy is what
    # the hub keeps and shows
    own = {name: int(size) for name, size in re.findall(r"char (\w+_)\[(\d+)\]", header)}
    for dest, member, rest in re.findall(r"\bstrncpy\((\w+_),\s*\w+\.(\w+),([^;]*)\);", pairing):
        if member not in by_member or dest not in own:
            continue
        field = reads[by_member[member]]
        n = size_of(rest, own)
        if n is None or n >= own[dest]:
            field["problem"] = f"the copy into {dest} may leave it with no end byte"
        elif field["keeps"] is not None:
            field["keeps"] = min(field["keeps"], n)  # type: ignore[type-var]
    paired_path = "paired"  # the protocol's flag: the hub acts on a claim only when it is true
    if paired_path not in reads or not reads[paired_path]["values"]:
        raise SystemExit("the hub no longer reads paired: update contract_check.py")
    paired_member = reads[paired_path]["values"][0]  # type: ignore[index]

    def paths(code: str, var: str) -> set[str]:
        out = set()
        for member in re.findall(rf"\b{var}\.(\w+)", code):
            if member not in by_member:
                raise SystemExit(f"the hub uses {var}.{member}, which no field fills: update contract_check.py")
            out.add(by_member[member])
        return out

    # the calls: which function of the transport sends which method to which path
    api = {}
    for m in re.finditer(r"\bbool HttpsApi::(\w+)\(", transport):
        start = transport.index("{", m.end())
        call = re.search(r'\bcall\("(\w+)", "([^"]+)"', transport[start : closing(transport, start)])
        if call:
            api[m.group(1)] = f"{call.group(1)} {call.group(2)}"
    calls: dict[str, dict[str, object]] = {}
    for m in re.finditer(r"\b(?:void|bool) PairingFsm::(\w+)\(\)", pairing):
        start = pairing.index("{", m.end())
        code = pairing[start + 1 : closing(pairing, start) - 1]
        for sent in sorted(set(re.findall(r"\bhttp_\.(\w+)\(", code))):
            if sent not in api:
                raise SystemExit(f"the hub calls {sent}, which src/tls_transport.cpp does not send: update contract_check.py")
            entry = calls.setdefault(
                api[sent],
                {"ok": set(), "by": {}, "uses": set(), "needs": set(), "when_paired": set(), "guard": None, "retry_after": None, "rules": {}},
            )
            # each function that makes the call judges its statuses on its own: a status one of them refuses is
            # refused, so the statuses are kept per function and only those every function takes count
            took = entry["by"].setdefault(m.group(1), set())  # type: ignore[attr-defined]
            r = found(r"HttpReply (\w+)\{\}", code, f"PairingFsm::{m.group(1)}'s reply").group(1)
            p = re.search(r"IdentityReply (\w+);", code)
            if p is not None:
                entry["uses"].update(paths(code, p.group(1)))  # type: ignore[attr-defined]
            for status in re.findall(rf"\b{r}\.status != (\d+)\s*\|\|\s*!parse\(", code):
                took.add(int(status))
            for status in re.findall(rf"\b{r}\.status == (\d+)\s*&&\s*parse\(", code):
                took.add(int(status))
            for low, high in re.findall(rf"\b{r}\.status < (\d+)\s*\|\|\s*{r}\.status > (\d+)", code):
                took.update(range(int(low), int(high) + 1))
            for condition, then in guarded(code):
                wait = re.fullmatch(rf"\s*{r}\.status == (\d+)\s*", condition)
                if wait:
                    honour = re.search(rf"\b{r}\.retryAfterS > (\d+)\s*&&\s*{r}\.retryAfterS < (\d+)", then)
                    if honour:
                        low, high = int(honour.group(1)) + 1, int(honour.group(2)) - 1
                        entry["retry_after"] = {"status": int(wait.group(1)), "low": low, "high": high}
                if p is None:
                    continue
                entry["needs"].update(paths(condition, p.group(1)))  # type: ignore[attr-defined]
                if re.search(rf"\b{p.group(1)}\.{paired_member}\b", condition):
                    entry["guard"] = paired_path
                    entry["when_paired"].update(paths(then, p.group(1)))  # type: ignore[attr-defined]
                if "parse(" in condition:
                    entry["rules"].update(rules(condition, p.group(1), by_member, pairing, identity, idlimits))  # type: ignore[attr-defined]
    for name, entry in calls.items():
        for function, took in entry["by"].items():  # type: ignore[attr-defined]
            if not took:
                raise SystemExit(
                    f"the statuses PairingFsm::{function} takes from {name} moved in the firmware source: update contract_check.py"
                )
        entry["ok"] = set.intersection(*entry["by"].values())  # type: ignore[attr-defined]
        entry["by"] = {function: sorted(took) for function, took in sorted(entry["by"].items())}  # type: ignore[attr-defined]
        entry["when_paired"] = sorted(entry["when_paired"] - entry["needs"])  # type: ignore[operator]
        entry["needs"] = sorted(entry["needs"])  # type: ignore[arg-type]
        entry["uses"] = sorted(entry["uses"])  # type: ignore[arg-type]
        entry["ok"] = sorted(entry["ok"])  # type: ignore[arg-type]
    return {
        # the transport keeps sizeof body - 1 bytes and the end byte and refuses a longer body whole (src/tls_transport.cpp)
        "bytes": min(max_bytes, body - 1),
        "depth": depth,
        "string": string_limit,
        "array": max_array,
        "whole": whole,
        "places": places,
        "key": min(max_string, key - 1),
        "key_refused": refused,
        "path": path_max - 1,
        "fields": {
            path: min(string_limit, field["keeps"])  # type: ignore[type-var]
            for path, field in reads.items()
            if "String" in field["kinds"] and field["keeps"] is not None  # type: ignore[operator]
        },
        "reads": {path: {"kinds": field["kinds"], "problem": field["problem"]} for path, field in reads.items()},
        "calls": calls,
    }


def rules(
    condition: str, p: str, by_member: dict[str, str], pairing: str, identity: str, idlimits: dict[str, int]
) -> dict[str, dict[str, object]]:
    """The rules the hub holds a pairing reply's fields to before it keeps the identity, read from the condition
    that refuses the reply and from the checks that condition calls."""
    out: dict[str, dict[str, object]] = {}
    for check, member in re.findall(rf"!(\w+)\(\s*{p}\.(\w+)\s*\)", condition):
        var = found(rf"\bbool {check}\(const char \*(\w+)\)", pairing, f"the hub's {check}").group(1)
        code = block(pairing, rf"\bbool {check}\(const char \*\w+\)", f"the hub's {check}")
        low, high = found(r"\bn < (\d+) \|\| n > (\d+)", code, f"the hub's {check} length").groups()
        out[by_member[member]] = {"low": int(low), "high": int(high), **text_rule(code, rf"{var}\[i\]", check)}
    for member, low, high in re.findall(rf"\b{p}\.(\w+) < (\d+)\s*\|\|\s*{p}\.\1 > (\d+)", condition):
        out[by_member[member]] = {"number": True, "low": int(low), "high": int(high)}
    for name, args in re.findall(r"\b\w+_\.(\w+)\(([^()]*)\)", condition):
        given = [re.fullmatch(rf"\s*{p}\.(\w+)\s*", a) for a in args.split(",")]
        signature = re.search(rf"\bbool \w+::{name}\(([^)]*)\)", identity)
        if signature is None or not any(given):
            continue
        params = [re.search(r"(\w+)\s*$", q).group(1) for q in signature.group(1).split(",")]  # type: ignore[union-attr]
        refusal = guarded(block(identity, rf"\bbool \w+::{name}\(", f"the hub's {name}"))[0][0]
        for arg, param in zip(given, params, strict=False):
            if arg is None:
                continue
            path = by_member[arg.group(1)]
            text = re.search(rf"\bprintable\({param},\s*(\d+),\s*idlimits::(\w+)\)", refusal)
            other = re.search(rf"\b(\w+)\({param}\)", refusal)
            if text:
                inner = block(identity, r"\bbool printable\(", "the hub's printable")
                low, high = found(
                    r"\(unsigned char\)s\[i\] < (0x[0-9A-Fa-f]+|\d+) \|\| \(unsigned char\)s\[i\] > (0x[0-9A-Fa-f]+|\d+)",
                    inner,
                    "the hub's printable characters",
                ).groups()
                out[path] = {
                    "low": int(text.group(1)),
                    "high": idlimits[text.group(2)],
                    "ranges": [[chr(int(low, 0)), chr(int(high, 0))]],
                    "anywhere": "",
                    "not_first": "",
                }
            elif other:
                check = other.group(1)
                inner = block(identity, rf"\bbool {check}\(const char \*\w+\)", f"the hub's {check}")
                low, limit = found(r"\bn < (\d+) \|\| n > idlimits::(\w+)", inner, f"the hub's {check} length").groups()
                char = found(r"\bchar (\w+) = \w+\[i\];", inner, f"the hub's {check} characters").group(1)
                out[path] = {"low": int(low), "high": idlimits[limit], **text_rule(inner, rf"\b{char}", check)}
            else:
                raise SystemExit(f"the hub's rule for {path} moved in the firmware source: update contract_check.py")
    return out


# the server's side, read from its route code

HTTP_METHODS = {"get", "post", "put", "patch", "delete"}
# route options that only describe the API: none changes a reply's bytes or its status
DESCRIPTIVE = {
    "tags", "summary", "description", "response_description", "responses", "deprecated", "operation_id",
    "include_in_schema", "name", "openapi_extra", "dependencies", "callbacks", "generate_unique_id_function",
}
# route options that change how fastapi writes a reply, with the pydantic option each one sets
SERIALISING = {
    "response_model_by_alias": "by_alias",
    "response_model_exclude_none": "exclude_none",
    "response_model_exclude_unset": "exclude_unset",
    "response_model_exclude_defaults": "exclude_defaults",
}


def status_number(node: ast.expr | None) -> int | None:
    """201 from 201 or from status.HTTP_201_CREATED. None when it is neither."""
    if isinstance(node, ast.Constant) and isinstance(node.value, int):
        return node.value
    name = node.attr if isinstance(node, ast.Attribute) else node.id if isinstance(node, ast.Name) else ""
    m = re.fullmatch(r"HTTP_(\d{3})_\w+", name)
    return int(m.group(1)) if m else None


def own_nodes(fn: ast.AST) -> Iterator[ast.AST]:
    """Every node in a function's own body: functions and classes defined inside it are left out."""
    stack = list(ast.iter_child_nodes(fn))
    while stack:
        node = stack.pop()
        yield node
        if not isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef, ast.Lambda, ast.ClassDef)):
            stack.extend(ast.iter_child_nodes(node))


def helper_keys(module: Path, tree: ast.Module, call: ast.expr) -> set[str] | None:
    """The keys of the dict a helper returns, for **helper(...) in a route decorator (access() in app/auth.py).
    None when the helper cannot be found."""
    if not (isinstance(call, ast.Call) and isinstance(call.func, ast.Name)):
        return None
    for node in tree.body:
        if isinstance(node, ast.ImportFrom) and node.level and any(a.name == call.func.id for a in node.names):
            base = module.parent
            for _ in range(node.level - 1):
                base = base.parent
            source = base.joinpath(*(node.module or "").split(".")).with_suffix(".py")
            if not source.exists():
                return None
            for fn in ast.parse(source.read_text()).body:
                if isinstance(fn, ast.FunctionDef) and fn.name == call.func.id:
                    return {
                        key.value
                        for d in ast.walk(fn)
                        if isinstance(d, ast.Dict)
                        for key in d.keys
                        if isinstance(key, ast.Constant) and isinstance(key.value, str)
                    }
    return None


def route(module: Path, tree: ast.Module, fn: ast.FunctionDef | ast.AsyncFunctionDef, decorator: ast.Call) -> dict[str, object]:
    """What one route does: the statuses it answers with when it succeeds, the Retry-After values it sends with
    each status it refuses with, the options that change how fastapi writes its reply and what the check cannot
    model."""
    where = f"{module.name}: {fn.name}"
    problems: list[str] = []
    status = 200  # what fastapi answers with when a route names no status
    options: dict[str, bool] = {}
    for keyword in decorator.keywords:
        keys = {keyword.arg} if keyword.arg else helper_keys(module, tree, keyword.value)
        if keys is None:
            problems.append(f"{where}: the check cannot see which options the route's ** sets")
            continue
        for key in keys:
            if key == "status_code" and keyword.arg:
                number = status_number(keyword.value)
                if number is None:
                    problems.append(f"{where}: the check cannot read the route's status_code")
                else:
                    status = number
            elif key in SERIALISING and isinstance(keyword.value, ast.Constant) and isinstance(keyword.value.value, bool):
                options[SERIALISING[key]] = keyword.value.value
            elif key not in DESCRIPTIVE:
                problems.append(f"{where}: the route sets {key}, which the check does not model")
    ok: set[int] = set()
    writes_model = False
    for node in own_nodes(fn):
        if not isinstance(node, ast.Return):
            continue
        value = node.value
        if isinstance(value, ast.Call) and isinstance(value.func, ast.Name) and value.func.id.endswith("Response"):
            given = next((k.value for k in value.keywords if k.arg == "status_code"), None)
            number = 200 if given is None else status_number(given)
            if number is None:
                problems.append(f"{where}: the check cannot read a status the route returns")
            else:
                ok.add(number)  # a response returned whole keeps its own status, whatever the decorator says
        else:
            writes_model = True
    if writes_model or not ok:
        ok.add(status)
    retry: dict[int, list[object]] = {}
    for node in own_nodes(fn):
        if not (isinstance(node, ast.Call) and isinstance(node.func, ast.Name) and node.func.id == "HTTPException"):
            continue
        given = next((k.value for k in node.keywords if k.arg == "status_code"), node.args[0] if node.args else None)
        headers = next((k.value for k in node.keywords if k.arg == "headers"), None)
        if not isinstance(headers, ast.Dict):
            continue
        number = status_number(given)
        for name, value in zip(headers.keys, headers.values, strict=True):
            if isinstance(name, ast.Constant) and str(name.value).lower() == "retry-after":
                if number is None:
                    problems.append(f"{where}: the check cannot read the status of an answer that carries Retry-After")
                else:
                    retry.setdefault(number, []).append(value.value if isinstance(value, ast.Constant) else None)
    return {"function": fn.name, "ok": sorted(ok), "retry_after": retry, "options": options, "problems": problems}


def server_routes() -> dict[str, dict[str, object]]:
    """Every route the server mounts, keyed "METHOD /path". Each carries what the check cannot model about it, its
    router and the app, so only the routes the hub calls are held to that."""
    shared: list[str] = []
    main = ast.parse((SERVER / "main.py").read_text())
    mounted: dict[str, tuple[str, list[str]]] = {}
    for node in ast.walk(main):
        if not (isinstance(node, ast.Call) and isinstance(node.func, (ast.Attribute, ast.Name))):
            continue
        called = node.func.attr if isinstance(node.func, ast.Attribute) else node.func.id
        if called == "FastAPI":
            for keyword in node.keywords:
                if keyword.arg is None or keyword.arg == "default_response_class":
                    shared.append("main.py: the app sets how replies are written in a way the check does not model")
        elif called == "include_router":
            target = node.args[0] if node.args else None
            if not (isinstance(target, ast.Attribute) and isinstance(target.value, ast.Name)):
                shared.append("main.py: a router is mounted in a way the check cannot follow")
                continue
            prefix, notes = "", []
            for keyword in node.keywords:
                if keyword.arg == "prefix" and isinstance(keyword.value, ast.Constant):
                    prefix = keyword.value.value
                elif keyword.arg not in DESCRIPTIVE:
                    notes.append(f"main.py: {target.value.id}.router is mounted with {keyword.arg}, which the check does not model")
            mounted[target.value.id] = (prefix, notes)
    routes: dict[str, dict[str, object]] = {}
    for module in sorted((SERVER / "routers").glob("*.py")):
        if module.stem not in mounted:
            continue
        outer, notes = mounted[module.stem]
        tree = ast.parse(module.read_text())
        prefix = ""
        for node in tree.body:
            if isinstance(node, ast.Assign) and isinstance(node.value, ast.Call) and getattr(node.value.func, "id", "") == "APIRouter":
                for keyword in node.value.keywords:
                    if keyword.arg == "prefix" and isinstance(keyword.value, ast.Constant):
                        prefix = keyword.value.value
                    elif keyword.arg not in DESCRIPTIVE:
                        notes = [*notes, f"{module.name}: the router sets {keyword.arg}, which the check does not model"]
        for fn in tree.body:
            if not isinstance(fn, (ast.FunctionDef, ast.AsyncFunctionDef)):
                continue
            for decorator in fn.decorator_list:
                if (
                    isinstance(decorator, ast.Call)
                    and isinstance(decorator.func, ast.Attribute)
                    and decorator.func.attr in HTTP_METHODS
                    and decorator.args
                    and isinstance(decorator.args[0], ast.Constant)
                ):
                    found_route = route(module, tree, fn, decorator)
                    found_route["problems"] = [*shared, *notes, *found_route["problems"]]  # type: ignore[misc]
                    routes[f"{decorator.func.attr.upper()} {outer}{prefix}{decorator.args[0].value}"] = {"module": module, **found_route}
    return routes


def span(numbers: list[int]) -> str:
    if len(numbers) > 2 and numbers == list(range(numbers[0], numbers[-1] + 1)):
        return f"{numbers[0]} to {numbers[-1]}"
    return " or ".join(map(str, numbers))


def check_routes(hub: dict[str, object], routes: dict[str, dict[str, object]]) -> int:
    """Each call the hub makes reaches a route that answers with a status the hub takes. Every Retry-After the route
    sends with the status the hub waits on is one it honours."""
    failures = 0
    for call, expect in hub["calls"].items():  # type: ignore[attr-defined]
        found_route = routes.get(call)
        problems: list[str] = []
        if found_route is None:
            problems.append(f"{call}: the hub calls it but the server has no such route")
        else:
            problems += found_route["problems"]  # type: ignore[arg-type]
            for status in found_route["ok"]:  # type: ignore[attr-defined]
                for function, took in expect["by"].items():  # type: ignore[attr-defined]
                    if status not in took:
                        problems.append(
                            f"{call}: the server answers {status} and PairingFsm::{function} takes only {span(took)}"
                        )
            wait = expect["retry_after"]
            if wait:
                for value in found_route["retry_after"].get(wait["status"], []):  # type: ignore[attr-defined]
                    seconds = str(value)
                    if not re.fullmatch(r"\d+", seconds) or not wait["low"] <= int(seconds) <= wait["high"]:
                        problems.append(
                            f"{call}: a {wait['status']} carries Retry-After {value}, the hub waits out"
                            f" {wait['low']} to {wait['high']} seconds"
                        )
        for p in problems:
            print(p)
        failures += len(problems)
        if not problems:
            assert found_route is not None
            honours = f", a {expect['retry_after']['status']} with Retry-After the hub honours" if expect["retry_after"] else ""
            print(f"{call}: {found_route['function']} answers {span(found_route['ok'])}{honours}")
    return failures


class FakeConn:
    """Answers the pairing queries the way an empty database would."""

    def __init__(self, row: dict[str, object] | None = None) -> None:
        self.row = row

    def execute(self, sql: str, params: object = None) -> "FakeConn":
        self.sql = sql
        return self

    def fetchone(self) -> dict[str, object] | None:
        if "count(*)" in self.sql:
            return {"n": 0}
        if "known_addresses" in self.sql:
            return None
        return self.row

    @contextmanager
    def transaction(self):  # type: ignore[no-untyped-def]
        yield self


class FakePool:
    def __init__(self, row: dict[str, object] | None = None) -> None:
        self.conn = FakeConn(row)

    @contextmanager
    def connection(self):  # type: ignore[no-untyped-def]
        yield self.conn


def server_replies(routes: dict[str, dict[str, object]] | None = None) -> list[tuple[str, object]]:
    """The replies the hub parses, built by the server's own route code and named after the call. The claims use the
    worst cases the server's own sign-up check accepts, one sample per way an address can be hard for the hub. Each
    status reply is built with every clock status the server reports and with and without a boot on record."""
    routes = server_routes() if routes is None else routes
    start = routes.get("POST /api/v1/pairing")
    status = routes.get("GET /api/v1/device")
    if start is None or status is None or start["module"] != status["module"]:
        raise SystemExit("the server's pairing routes moved: update contract_check.py")
    clock = load(SERVER / "clock.py", {"server_time"})
    security = load(
        SERVER / "security.py",
        {
            "DEVICE_SECRET_PREFIX", "PAIRING_ALPHABET", "PAIRING_LENGTH", "EMAIL_RE", "new_token", "token_digest",
            "new_pairing_code", "display_code", "code_digest", "valid_email", "normalise_email", "broker_password",
        },
    )
    accounts = load(
        SERVER / "accounts.py",
        {
            "PAIRING_MINUTES", "UNDO_MINUTES", "PAIRING_LOCK", "PER_ADDRESS_PENDING", "MAX_PENDING_PAIRINGS",
            "RESERVED_FOR_KNOWN", "AddressFull", "TooManyPending", "AccountStore.start_pairing",
            "AccountStore.claimant",
        },
        {"new_pairing_code": security["new_pairing_code"], "code_digest": security["code_digest"]},
    )
    synced: list[bool | None] = [None]
    devices = load(
        start["module"],  # type: ignore[arg-type]
        {"PairingStart", "DeviceStatus", "START_IP_LIMIT", "START_WINDOW", start["function"], status["function"], "broker_of"},  # type: ignore[arg-type]
        {
            **{k: v for k, v in security.items() if k.isupper() or callable(v)},
            "server_time": clock["server_time"],
            "sync_status": lambda mode: synced[0],
            "client_ip": lambda request: "192.0.2.1",
            "PAIRING_MINUTES": accounts["PAIRING_MINUTES"],
            "AddressFull": accounts["AddressFull"],
            "TooManyPending": accounts["TooManyPending"],
        },
    )
    valid = security["valid_email"]
    normalise = security["normalise_email"]
    emails = {
        "the longest domain": "a@" + "b" * 248 + ".com",
        "a quote first": '"x"@example.com',
        "a backslash first": "\\x@example.com",
        "a quote in the domain": 'a@ex"ample.com',
        "a control character in the domain": "a@ex\x01ample.com",
        "a DEL in the domain": "a@ex\x7fample.com",
        "a multi-byte domain": "a@" + "\u00e9" * 120 + ".com",
    }

    def store(row: dict[str, object] | None, boot: int | None) -> object:
        fake = types.SimpleNamespace(_pool=FakePool(row), _secret="contract-check")
        fake.start_pairing = types.MethodType(accounts["AccountStore.start_pairing"], fake)  # type: ignore[arg-type]
        fake.claimant = types.MethodType(accounts["AccountStore.claimant"], fake)  # type: ignore[arg-type]
        fake.last_boot = lambda device_id: boot  # none on record yet or the largest boot the MQTT model accepts
        fake.broker_ready = lambda device_id: True
        return fake

    limiter = types.SimpleNamespace(hit=lambda key, limit, window: True)
    request = types.SimpleNamespace(
        headers={}, app=types.SimpleNamespace(state=types.SimpleNamespace(settings=types.SimpleNamespace(clock_sync="auto")))
    )
    replies: list[tuple[str, object]] = []
    for _ in range(IDENTITIES):
        replies.append(("POST /api/v1/pairing", devices[start["function"]](request, store(None, None), limiter)))  # type: ignore[index, operator]
    unowned = types.SimpleNamespace(id="hub-0123456789", owner_id=None, name="New hub")
    owned = types.SimpleNamespace(id="hub-0123456789", owner_id=1, name="Hub")
    for state in (True, False, None):
        synced[0] = state
        for boot in (None, BIG - 1):
            reply = devices[status["function"]](unowned, request, store(None, boot))  # type: ignore[index, operator]
            replies.append(("GET /api/v1/device (waiting)", reply))
            for what, email in emails.items():
                email = normalise(email)  # type: ignore[operator]
                if not valid(email):  # type: ignore[operator]
                    raise SystemExit(f"the sign-up check no longer accepts {what}: pick a new worst case")
                row = {"email": email, "paired_at": datetime(2026, 12, 21, 23, 59, 59, 999999, tzinfo=UTC)}
                reply = devices[status["function"]](owned, request, store(row, boot))  # type: ignore[index, operator]
                replies.append((f"GET /api/v1/device (claimed, {what})", reply))
    return replies


def encodings(model: object, options: dict[str, bool] | None = None) -> list[bytes]:
    """The reply as fastapi writes it: by alias unless the route turns that off, with the route's exclude options.
    Written two ways, by pydantic (fastapi's fast path) and as model_dump through a compact json.dumps with no ASCII
    escaping (its other path), so a change of serialiser on the server cannot slip past."""
    settings = {"by_alias": True, **(options or {})}
    direct = model.model_dump_json(**settings).encode()  # type: ignore[attr-defined]
    framework = json.dumps(model.model_dump(mode="json", **settings), ensure_ascii=False, separators=(",", ":"))  # type: ignore[attr-defined]
    return [direct, framework.encode()]


def reply_problems(name: str, body: bytes, limits: dict[str, object]) -> list[str]:
    """Every way the hub's JSON reader would refuse this reply or a string it keeps would be cut."""
    problems = []
    if len(body) > limits["bytes"]:  # type: ignore[operator]
        problems.append(f"{len(body)} bytes, the hub reads at most {limits['bytes']}")
    if b"\\" in body:
        problems.append("a string escape, which the hub refuses: " + body.decode(errors="replace"))
    numbers: list[str] = []

    def number(token: str) -> float:
        numbers.append(token)
        return float(token)

    repeated: list[str] = []

    def members(pairs: list[tuple[str, object]]) -> dict[str, object]:
        keys = [key for key, _ in pairs]
        repeated.extend(sorted({key for key in keys if keys.count(key) > 1}))
        return dict(pairs)

    doc = json.loads(body, parse_int=number, parse_float=number, object_pairs_hook=members)
    for key in repeated:
        problems.append(f"the key {key} appears twice in one object, which JSON readers take either way")
    for token in numbers:
        whole, _, fraction = token.lstrip("-").partition(".")
        if "e" in token.lower():
            problems.append(f"{token}: the hub refuses exponents")
        elif int(whole) > limits["whole"] or len(fraction) > limits["places"]:  # type: ignore[operator]
            problems.append(f"{token}: outside the numbers the hub reads")

    def walk(value: object, path: str, level: int) -> None:
        if level > limits["depth"]:  # type: ignore[operator]
            problems.append(f"{path}: nested deeper than the hub reads")
        if isinstance(value, dict):
            for key, item in value.items():
                size = len(key.encode())
                if size == 0:
                    problems.append(f"{path or 'the reply'}: an empty key, which names no field")
                if size > limits["key"]:  # type: ignore[operator]
                    problems.append(f"the key {key} is {size} bytes, the hub reads keys of at most {limits['key']}")
                refused = "".join(sorted(set(key) & set(limits["key_refused"])))  # type: ignore[arg-type]
                if refused:
                    problems.append(f"the key {key} holds {refused}, which the hub refuses in a key")
                child = f"{path}.{key}" if path else key
                if len(child.encode()) > limits["path"]:  # type: ignore[operator]
                    problems.append(f"the path {child} is {len(child.encode())} bytes, the hub reads paths of at most {limits['path']}")
                walk(item, child, level + 1)
        elif isinstance(value, list):
            if len(value) > limits["array"]:  # type: ignore[operator]
                problems.append(f"{path}: more items than the hub reads")
            for i, item in enumerate(value):
                child = f"{path}[{i}]"
                if len(child.encode()) > limits["path"]:  # type: ignore[operator]
                    problems.append(f"the path {child} is {len(child.encode())} bytes, the hub reads paths of at most {limits['path']}")
                walk(item, child, level + 1)
        elif isinstance(value, str):
            size = len(value.encode())
            keeps = limits["fields"].get(path)  # type: ignore[attr-defined]
            if size > limits["string"]:  # type: ignore[operator]
                problems.append(f"{path}: {size} bytes, the hub's reader refuses a string over {limits['string']}")
            elif keeps is not None and size > keeps:
                problems.append(f"{path}: {size} bytes, the hub keeps at most {keeps}")

    walk(doc, "", 0)
    return [f"{name}: {p}" for p in problems]


def kind_of(value: object) -> str:
    """The JsonKind the hub's reader gives a value. An object or an array never reaches the hub as one field."""
    if isinstance(value, bool):
        return "Bool"
    if isinstance(value, (int, float)):
        return "Number"
    if isinstance(value, str):
        return "String"
    if value is None:
        return "Null"
    return "Object" if isinstance(value, dict) else "Array"


def field_problems(name: str, doc: object, expect: dict[str, object], limits: dict[str, object]) -> list[str]:
    """The fields the hub cannot do without, the kinds it reads each field in and its rules for them."""
    if not isinstance(doc, dict):
        return [f"{name}: the reply is not a JSON object"]
    needs = set(expect["needs"])  # type: ignore[call-overload]
    if expect["guard"] and doc.get(expect["guard"]) is True:  # type: ignore[call-overload]
        needs |= set(expect["when_paired"])  # type: ignore[call-overload]
    problems = [f"{name}: no {path}, which the hub cannot do without" for path in sorted(needs - doc.keys())]
    for path, field in limits["reads"].items():  # type: ignore[attr-defined]
        if path not in doc:
            continue
        kind = kind_of(doc[path])
        # a null in a field the hub does not read as null leaves the field as if it were absent: fine for a field
        # it can do without (server_time_synced, claimed_by while waiting), a failure for one it needs
        if kind in field["kinds"] or (kind == "Null" and path not in needs):
            continue
        problems.append(f"{name}: {path} is {kind}, which the hub skips: it reads {path} only as {' or '.join(field['kinds'])}")
    for path, rule in expect["rules"].items():  # type: ignore[attr-defined]
        value = doc.get(path)
        if rule.get("number"):
            if kind_of(value) == "Number" and not rule["low"] <= value <= rule["high"]:
                problems.append(f"{name}: {path} {value} is outside the {rule['low']} to {rule['high']} the hub takes")
        elif isinstance(value, str):
            why = text_problem(rule, value)
            if why:
                problems.append(f"{name}: {path}: {why}")
    return problems


def describe(hub: dict[str, object]) -> int:
    """Prints what was read from the firmware, so a reader of the log sees the limits each reply was held to.
    Returns the failures: a string field the hub keeps in a way the check cannot read is one."""
    failures = 0
    keeps = ", ".join(f"{path} {n}" for path, n in sorted(hub["fields"].items()))  # type: ignore[attr-defined]
    print(f"hub reads: {', '.join(sorted(hub['reads']))}")  # type: ignore[arg-type]
    print(f"hub keeps at most these bytes of each string: {keeps}")
    print(
        f"hub reader: {hub['bytes']} bytes in all. Keys of at most {hub['key']} bytes with none of {hub['key_refused']}."
        f" Paths of at most {hub['path']} bytes. Strings of at most {hub['string']} bytes. Depth {hub['depth']}"
    )
    for call, expect in hub["calls"].items():  # type: ignore[attr-defined]
        then = f". When {expect['guard']} is true also {', '.join(expect['when_paired'])}" if expect["guard"] else ""
        takes = span(expect["ok"]) or "no status every function making it takes (" + "; ".join(
            f"{function} takes {span(took)}" for function, took in expect["by"].items()
        ) + ")"
        print(f"hub calls {call}: takes {takes}. Needs {', '.join(expect['needs']) or 'no field'}{then}")
    for path, field in hub["reads"].items():  # type: ignore[attr-defined]
        if field["problem"]:
            print(f"hub: {path}: {field['problem']}")
            failures += 1
        elif "String" in field["kinds"] and path not in hub["fields"]:  # type: ignore[operator]
            print(f"hub: {path} is read as a string, but the check cannot tell how much of it the hub keeps")
            failures += 1
    return failures


def missing_fields(hub: dict[str, object], sent: dict[str, set[str]]) -> int:
    """Every field the hub uses from a call's reply must reach at least one reply the server builds for it. One that
    never does was dropped or renamed on the server's side (an exclude, a serializer, an alias or a new name), so the
    hub never gets it, even one it could do without. sent holds the keys seen in the replies of each call."""
    failures = 0
    for call, expect in sorted(hub["calls"].items()):  # type: ignore[attr-defined]
        if call not in sent:
            continue
        for path in sorted(set(expect["uses"]) - sent[call]):
            print(f"{call}: the hub uses {path} from the reply, but no reply the server builds carries it")
            failures += 1
    return failures


def check_replies() -> int:
    hub = hub_limits()
    routes = server_routes()
    failures = describe(hub) + check_routes(hub, routes)
    groups: dict[str, list[object]] = {}
    sent: dict[str, set[str]] = {}
    for name, model in server_replies(routes):
        groups.setdefault(name, []).append(model)
    for name, models in groups.items():
        call = " ".join(name.split()[:2])
        expect = hub["calls"].get(call)  # type: ignore[attr-defined]
        if expect is None:
            print(f"{name}: the hub does not make this call")
            failures += 1
            continue
        problems: set[str] = set()
        size = 0
        for model in models:
            for body in encodings(model, routes[call]["options"]):  # type: ignore[arg-type]
                size = max(size, len(body))
                problems.update(reply_problems(name, body, hub))
                doc = json.loads(body)
                problems.update(field_problems(name, doc, expect, hub))
                if isinstance(doc, dict):
                    sent.setdefault(call, set()).update(doc.keys())
        shown = sorted(problems)
        for p in shown[:8]:
            print(p)
        if len(shown) > 8:
            print(f"{name}: {len(shown) - 8} more like these")
        failures += len(shown)
        if not shown:
            print(f"{name}: {len(models)} replies of at most {size} bytes, within the hub's limits")
    failures += missing_fields(hub, sent)
    return failures


def check_wled_vectors() -> int:
    wled = load(SERVER / "integrations" / "wled.py", {"note_to_hue", "state_for_note", "_hue_to_rgb"})
    failures = 0
    rows = 0
    for line in (Path(__file__).parent / "data" / "wled_vectors.txt").read_text().splitlines():
        if line.startswith("#") or not line.strip():
            continue
        kind, *values = line.split("\t")
        numbers = list(map(int, values))
        if kind == "pitch":
            got = list(wled["state_for_note"](numbers[0], 64)["seg"][0]["col"][0])  # type: ignore[operator, index]
            want = numbers[1:]
        else:
            got = [wled["state_for_note"](60, numbers[0])["bri"]]  # type: ignore[operator, index]
            want = numbers[1:]
        rows += 1
        if got != want:
            print(f"wled.py: {kind} {numbers[0]} gives {got}, the shared vectors say {want}")
            failures += 1
    if failures == 0:
        print(f"wled.py: {rows} colour and brightness vectors agree with the hub's")
    return failures


def whole_number(expr: str, what: str) -> int:
    """The value of a firmware constant written as a product of whole numbers, such as 366LL * 86400."""
    value = 1
    for factor in expr.split("*"):
        m = re.fullmatch(r"\s*(0|[1-9]\d*)(?:[uU]?[lL]{0,2}|[lL]{1,2}[uU])\s*", factor)
        if m is None:
            raise SystemExit(f"{what} is no longer a product of whole numbers: update contract_check.py")
        value *= int(m.group(1))
    return value


def duration(span: timedelta) -> str:
    seconds = int(span.total_seconds())
    units = (("day", 86400), ("hour", 3600), ("minute", 60), ("second", 1))
    unit, size = next((unit, size) for unit, size in units if seconds % size == 0)
    return f"{seconds // size} {unit}{'' if seconds == size else 's'}"


def hub_window(sources: dict[str, str] | None = None) -> tuple[timedelta, timedelta]:
    """How long before and after the hub's clock a message may have started and still be sent: kMaxPastS and
    kMaxFutureS in lib/publish/mqttlink.h. MqttLink::isStale holds a message back only once its start is further out
    than these, so a start exactly at either end is still sent. A held message waits at the front of the queue until
    the believed time changes back or a person runs `queue clear-stale`. sources stands in for files, as in
    hub_limits."""
    header = firmware("lib/publish/mqttlink.h", sources)
    window = []
    for name in ("kMaxPastS", "kMaxFutureS"):
        expr = found(rf"\bconst int64_t {name}\s*=\s*([^;]+);", header, f"the hub's {name}").group(1)
        window.append(timedelta(seconds=whole_number(expr, f"the hub's {name}")))
    stale = block(firmware("lib/publish/mqttlink.cpp", sources), r"\bbool MqttLink::isStale\s*\(", "the hub's isStale")
    found(
        r"\be\.startWall\s*<\s*nowWall\s*-\s*kMaxPastS\s*\|\|\s*e\.startWall\s*>\s*nowWall\s*\+\s*kMaxFutureS\b",
        stale,
        "the hub's started_at window in isStale",
    )
    return window[0], window[1]


def refusal(line: str) -> str | None:
    """Why the server refuses one MQTT line with its clock as it stands. None when it takes the line."""
    kind, payload = line.split("\t", 1)
    topic = parse_topic(f"melophos/{DEVICE}/{kind}")
    if topic is None or topic.kind != kind:
        return "the server refuses the topic"
    if len(payload.encode()) > MAX_BYTES[kind]:
        return "over the server's size limit"
    try:
        MODELS[kind].model_validate_json(payload)
    except Exception as error:  # a validation error names the field
        return f"refused: {error}"
    return None


def check_lines(lines: list[str], moment: datetime) -> int:
    """Feeds MQTT lines to the server's topic parser, size limits and models with the server's clock at moment."""
    failures = 0
    with server_clock_at(moment):
        for line in lines:
            kind = line.split("\t", 1)[0]
            why = refusal(line)
            print(f"{kind}: {why or 'accepted'}")
            if why is not None:
                failures += 1
    return failures


def check_golden(lines: list[str], sources: dict[str, str] | None = None) -> int:
    """The golden lines at the golden moment, then with the server's clock at each end of the hub's window. The hub
    still sends a message that started kMaxPastS before its clock or kMaxFutureS after it, so the server has to take
    the golden lines with its clock that long after their start or that long before it."""
    failures = check_lines(lines, GOLDEN_NOW)
    with server_clock_at(GOLDEN_NOW):
        taken = [line for line in lines if refusal(line) is None]  # a line refused at the golden moment counts once
    past, future = hub_window(sources)
    ends = (
        (GOLDEN_NOW + past, f"{duration(past)} after the start (kMaxPastS)"),
        (GOLDEN_NOW - future, f"{duration(future)} before the start (kMaxFutureS)"),
    )
    refused = 0
    for moment, end in ends:
        with server_clock_at(moment):
            for line in taken:
                why = refusal(line)
                if why is not None:
                    kind = line.split("\t", 1)[0]
                    print(f"{kind}: the hub still sends it with its clock {end} but the server {why}")
                    refused += 1
    if refused == 0:
        print(f"started_at: the server takes the golden lines with its clock {ends[0][1]} or {ends[1][1]}")
    return failures + refused


def main() -> int:
    golden = (Path(__file__).parent / "data" / "mqtt_golden.txt").read_text().splitlines()
    failures = check_time_fields() + check_replies() + check_wled_vectors() + check_golden(golden)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
