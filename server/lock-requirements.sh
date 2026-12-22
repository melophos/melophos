#!/bin/sh
# Writes the hashed lock files. The image installs the first three with --require-hashes and CI installs the fourth:
#   requirements.lock         what the server and worker need to run
#   requirements-build.lock   what builds the server package itself (setuptools)
#   requirements-engine.lock  what builds the scoring engine (maturin)
#   requirements-dev.lock     what the checks and the tests need: the server's own packages plus the dev extra
# The date below is part of the lock: nothing published after it can enter, so the same command gives the same files
# on any day. Move it forward on purpose when you update, then commit the four files. CI runs this script with
# the same uv version and fails when the files differ, which is how a changed range in pyproject.toml is caught.
# Needs uv 0.13.9 (pip install uv==0.13.9).
set -eu
cd "$(dirname "$0")"
DATE="2026-11-20T00:00:00Z"
# each lock is made for the one Python version it runs on: the server image is Python 3.14 and the engine is built in a
# Debian 12 stage, which has Python 3.11 (see server/Dockerfile)
compile() { # input, output, python version, then any extra arguments
    input="$1" output="$2" python="$3"
    shift 3
    uv pip compile "$input" --universal --generate-hashes --python-version "$python" --exclude-newer "$DATE" -q -o "$output" "$@"
}
compile pyproject.toml requirements.lock 3.14
compile requirements-build.in requirements-build.lock 3.14
compile requirements-engine.in requirements-engine.lock 3.11
# CI runs the checks on Python 3.12 and 3.14, so this lock is made for 3.12 and later. It is held to the versions in
# requirements.lock, so the two can be installed together and no package is ever pinned twice at different versions
compile pyproject.toml requirements-dev.lock 3.12 --extra dev -c requirements.lock
