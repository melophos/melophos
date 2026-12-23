#!/bin/sh
# Builds the scoring engine's Linux wheel into server/wheels/ with Docker, from core/ as it is on disk.
# CI does the same job once and shares the wheel as the artifact `melophos-core-wheel`, so a local build and CI
# give the same image input. The Dockerfile refuses to build without a wheel in server/wheels/.
#
# The compiler image, the Debian python packages and maturin are the ones the Dockerfile's engine stage uses: the
# image by digest and maturin from requirements-engine.lock with its hashes. Move them forward together.
set -eu
here="$(cd "$(dirname "$0")/../.." && pwd)"
mkdir -p "$here/server/wheels"
docker run --rm \
    -v "$here/core:/src:ro" \
    -v "$here/server/wheels:/out" \
    -v "$here/server/requirements-engine.lock:/tmp/requirements-engine.lock:ro" \
    -e CARGO_TARGET_DIR=/tmp/target \
    rust:1.99.1-slim-bookworm@sha256:f2c004e3d2d8b547e8cf7ffbc29205385f4e71d23e53e4e383065db5e9f822cd sh -c '
        apt-get update -qq && apt-get install -y -qq --no-install-recommends \
            python3=3.11.2-1+b1 python3-venv=3.11.2-1+b1 python3.11=3.11.2-6+deb12u9 python3.11-venv=3.11.2-6+deb12u9 \
            > /dev/null &&
        python3 -m venv /tmp/v && /tmp/v/bin/pip install -q --require-hashes --no-deps -r /tmp/requirements-engine.lock &&
        /tmp/v/bin/pip check &&
        cd /src && /tmp/v/bin/maturin build --release --locked --manifest-path python/Cargo.toml --out /out'
ls "$here/server/wheels"
