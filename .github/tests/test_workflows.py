"""Checks that the secret scan and the dependency audit fail closed.

Each test runs a step's own script from the workflow file under `bash -e`, as
GitHub does for a step that sets no shell. Stand-ins for git, gitleaks, cargo
and pip-audit come first on the PATH, so no network, database or real tool is
needed. The tests check what a step does rather than how it is spelt.
"""

from __future__ import annotations

import itertools
import json
import shutil
import subprocess
import sys
from pathlib import Path

import pytest
import yaml

WORKFLOWS = Path(__file__).resolve().parents[1] / "workflows"
BASH = shutil.which("bash")
BASE, HEAD = "1" * 40, "2" * 40
SERVER_LOCKS = [
    "server/requirements.lock",
    "server/requirements-build.lock",
    "server/requirements-engine.lock",
    "server/requirements-dev.lock",
]
# what cargo audit 0.23.0 prints when it cannot check a crate for a yank. it then passes
INDEX_MESSAGES = {
    "index-fetch": "warning: couldn't update crates.io index: failed to fetch",
    "index-open": "warning: couldn't open crates.io index: not found",
    "crate-lookup": "error: couldn't check if the package is yanked: request failed",
}
# each stand-in adds its name and arguments to the calls log as one JSON line, then acts as the test asks
STAND_IN = r"""
import json, os, sys

name, args = os.path.basename(sys.argv[1]), sys.argv[2:]
with open(os.environ["CALLS"], "a", encoding="utf-8") as log:
    log.write(json.dumps([name, *args]) + "\n")
if name == "git" and args[:2] == ["cat-file", "-e"]:
    rev = args[2].removesuffix("^{commit}")
    sys.exit(1 if not rev or rev in os.environ.get("MISSING", "").split() else 0)
if name == "git" and args[:1] == ["log"]:
    sys.exit(int(os.environ.get("GIT_LOG_EXIT", "0")))
if name == "cargo":
    print(os.environ.get("CARGO_OUTPUT", "Loaded 900 security advisories"))
    sys.exit(int(os.environ.get("CARGO_EXIT", "0")))
if name == "pip-audit":
    failing = os.environ.get("FAIL_ON")
    sys.exit(1 if failing and any(failing in arg for arg in args) else 0)
"""

Calls = list[list[str]]


def steps(workflow: str, job: str) -> list[dict]:
    text = (WORKFLOWS / workflow).read_text(encoding="utf-8")
    return yaml.safe_load(text)["jobs"][job]["steps"]


def only(found: list, what: str):
    assert len(found) == 1, f"expected one {what}, found {len(found)}"
    return found[0]


def called(calls: Calls, tool: str) -> Calls:
    return [call for call in calls if call[0] == tool]


def run(
    step: dict, tmp_path: Path, cwd: Path | None = None, **env: str
) -> tuple[subprocess.CompletedProcess, Calls]:
    script = step["run"]
    # GitHub fills in an expression before the script runs, so a script holding one is not what runs here
    assert "${{" not in script, "pass values to the script through env"
    tools = tmp_path / "bin"
    tools.mkdir(exist_ok=True)
    stand_in = tmp_path / "stand_in.py"
    stand_in.write_text(STAND_IN, encoding="utf-8")
    for name in ("git", "gitleaks", "cargo", "pip-audit"):
        tool = tools / name
        tool.write_text(
            f'#!/bin/sh\nexec "{sys.executable}" "{stand_in}" "$0" "$@"\n',
            encoding="utf-8",
        )
        tool.chmod(0o755)
    calls = tmp_path / "calls.log"
    calls.write_text("", encoding="utf-8")
    (tmp_path / "step.sh").write_text(script, encoding="utf-8")
    done = subprocess.run(
        [BASH, "-e", str(tmp_path / "step.sh")],
        cwd=cwd or tmp_path,
        env={
            "PATH": f"{tools}:/usr/bin:/bin",
            "CALLS": str(calls),
            "RUNNER_TEMP": str(tmp_path),
            **env,
        },
        capture_output=True,
        text=True,
        timeout=60,
        check=False,
    )
    lines = calls.read_text(encoding="utf-8").splitlines()
    return done, [json.loads(line) for line in lines]


# the secret scan


def scan_step(event: str) -> dict:
    found = [
        s
        for s in steps("gitleaks-scan.yml", "gitleaks")
        if s.get("if") == f"github.event_name == '{event}'"
    ]
    return only(found, f"scan for a {event} event")


def log_opts(call: list[str]) -> list[str]:
    value = only([arg for arg in call if arg.startswith("--log-opts=")], "--log-opts")
    return value.removeprefix("--log-opts=").split()


