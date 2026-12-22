#!/bin/sh
# Fails if a built object holds a fused multiply-add (madd.s or msub.s). Those round once where the native tests and
# the Studio round twice, so a strip's LED count could differ on the hub and an edge profile be refused only there.
# platformio.ini turns fusing off in every env with -ffp-contract=off. CI runs this on the keymap of every board
# build, so a flag lost in a later edit fails the run.
#
#   tools/check_no_fused_float.sh OBJDUMP OBJECT...
set -eu
if [ "$#" -lt 2 ]; then
    echo "usage: tools/check_no_fused_float.sh OBJDUMP OBJECT..." >&2
    exit 2
fi
objdump=$1
shift
status=0
for object in "$@"; do
    if [ ! -f "$object" ]; then
        echo "check_no_fused_float: $object does not exist" >&2
        status=1
        continue
    fi
    # objdump runs on its own so its failure is seen. A dump with no float multiply at all is not a real Xtensa
    # dump of the keymap (ledCount always multiplies), so an objdump that reads nothing cannot pass as "none"
    if ! dump=$("$objdump" -d "$object"); then
        echo "check_no_fused_float: $objdump could not read $object" >&2
        status=1
        continue
    fi
    if ! printf '%s\n' "$dump" | grep -qE '[[:space:]](mul|madd|msub)\.s[[:space:]]'; then
        echo "check_no_fused_float: $objdump gave no float multiply for $object, so it is not the right dump" >&2
        status=1
        continue
    fi
    fused=$(printf '%s\n' "$dump" | grep -cE '[[:space:]](madd|msub)\.s[[:space:]]' || true)
    if [ "$fused" -ne 0 ]; then
        echo "check_no_fused_float: $object holds fused multiply-add instructions: $fused" >&2
        status=1
    else
        echo "check_no_fused_float: $object has none"
    fi
done
exit "$status"
