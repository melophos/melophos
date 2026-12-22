"""Checks every profile against schema.json and every file in invalid/ against the reasons it is meant to fail for.

    python -m venv .venv && .venv/bin/pip install jsonschema
    .venv/bin/python check_profiles.py

A profile must pass the schema and its id must be its file name. Each file in invalid/ has one line in
invalid/expected.tsv with every schema error it must cause (each error's keyword, where it points and, for required
and additionalProperties, the fields it names). The errors a file causes must be exactly that list, repeats included,
so a fixture cannot pass by accident or for a second reason nobody wrote down.

The hub has a few rules we keep out of the schema. Their fixtures are listed in FIRMWARE_ONLY and must pass the
schema. The firmware test `test_invalid_corpus_is_refused_for_the_expected_reason` reads the same expected.tsv and
checks that the hub refuses every file in invalid/ with the message given there.
"""

import json
import re
import sys
from pathlib import Path

from jsonschema import Draft202012Validator

HERE = Path(__file__).parent
INVALID = HERE / "invalid"

# the rules only the hub applies, each with why the schema does not hold it.
# Three could be written in the schema only by listing every allowed combination of values. That would make the
# schema many times its size and its error would name a combination instead of the rule, so we keep them in the hub
# with the hub's own sentence. The rest cannot be written in a schema at all: it sees the document after a JSON
# reader has decoded it, while the hub reads the text itself
FIRMWARE_ONLY = {
    "leds-too-many": "the LED count follows from the key range, the white key width and the strip density together",
    "lowest-above-highest": "comparing two fields means listing every allowed pair",
    "grid-too-big": "the grid size means listing every allowed mix of strings, frets and offset",
    "duplicate-key": "JSON readers keep the last of two equal keys, so the schema never sees the first",
    "strings-twice": "JSON readers keep the last of two equal keys, so the schema never sees the first",
    "escape": "a reader decodes the escape, so the schema sees plain text",
    "exponent": "a reader decodes 2.35e1 to 23.5, so the schema sees a plain number",
    "decimal-places": "a reader decodes every decimal place, so the schema sees a plain number",
    "too-large": "the schema sees the decoded document, not the size of the file",
}

# a line of expected.tsv: the file name without .json, the schema's reasons, then a phrase of the hub's message
Expected = tuple[list[str], str]


def reason(error) -> str:
    """The keyword, the JSON pointer and any fields the error names: 'required / name'."""
    pointer = "/" + "/".join(str(part) for part in error.absolute_path)
    text = f"{error.validator} {pointer}"
    if error.validator in ("required", "additionalProperties"):
        named = sorted(name or '""' for name in re.findall(r"'([^']*)'", error.message))
        if named:
            text += " " + " ".join(named)
    return text


def read_expected() -> tuple[dict[str, Expected], list[str]]:
    expected: dict[str, Expected] = {}
    problems = []
    for number, line in enumerate((INVALID / "expected.tsv").read_text().splitlines(), 1):
        if not line or line.startswith("#"):
            continue
        columns = line.split("\t")
        if len(columns) != 3 or not all(columns):
            # an empty hub phrase is in every message, so it would pass whatever the hub said
            problems.append(f"invalid/expected.tsv line {number} needs three columns, none empty: {line!r}")
            continue
        stem, schema_reasons, hub_message = columns
        if stem in expected:
            problems.append(f"invalid/expected.tsv line {number} is a second line for {stem}")
            continue
        expected[stem] = (schema_reasons.split("; "), hub_message)
    return expected, problems


def load(path: Path):
    """The file as JSON. None for bytes that are not UTF-8 and for NaN and Infinity: JSON does not have them but
    Python's reader takes them unless told not to."""

    def refuse(constant):
        raise ValueError(f"{constant} is not JSON")

    try:
        return json.loads(path.read_bytes().decode("utf-8"), parse_constant=refuse)
    except (UnicodeDecodeError, ValueError):
        return None


def main() -> int:
    schema = json.loads((HERE / "schema.json").read_text())
    Draft202012Validator.check_schema(schema)
    validator = Draft202012Validator(schema)
    failures = []

    for path in sorted(HERE.glob("*.json")):
        if path.name == "schema.json":
            continue
        document = load(path)
        if document is None:
            failures.append(f"{path.name} is not JSON")
            continue
        for error in validator.iter_errors(document):
            failures.append(f"{path.name} should be valid: {error.message}")
        if not isinstance(document, dict) or document.get("id") != path.stem:
            failures.append(f"{path.name}: the id must be the file name, {path.stem}")

    expected, problems = read_expected()
    failures += problems
    files = {path.stem: path for path in sorted(INVALID.glob("*.json"))}
    for stem in sorted(set(expected) - set(files)):
        failures.append(f"invalid/expected.tsv lists {stem} but there is no invalid/{stem}.json")
    hub_only = {stem for stem, (reasons, _) in expected.items() if reasons == ["hub-only"]}
    if hub_only != set(FIRMWARE_ONLY):
        failures.append(f"expected.tsv says hub-only for {sorted(hub_only)} but FIRMWARE_ONLY is {sorted(FIRMWARE_ONLY)}")

    for stem, path in files.items():
        if stem not in expected:
            failures.append(f"invalid/{path.name} has no line in invalid/expected.tsv")
            continue
        want = expected[stem][0]
        document = load(path)
        if document is None:
            if want != ["not-json"]:
                failures.append(f"invalid/{path.name} is not JSON but should fail for: {'; '.join(want)}")
            continue
        if want == ["not-json"]:
            failures.append(f"invalid/{path.name} is JSON but expected.tsv says it is not")
            continue
        got = sorted(reason(error) for error in validator.iter_errors(document))
        if want == ["hub-only"]:
            if got:
                failures.append(f"invalid/{path.name} is hub-only but the schema refuses it: {got}")
        elif got != sorted(want):
            failures.append(f"invalid/{path.name} should fail the schema for {sorted(want)}, got {got or 'no error'}")

    for line in failures:
        print(line)
    print("profiles: ok" if not failures else f"profiles: {len(failures)} problem(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