def assert_git_log_tried_first(calls: Calls, scan: list[str]) -> None:
    # gitleaks reads nothing and reports no leaks when git log fails, so git log must first succeed on its own
    tries = [call for call in calls if call[:2] == ["git", "log"]]
    assert tries, (
        "git log is not tried before gitleaks, so an option git does not know would pass unseen"
    )
    assert calls.index(tries[0]) < calls.index(scan)
    assert [arg for arg in tries[0][2:] if arg != "-1"] == log_opts(scan), (
        "git log is tried with other options"
    )


@pytest.mark.parametrize(
    "base, head, missing",
    [
        (BASE, HEAD, BASE),
        (BASE, HEAD, HEAD),
        (BASE, HEAD, f"{BASE} {HEAD}"),
        ("", HEAD, ""),
        (BASE, "", ""),
    ],
    ids=["missing-base", "missing-head", "missing-both", "empty-base", "empty-head"],
)
def test_the_pull_request_scan_stops_before_gitleaks_without_both_ends(
    tmp_path, base, head, missing
):
    done, calls = run(
        scan_step("pull_request"), tmp_path, BASE=base, HEAD=head, MISSING=missing
    )
    assert done.returncode != 0
    assert "is not in the checkout" in done.stdout
    assert not called(calls, "gitleaks"), (
        "gitleaks ran on a range git cannot read, where it reports no leaks"
    )


def test_the_pull_request_scan_reads_its_range_and_merge_commits(tmp_path):
    done, calls = run(scan_step("pull_request"), tmp_path, BASE=BASE, HEAD=HEAD)
    assert done.returncode == 0, done.stdout + done.stderr
    scan = only(called(calls, "gitleaks"), "gitleaks call")
    assert f"{BASE}..{HEAD}" in log_opts(scan)
    assert "--diff-merges=first-parent" in log_opts(scan), (
        "a merge commit's own changes would not be read"
    )
    assert_git_log_tried_first(calls, scan)


def test_the_push_scan_reads_every_fetched_ref_and_merge_commits(tmp_path):
    done, calls = run(scan_step("push"), tmp_path)
    assert done.returncode == 0, done.stdout + done.stderr
    scan = only(called(calls, "gitleaks"), "gitleaks call")
    for wanted in ("--all", "--full-history", "--diff-merges=first-parent"):
        assert wanted in log_opts(scan), f"{wanted} is missing from the history scan"
    assert_git_log_tried_first(calls, scan)


@pytest.mark.parametrize("event", ["pull_request", "push"])
def test_an_error_from_git_log_stops_the_scan_before_gitleaks(tmp_path, event):
    done, calls = run(
        scan_step(event), tmp_path, BASE=BASE, HEAD=HEAD, GIT_LOG_EXIT="129"
    )
    assert done.returncode != 0
    assert not called(calls, "gitleaks")


def test_every_gitleaks_call_redacts_and_fails_on_a_finding(tmp_path):
    scans = [
        s
        for s in steps("gitleaks-scan.yml", "gitleaks")
        if any(
            line.strip().startswith("gitleaks ")
            for line in s.get("run", "").splitlines()
        )
    ]
    assert len(scans) == 3, "expected the working tree, pull request and history scans"
    for scan in scans:
        _, calls = run(scan, tmp_path, BASE=BASE, HEAD=HEAD)
        call = only(called(calls, "gitleaks"), "gitleaks call")
        assert "--redact" in call, call
        assert "--exit-code=1" in call, call


# the dependency audit


def cargo_audit_step() -> dict:
    return only(
        [s for s in steps("audit.yml", "cargo") if "cargo audit" in s.get("run", "")],
        "cargo audit step",
    )


def pip_audit_steps() -> list[dict]:
    found = [s for s in steps("audit.yml", "pip") if "pip-audit " in s.get("run", "")]
    assert found, "no pip-audit step"
    return found


def test_cargo_audit_denies_yanked_crates_and_prints_its_warnings(tmp_path):
    done, calls = run(cargo_audit_step(), tmp_path)
    assert done.returncode == 0, done.stdout + done.stderr
    audit = only(called(calls, "cargo"), "cargo call")
    assert audit[1] == "audit"
    assert ("--deny", "yanked") in itertools.pairwise(audit) or "--deny=yanked" in audit
    # cargo audit prints the index messages only when it is not quiet
    quiet = [
        arg
        for arg in audit
        if arg in ("-q", "--quiet", "--json") or arg.startswith("--format")
    ]
    assert not quiet, quiet


