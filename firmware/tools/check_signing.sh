#!/bin/sh
# Proves the Python signing tool and the device agree: signs a random image with
# a key made for this run, then has the host test verify it through the same
# code the hub runs. The key lives in a temporary folder outside the repository
# and is removed at the end. It also proves the tool refuses a version the image
# does not carry, an image with no version in it and an image with two. Then it
# proves tools/check_image_version.sh (the version check CI runs on every build)
# fails an image that carries another version or none.
#
#   python -m venv .venv && .venv/bin/pip install -r tools/requirements-ci.txt
#   PATH="$PWD/.venv/bin:$PATH" tools/check_signing.sh
set -eu
here=$(cd "$(dirname "$0")/.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
# a random image with the version marker the firmware carries (src/ota_esp.cpp) somewhere in the middle
head -c 70000 /dev/urandom > "$work/raw.bin"
printf 'MELOPHOS-VERSION-NUMBER:101;' >> "$work/raw.bin"
head -c 80000 /dev/urandom >> "$work/raw.bin"
python3 "$here/tools/sign_image.py" keygen --secret "$work/update.key" --public "$work/public.key"

# a refusal is exit status 2 with "refusing to sign" on stderr and no manifest written. Anything else, a
# traceback included, fails this check
refused() {
    name=$1
    image=$2
    version=$3
    status=0
    python3 "$here/tools/sign_image.py" sign --key "$work/update.key" --image "$image" --version "$version" --board s3 \
        --out "$work/$name" 2> "$work/$name.err" || status=$?
    if [ "$status" -ne 2 ] || ! grep -q "refusing to sign" "$work/$name.err" || [ -e "$work/$name/manifest.bin" ]; then
        echo "check_signing: $name was not refused as it should be (exit $status):" >&2
        cat "$work/$name.err" >&2
        exit 1
    fi
}
# a version the image does not carry
refused wrong-version "$work/raw.bin" 102
# an image with no version in it
head -c 150000 /dev/urandom | LC_ALL=C tr -d 'M' > "$work/bare.bin"
refused no-version "$work/bare.bin" 101
# an image that carries two different versions, signed as either of them
cp "$work/raw.bin" "$work/two.bin"
printf 'MELOPHOS-VERSION-NUMBER:102;' >> "$work/two.bin"
refused two-versions-as-101 "$work/two.bin" 101
refused two-versions-as-102 "$work/two.bin" 102
# a version written with a leading zero is no marker at all: C would read 0101 as octal, so the firmware never
# carries one and the signing tool must not read it as 101
head -c 1000 /dev/urandom | LC_ALL=C tr -d 'M' > "$work/leading-zero.bin"
printf 'MELOPHOS-VERSION-NUMBER:0101;' >> "$work/leading-zero.bin"
refused leading-zero "$work/leading-zero.bin" 101

# the version check CI runs on every build passes the version include/melophos_config.h sets and fails any other
want=$(sed -n 's/^#define MELOPHOS_VERSION_NUMBER \([0-9][0-9]*\)$/\1/p' "$here/include/melophos_config.h")
if [ -z "$want" ]; then
    echo "check_signing: no MELOPHOS_VERSION_NUMBER line in include/melophos_config.h" >&2
    exit 1
fi
head -c 1000 /dev/urandom | LC_ALL=C tr -d 'M' > "$work/configured.bin"
cp "$work/configured.bin" "$work/other.bin"
printf 'MELOPHOS-VERSION-NUMBER:%s;' "$want" >> "$work/configured.bin"
printf 'MELOPHOS-VERSION-NUMBER:%s;' "$((want + 1))" >> "$work/other.bin"
"$here/tools/check_image_version.sh" "$work/configured.bin" > /dev/null
for image in other bare; do
    if "$here/tools/check_image_version.sh" "$work/$image.bin" > /dev/null 2>&1; then
        echo "check_signing: tools/check_image_version.sh passed $image.bin, which does not carry version $want" >&2
        exit 1
    fi
done

python3 "$here/tools/sign_image.py" sign --key "$work/update.key" --image "$work/raw.bin" --version 101 --board s3 --out "$work"
cd "$here"
# MELOPHOS_REQUIRE_SIGN_FIXTURE=1 turns a missing fixture into a failure. The report must then name the cross-check
# with the status PASSED, so a run that skipped it, left it out or never passed the variables to the test fails here
MELOPHOS_SIGN_FIXTURE="$work" MELOPHOS_REQUIRE_SIGN_FIXTURE=1 pio test -e native -f test_ota --json-output-path "$work/report.json"
python3 - "$work/report.json" <<'PY'
import json
import sys

case = "test_the_signing_tool_output_verifies_on_the_device_side"
with open(sys.argv[1], encoding="utf8") as f:
    report = json.load(f)
found = [c["status"] for s in report["test_suites"] for c in s["test_cases"] if c["name"] == case]
if found != ["PASSED"]:
    sys.exit(f"check_signing: {case} must run once and pass. The report shows {found or 'no such case'}")
print(f"check_signing: {case} PASSED")
PY
