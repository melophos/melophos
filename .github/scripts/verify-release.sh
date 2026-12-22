#!/bin/sh
# The release gate. Run by the first job of publish-images.yml and nothing publishes unless it passes. It checks, with
# the GitHub API, that the tag was made on purpose and is the code CI tested:
#   - the tag is annotated and its signature is verified by GitHub
#   - the tagger is on the allow-list in RELEASE_TAGGER_EMAILS. GitHub verifies a tag only when the tagger email
#     belongs to the account that signed it, so a signature from any other account is refused here
#   - the tag points at exactly the commit that started this run
#   - that commit is on main
#   - CI passed on that commit in a run started by a push to main (a pull request run tests a merge, not this commit)
#   - the version in the tag is the version in the package file
# The workflow file itself cannot be defended from inside: whoever can edit it at the tagged commit can remove this
# job. That is what the tag ruleset and the protected release environment in the repository settings are for.
#
# Needs: REPO (owner/name), TAG, SHA (the commit of the run), GH_TOKEN and RELEASE_TAGGER_EMAILS (the addresses
# allowed to tag a release, separated by commas or whitespace, read from a repository variable). gh and jq.
set -eu
root="$(cd "$(dirname "$0")/../.." && pwd)"
: "${REPO:?}" "${TAG:?}" "${SHA:?}"
fail() { printf 'release gate: %s\n' "$*" >&2; exit 1; }

# the allow-list is read first: without it nobody may release, so a missing variable fails closed
taggers="$(printf '%s' "${RELEASE_TAGGER_EMAILS:-}" | tr ',' ' ' | tr -s '[:space:]' '\n' | sed '/^$/d' | tr '[:upper:]' '[:lower:]')"
[ -n "$taggers" ] || fail "RELEASE_TAGGER_EMAILS is not set, so nobody is allowed to release"

printf '%s' "$TAG" | grep -Eq '^v[0-9]+\.[0-9]+\.[0-9]+$' || fail "the tag $TAG is not of the form v1.2.3"
printf '%s' "$SHA" | grep -Eq '^[0-9a-f]{40}$' || fail "the commit $SHA is not a full commit id"

ref="$(gh api "repos/$REPO/git/ref/tags/$TAG")" || fail "cannot read the tag $TAG"
[ "$(printf '%s' "$ref" | jq -r '.object.type')" = "tag" ] || fail "the tag $TAG is not annotated (a lightweight tag has no signature)"
tag_sha="$(printf '%s' "$ref" | jq -r '.object.sha')"
tag="$(gh api "repos/$REPO/git/tags/$tag_sha")" || fail "cannot read the tag object"
[ "$(printf '%s' "$tag" | jq -r '.verification.verified')" = "true" ] || fail "the tag $TAG is not signed or GitHub cannot verify its signature (reason: $(printf '%s' "$tag" | jq -r '.verification.reason'))"
tagger="$(printf '%s' "$tag" | jq -r '.tagger.email // ""' | tr '[:upper:]' '[:lower:]')"
# the shell drops NUL bytes and trailing newlines from what a command prints, so the address is first checked as
# GitHub sent it: printable ASCII with no space
printf '%s' "$tag" | jq -e '(.tagger.email // "") | test("\\A[!-~]*\\z")' >/dev/null ||
    fail "the tagger of $TAG holds whitespace or a character that is not printable ASCII, so it cannot be an address on the list"
# an address can hold no whitespace: a newline would let one line of it match the list on its own
case "$tagger" in
    *[[:space:]]*) fail "the tagger of $TAG holds whitespace, so it cannot be an address on the list" ;;
esac
if [ -z "$tagger" ] || ! printf '%s\n' "$taggers" | grep -Fxq -- "$tagger"; then
    fail "the tagger of $TAG (${tagger:-none}) is not on the list of people who may release"
fi
[ "$(printf '%s' "$tag" | jq -r '.object.type')" = "commit" ] || fail "the tag $TAG does not point at a commit"
[ "$(printf '%s' "$tag" | jq -r '.object.sha')" = "$SHA" ] || fail "the tag points at $(printf '%s' "$tag" | jq -r '.object.sha'), not at the commit of this run ($SHA)"

status="$(gh api "repos/$REPO/compare/main...$SHA" --jq '.status')" || fail "cannot compare the commit with main"
case "$status" in
    identical | behind) ;;
    *) fail "the commit $SHA is not on main (it is $status of main)" ;;
esac

# the query asks for push runs on main and each run is checked again, so a pull request or another branch never counts
runs="$(gh api -X GET "repos/$REPO/actions/workflows/ci.yml/runs" -f head_sha="$SHA" -f status=success \
    -f event=push -f branch=main -f per_page=100)" || fail "cannot read the CI runs"
passed="$(printf '%s' "$runs" | jq --arg sha "$SHA" '[(.workflow_runs // [])[]
    | select(.event == "push" and .head_branch == "main" and .conclusion == "success" and .head_sha == $sha)] | length')" ||
    fail "cannot read the CI runs"
[ "${passed:-0}" -ge 1 ] || fail "CI has no successful run of a push to main on $SHA"

package="$(sed -n 's/^version = "\(.*\)"$/\1/p' "$root/server/pyproject.toml" | head -n 1)"
[ "v$package" = "$TAG" ] || fail "the tag is $TAG but server/pyproject.toml says version $package"

echo "release gate passed for $TAG at $SHA"
