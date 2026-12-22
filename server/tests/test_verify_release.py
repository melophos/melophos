"""The release gate (.github/scripts/verify-release.sh): nothing publishes unless the tag, the commit, CI and the version
all agree. `gh` is a stand-in that answers from files, so each refusal is proved by running the real script."""

import json
import os
import shutil
import subprocess
from pathlib import Path

import pytest

pytestmark = pytest.mark.no_clean

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / ".github" / "scripts" / "verify-release.sh"
REPO = "melophos/melophos"
TAG = "v0.1.0"
SHA = "a" * 40
TAG_SHA = "b" * 40
TAGGER = "maintainer@example.org"


def ci_run(**changes):
    run = {"event": "push", "head_branch": "main", "conclusion": "success", "head_sha": SHA}
    return {**run, **changes}


GH = """#!/bin/sh
echo "$*" >> "$FAKE_GH_DIR/calls.log"
shift
endpoint=""
jqf=""
while [ "$#" -gt 0 ]; do
    case "$1" in
        -X | -f) shift 2 ;;
        --jq) jqf="$2"; shift 2 ;;
        *) endpoint="$1"; shift ;;
    esac
done
f="$FAKE_GH_DIR/$(echo "$endpoint" | tr '/' '_')"
[ -f "$f" ] || { echo "gh: HTTP 404 $endpoint" >&2; exit 1; }
if [ -n "$jqf" ]; then jq -r "$jqf" "$f"; else cat "$f"; fi
"""


class Gate:
    def __init__(self, tmp_path: Path):
        self.tmp = tmp_path
        # a copy of the script inside a small tree, so its package file is the one under test
        self.tree = tmp_path / "tree"
        (self.tree / ".github" / "scripts").mkdir(parents=True)
        (self.tree / "server").mkdir()
        shutil.copy(SCRIPT, self.tree / ".github" / "scripts" / "verify-release.sh")
        self.set_version("0.1.0")
        self.api = tmp_path / "api"
        self.api.mkdir()
        bin_dir = tmp_path / "bin"
        bin_dir.mkdir()
        (bin_dir / "gh").write_text(GH)
        (bin_dir / "gh").chmod(0o755)
        self.bin = bin_dir
        self.put(f"repos/{REPO}/git/ref/tags/{TAG}", {"object": {"type": "tag", "sha": TAG_SHA}})
        self.put(
            f"repos/{REPO}/git/tags/{TAG_SHA}",
            self.tag_object(),
        )
        self.put(f"repos/{REPO}/compare/main...{SHA}", {"status": "behind"})
        self.runs(ci_run())
        self.taggers = TAGGER

    @staticmethod
    def tag_object(tagger=TAGGER, verified=True):
        return {
            "object": {"type": "commit", "sha": SHA},
            "tagger": {"name": "A Maintainer", "email": tagger, "date": "2026-11-27T12:00:00Z"},
            "verification": {"verified": verified, "reason": "valid" if verified else "unsigned"},
        }

    def runs(self, *runs):
        # the stand-in ignores the query, so the script must check each run itself
        self.put(
            f"repos/{REPO}/actions/workflows/ci.yml/runs",
            {"total_count": len(runs), "workflow_runs": list(runs)},
        )

    def calls(self) -> str:
        log = self.api / "calls.log"
        return log.read_text() if log.exists() else ""

    def set_version(self, version: str):
        (self.tree / "server" / "pyproject.toml").write_text(
            f'[project]\nname = "x"\nversion = "{version}"\n'
        )

    def put(self, endpoint: str, body: dict):
        (self.api / endpoint.replace("/", "_")).write_text(json.dumps(body))

    def run(self, tag=TAG, sha=SHA):
        env = {
            **os.environ,
            "PATH": f"{self.bin}:{os.environ['PATH']}",
            "FAKE_GH_DIR": str(self.api),
            "GH_TOKEN": "x",
            "REPO": REPO,
            "TAG": tag,
            "SHA": sha,
        }
        if self.taggers is None:
            env.pop("RELEASE_TAGGER_EMAILS", None)
        else:
            env["RELEASE_TAGGER_EMAILS"] = self.taggers
        return subprocess.run(
            ["sh", str(self.tree / ".github" / "scripts" / "verify-release.sh")],
            capture_output=True,
            text=True,
            env=env,
        )


@pytest.fixture()
def gate(tmp_path):
    return Gate(tmp_path)


def refused(done, words):
    assert done.returncode != 0
    assert "release gate:" in done.stderr and words in done.stderr, done.stderr


def test_a_signed_annotated_tag_on_main_with_passing_ci_and_a_matching_version_passes(gate):
    done = gate.run()
    assert done.returncode == 0, done.stderr
    assert f"release gate passed for {TAG}" in done.stdout


def test_a_lightweight_tag_is_refused(gate):
    gate.put(f"repos/{REPO}/git/ref/tags/{TAG}", {"object": {"type": "commit", "sha": SHA}})
    refused(gate.run(), "not annotated")


def test_an_unsigned_or_unverified_tag_is_refused(gate):
    gate.put(f"repos/{REPO}/git/tags/{TAG_SHA}", gate.tag_object(verified=False))
    refused(gate.run(), "not signed")


def test_a_tag_that_points_at_another_commit_than_the_run_is_refused(gate):
    refused(gate.run(sha="c" * 40), "not at the commit of this run")


@pytest.mark.parametrize("status", ["ahead", "diverged"])
def test_a_commit_that_is_not_on_main_is_refused(gate, status):
    gate.put(f"repos/{REPO}/compare/main...{SHA}", {"status": status})
    refused(gate.run(), "not on main")