@pytest.mark.parametrize(
    "message", list(INDEX_MESSAGES.values()), ids=list(INDEX_MESSAGES)
)
def test_cargo_audit_fails_when_it_could_not_check_for_yanked_crates(tmp_path, message):
    output = f"Loaded 900 security advisories\n{message}"
    done, _ = run(cargo_audit_step(), tmp_path, CARGO_OUTPUT=output)
    assert done.returncode != 0, (
        "cargo audit skipped the yanked check and the step still passed"
    )


def test_a_failing_cargo_audit_fails_the_step_through_the_pipe(tmp_path):
    done, _ = run(cargo_audit_step(), tmp_path, CARGO_EXIT="1")
    assert done.returncode != 0


def test_every_pip_audit_call_is_strict(tmp_path):
    calls: Calls = []
    for found in pip_audit_steps():
        done, ran = run(found, tmp_path)
        assert done.returncode == 0, done.stdout + done.stderr
        calls += called(ran, "pip-audit")
    assert calls
    for call in calls:
        assert "--strict" in call, (
            f"without --strict a package pip-audit cannot look up passes: {call}"
        )


def test_every_server_lock_is_audited_even_after_one_fails(tmp_path):
    server = only(
        [s for s in pip_audit_steps() if "server/" in s["run"]], "server lock step"
    )
    done, calls = run(server, tmp_path)
    assert done.returncode == 0, done.stdout + done.stderr
    done, calls = run(server, tmp_path, FAIL_ON="requirements-build.lock")
    assert done.returncode != 0
    audited = [
        arg
        for call in called(calls, "pip-audit")
        for arg in call
        if arg.startswith("server/")
    ]
    assert audited == SERVER_LOCKS


# pins that must agree with the server's lock

SERVER_LOCK = """\
cryptography==50.0.2 \\
    --hash=sha256:aa
pydantic==2.14.4 \\
    --hash=sha256:bb
pydantic-core==2.50.5 \\
    --hash=sha256:cc
"""


def pin_step(job: str) -> dict:
    found = [
        s
        for s in steps("ci.yml", job)
        if "server/requirements.lock" in s.get("run", "")
    ]
    return only(found, f"pin check in the {job} job")


def run_pin_check(
    tmp_path: Path, job: str, pins: str, lock: str = SERVER_LOCK
) -> subprocess.CompletedProcess:
    (tmp_path / "server").mkdir()
    (tmp_path / "server" / "requirements.lock").write_text(lock, encoding="utf-8")
    folder = tmp_path / job
    pinned = folder / (
        "tools/requirements-ci.txt" if job == "firmware" else "constraints.txt"
    )
    pinned.parent.mkdir(parents=True)
    pinned.write_text(pins, encoding="utf-8")
    done, _ = run(pin_step(job), tmp_path, cwd=folder)
    return done


MATCHING = (
    "platformio==6.2.0\ncryptography==50.0.2\npydantic==2.14.4\npydantic-core==2.50.5\n"
)


@pytest.mark.parametrize("job", ["firmware", "client"])
def test_pins_that_match_the_server_lock_pass(tmp_path, job):
    done = run_pin_check(tmp_path, job, MATCHING)
    assert done.returncode == 0, done.stdout + done.stderr


@pytest.mark.parametrize(
    ("job", "pins"),
    [
        ("firmware", MATCHING.replace("pydantic==2.14.4", "pydantic==2.15.0")),
        ("firmware", MATCHING.replace("cryptography==50.0.2", "cryptography==51.0.0")),
        ("firmware", MATCHING.replace("cryptography==50.0.2\n", "")),
        ("firmware", MATCHING.replace("pydantic==2.14.4", "pydantic==2.14.40")),
        ("client", MATCHING.replace("pydantic==2.14.4", "pydantic==2.15.0")),
        ("client", MATCHING.replace("pydantic==2.14.4\n", "")),
    ],
    ids=[
        "firmware-pydantic-bumped",
        "firmware-cryptography-bumped",
        "firmware-cryptography-unpinned",
        "firmware-longer-version",
        "client-pydantic-bumped",
        "client-pydantic-unpinned",
    ],
)
def test_a_pin_that_left_the_server_lock_fails(tmp_path, job, pins):
    done = run_pin_check(tmp_path, job, pins)
    assert done.returncode != 0
    assert "::error::" in done.stdout


@pytest.mark.parametrize("job", ["firmware", "client"])
def test_a_pin_found_only_inside_a_longer_name_fails(tmp_path, job):
    # the lock holds types-pydantic at the same version but not pydantic itself, so only a whole-line match fails it
    lock = SERVER_LOCK.replace("pydantic==2.14.4 \\", "types-pydantic==2.14.4 \\")
    assert lock != SERVER_LOCK
    done = run_pin_check(tmp_path, job, MATCHING, lock)
    assert done.returncode != 0
    assert "::error::" in done.stdout
