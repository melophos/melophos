#!/bin/sh
# writes the hashed lock for the audit tool that .github/workflows/audit.yml installs with --require-hashes.
# The date below is part of the lock: nothing published after it can enter, so the same command gives the same file
# on any day. When requirements.in changes, move it to a time after the new release, run this script and commit
# both files. The audit workflow runs it with the same uv version and fails when the lock differs.
# Needs uv 0.13.9 (pip install uv==0.13.9).
set -eu
cd "$(dirname "$0")"
DATE="2026-12-20T00:00:00Z"
uv pip compile requirements.in --universal --generate-hashes --python-version 3.14 --exclude-newer "$DATE" -q -o requirements.lock
