#!/bin/sh
# Fails unless every image given carries the version include/melophos_config.h sets, read the way the signing tool
# reads it (tools/sign_image.py version). CI runs it on every board build and tools/ota_compile.sh on the update
# builds. tools/check_signing.sh proves it passes the configured version and fails another one or none.
#
#   tools/check_image_version.sh .pio/build/esp32-s3/firmware.bin [IMAGE...]
set -eu
here=$(cd "$(dirname "$0")/.." && pwd)
if [ "$#" -eq 0 ]; then
    echo "usage: tools/check_image_version.sh IMAGE..." >&2
    exit 2
fi
want=$(sed -n 's/^#define MELOPHOS_VERSION_NUMBER \([0-9][0-9]*\)$/\1/p' "$here/include/melophos_config.h")
if [ -z "$want" ]; then
    echo "check_image_version: no MELOPHOS_VERSION_NUMBER line in include/melophos_config.h" >&2
    exit 1
fi
status=0
for image in "$@"; do
    # the signing tool prints its own reason on a refusal
    if ! got=$(python3 "$here/tools/sign_image.py" version --image "$image"); then
        echo "check_image_version: no version could be read from $image" >&2
        status=1
    elif [ "$got" != "$want" ]; then
        echo "check_image_version: $image carries version $got, not $want" >&2
        status=1
    else
        echo "$image carries version $got"
    fi
done
exit "$status"
