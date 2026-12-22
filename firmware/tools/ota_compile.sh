#!/bin/sh
# Compiles the part of src/ota_esp.cpp behind MELOPHOS_ENABLE_OTA (the Wi-Fi update glue), which no environment
# turns on because updates are off by default. The build reads a throwaway secrets.h: a public key made of random
# bytes that matches no signing key, addresses under example.invalid and nothing else. The file sits in a temporary
# folder outside the project, passed to the compiler with -I, so nothing is written to include/ and an interrupted
# run leaves nothing a later build could pick up. The images go to .pio/build-ota, which CI never caches, so nothing
# from this run can be shipped or mixed with a real build.
#
# Then it checks each image it built:
#   - the throwaway update address is in the image. Without it MELOPHOS_ENABLE_OTA never reached the build and
#     src/ota_esp.cpp compiled its stub, so the run proved nothing
#   - the image carries the version marker with the number in include/melophos_config.h. Without it the signing
#     tool would refuse the image (tools/check_image_version.sh)
#   - verifyRollbackLater in the linked image is ours, a strong symbol. The core's weak default marks every image
#     valid before setup(), so an update would be confirmed at once and could never roll back (nm)
# --check runs the last two alone on a build that already exists.
#
#   tools/ota_compile.sh                           # both release boards
#   tools/ota_compile.sh esp32-s3-release          # the environments named
#   OTA_COMPILE_JOBS=2 tools/ota_compile.sh        # at most two compile jobs
#   tools/ota_compile.sh --check .pio/build-ota/esp32-s3-release
set -eu
here=$(cd "$(dirname "$0")/.." && pwd)
build="$here/.pio/build-ota"

# the toolchain's own nm, which reads its Xtensa images on any host
nm_tool() {
    core=${PLATFORMIO_CORE_DIR:-$HOME/.platformio}
    for tool in "$core/packages/toolchain-xtensa-esp32s3/bin/xtensa-esp32s3-elf-nm" \
        "$core/packages/toolchain-xtensa-esp32/bin/xtensa-esp32-elf-nm"; do
        if [ -x "$tool" ]; then
            echo "$tool"
            return 0
        fi
    done
    return 1
}

check() {
    dir=$1
    if [ ! -f "$dir/firmware.elf" ] || [ ! -f "$dir/firmware.bin" ]; then
        echo "ota_compile: $dir has no firmware.elf and firmware.bin to check" >&2
        return 1
    fi
    if ! "$here/tools/check_image_version.sh" "$dir/firmware.bin" > /dev/null; then
        echo "ota_compile: $dir/firmware.bin does not carry the version the signing tool needs" >&2
        return 1
    fi
    if ! nm=$(nm_tool); then
        echo "ota_compile: no Xtensa nm under the PlatformIO packages, so $dir/firmware.elf cannot be checked" >&2
        return 1
    fi
    symbols=$("$nm" "$dir/firmware.elf")
    if ! printf '%s\n' "$symbols" | grep -Eq '^[0-9a-f]+ T verifyRollbackLater$'; then
        echo "ota_compile: $dir/firmware.elf does not define its own verifyRollbackLater, so the core's default would" \
            "confirm every update at once. What it has:" >&2
        printf '%s\n' "$symbols" | grep verifyRollbackLater >&2 || echo "(no verifyRollbackLater at all)" >&2
        return 1
    fi
    echo "ota_compile: $dir carries its version and its own verifyRollbackLater"
}

if [ "${1:-}" = "--check" ]; then
    shift
    if [ $# -eq 0 ]; then
        echo "usage: tools/ota_compile.sh --check BUILD_FOLDER..." >&2
        exit 2
    fi
    for dir in "$@"; do
        check "$dir"
    done
    exit 0
fi

secrets="$here/include/secrets.h"
# a real secrets.h would be found before the throwaway one and its key compiled into these images, so none may be
# there. [ -e ] is false for a symlink whose target is gone, hence -L as well
if [ -e "$secrets" ] || [ -L "$secrets" ]; then
    echo "ota_compile: include/secrets.h already exists. Move it aside first, this script never builds beside it" >&2
    exit 2
fi
[ $# -gt 0 ] || set -- esp32-s3-release esp32-bringup-release
# the loop below rewrites "$@", so the names are kept here
envs="$*"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
# a signal ends the script, which runs the EXIT trap. A trap that only cleaned up would let the script carry on
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
case $tmp in
    *[[:space:]]*)
        echo "ota_compile: the temporary folder $tmp has a space in it, which a build flag cannot carry" >&2
        exit 2
        ;;
esac
key=$(od -An -tu1 -N32 /dev/urandom | tr -s ' \n' ' ' | sed 's/^ //; s/ $//; s/ /, /g')
cat > "$tmp/secrets.h" <<EOF
#pragma once
// throwaway settings written by tools/ota_compile.sh for a compile check. Never flashed
#define MELOPHOS_SECRETS_ARE_PLACEHOLDER 0
#define UPDATE_PUBKEY_BYTES $key
#define UPDATE_MANIFEST_URL "https://updates.example.invalid/melophos/manifest.bin"
#define UPDATE_IMAGE_URL "https://updates.example.invalid/melophos/firmware.bin"
EOF
cd "$here"
for env in "$@"; do
    set -- "$@" -e "$env"
    shift
done
# include/melophos_config.h finds the file with __has_include("secrets.h"), which searches the -I folders
# shellcheck disable=SC2086 # the jobs option is two words or none
PLATFORMIO_BUILD_FLAGS="-D MELOPHOS_ENABLE_OTA -I $tmp" PLATFORMIO_BUILD_DIR="$build" pio run ${OTA_COMPILE_JOBS:+-j "$OTA_COMPILE_JOBS"} "$@"
for env in $envs; do
    if ! LC_ALL=C grep -a -q -F updates.example.invalid "$build/$env/firmware.bin"; then
        echo "ota_compile: $build/$env/firmware.bin has no update address in it, so MELOPHOS_ENABLE_OTA did not reach the build" >&2
        exit 1
    fi
    check "$build/$env"
done