def test_a_commit_that_main_never_saw_is_refused_when_the_comparison_fails(gate):
    (gate.api / f"repos_{REPO.replace('/', '_')}_compare_main...{SHA}").unlink()
    refused(gate.run(), "cannot compare")


def test_a_commit_without_a_successful_ci_run_is_refused(gate):
    gate.put(f"repos/{REPO}/actions/workflows/ci.yml/runs", {"total_count": 0})
    refused(gate.run(), "no successful run")


def test_a_tag_that_disagrees_with_the_package_version_is_refused(gate):
    gate.set_version("0.2.0")
    refused(gate.run(), "says version 0.2.0")


@pytest.mark.parametrize("tag", ["1.2.3", "v1.2", "v1.2.3-rc1", "main", "v1.2.3; rm -rf x"])
def test_a_tag_name_of_any_other_shape_is_refused(gate, tag):
    refused(gate.run(tag=tag), "not of the form")


def test_a_short_commit_id_is_refused(gate):
    refused(gate.run(sha="abc123"), "not a full commit id")


# who may release: a verified signature proves only that some GitHub account signed the tag, so the tagger must also be
# on the list the repository variable holds. GitHub verifies a tag only when the tagger email belongs to the signer


def test_a_tag_by_someone_not_on_the_allow_list_is_refused(gate):
    gate.put(f"repos/{REPO}/git/tags/{TAG_SHA}", gate.tag_object(tagger="someone@example.net"))
    refused(gate.run(), "not on the list of people who may release")


@pytest.mark.parametrize(
    "tagger",
    ["x" + TAGGER, TAGGER + ".evil", TAGGER[1:], "example.org", "@"],
    ids=["longer-before", "longer-after", "shorter", "domain-only", "at-sign"],
)
def test_an_address_that_is_not_exactly_an_allowed_one_is_refused(gate, tagger):
    gate.put(f"repos/{REPO}/git/tags/{TAG_SHA}", gate.tag_object(tagger=tagger))
    refused(gate.run(), "not on the list of people who may release")


def test_the_tagger_is_compared_in_any_case(gate):
    gate.put(f"repos/{REPO}/git/tags/{TAG_SHA}", gate.tag_object(tagger="Maintainer@Example.ORG"))
    done = gate.run()
    assert done.returncode == 0, done.stderr


@pytest.mark.parametrize(
    "tagger",
    [
        f"someone@example.net\n{TAGGER}",
        f"{TAGGER}\nsomeone@example.net",
        f"{TAGGER} ",
        f"\t{TAGGER}",
        # the shell would drop each of these from the address and leave exactly an allowed one
        f"{TAGGER[:5]}\x00{TAGGER[5:]}",
        f"{TAGGER}\x00",
        f"{TAGGER}\n",
    ],
    ids=[
        "newline-before",
        "newline-after",
        "trailing-space",
        "leading-tab",
        "nul-inside",
        "nul-after",
        "trailing-newline",
    ],
)
def test_a_tagger_holding_whitespace_is_refused_even_around_an_allowed_address(gate, tagger):
    gate.put(f"repos/{REPO}/git/tags/{TAG_SHA}", gate.tag_object(tagger=tagger))
    refused(gate.run(), "holds whitespace")


@pytest.mark.parametrize("taggers", [None, "", " , "])
def test_the_gate_fails_closed_when_the_allow_list_is_not_set(gate, taggers):
    gate.taggers = taggers
    refused(gate.run(), "RELEASE_TAGGER_EMAILS is not set")


@pytest.mark.parametrize(
    "taggers",
    [
        "other@example.org, Maintainer@Example.org",
        "other@example.org maintainer@example.org",
        "other@example.org\tmaintainer@example.org",
        "other@example.org,\n maintainer@example.org",
    ],
    ids=["comma", "space", "tab", "comma-newline"],
)
def test_the_allow_list_takes_several_addresses_in_any_case(gate, taggers):
    gate.taggers = taggers
    done = gate.run()
    assert done.returncode == 0, done.stderr


def test_a_tag_with_no_tagger_is_refused(gate):
    body = gate.tag_object()
    del body["tagger"]
    gate.put(f"repos/{REPO}/git/tags/{TAG_SHA}", body)
    refused(gate.run(), "not on the list of people who may release")


# which CI run counts: only a successful run of a push to main on exactly this commit


@pytest.mark.parametrize(
    "run",
    [
        ci_run(event="pull_request"),
        ci_run(event="workflow_dispatch"),
        ci_run(head_branch="feature"),
        ci_run(conclusion="failure"),
        ci_run(head_sha="d" * 40),
    ],
    ids=["pull-request", "dispatch", "other-branch", "failed", "other-commit"],
)
def test_a_ci_run_that_is_not_a_passing_push_to_main_on_the_commit_does_not_count(gate, run):
    gate.runs(run)
    refused(gate.run(), "no successful run")


def test_one_passing_push_run_among_others_is_enough(gate):
    gate.runs(ci_run(event="pull_request"), ci_run(conclusion="failure"), ci_run())
    done = gate.run()
    assert done.returncode == 0, done.stderr


def test_the_gate_asks_github_for_push_runs_on_main_only(gate):
    assert gate.run().returncode == 0
    runs = [line for line in gate.calls().splitlines() if "actions/workflows/ci.yml/runs" in line]
    assert len(runs) == 1
    for field in (f"head_sha={SHA}", "status=success", "event=push", "branch=main"):
        assert field in runs[0], runs[0]
