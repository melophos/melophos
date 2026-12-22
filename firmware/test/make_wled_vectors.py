"""Rebuilds test/data/wled_vectors.txt from the server's WLED integration.

Run it from the firmware folder:

    python test/make_wled_vectors.py           # rewrite the file
    python test/make_wled_vectors.py --check   # exit 1 when the file no longer matches wled.py

test_ddp checks the hub's colour table (lib/ddp/ddp.cpp) against the file and contract_check.py checks
server/app/integrations/wled.py against it. After a change to wled.py, rebuild the file here and then bring the
hub's table in line until test_ddp passes. test_contract_check.py rebuilds the file in memory and fails when it
differs, so neither this script nor the file can fall behind wled.py unseen. Only the standard library is needed:
wled.py and the server modules it imports (app/outbound.py) use nothing else.
"""

import importlib
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
OUT = HERE / "data" / "wled_vectors.txt"
# the 12 pitch classes, then notes across the MIDI range to show that only the pitch class counts
NOTES = [*range(12), 21, 60, 61, 108, 127]
HEADER = [
    "# room light vectors shared by the hub (test_ddp) and the server (contract_check.py checks wled.py).",
    "# made by test/make_wled_vectors.py from server/app/integrations/wled.py. Do not edit by hand: from firmware/",
    "# run python test/make_wled_vectors.py to rebuild it after wled.py changes.",
    "# pitch<TAB>note<TAB>r<TAB>g<TAB>b: the colour of a note. bright<TAB>velocity<TAB>brightness: the WLED brightness",
]


def load_wled():  # type: ignore[no-untyped-def]
    """wled.py as the server imports it, as part of the app package: it may import other server modules with
    relative imports, which a file loaded on its own cannot do."""
    server = str(ROOT / "server")
    if server not in sys.path:
        sys.path.insert(0, server)
    return importlib.import_module("app.integrations.wled")


def build() -> str:
    wled = load_wled()
    lines = list(HEADER)
    for note in NOTES:
        r, g, b = wled.state_for_note(note, 64)["seg"][0]["col"][0]
        lines.append(f"pitch\t{note}\t{r}\t{g}\t{b}")
    for velocity in range(128):
        lines.append(f"bright\t{velocity}\t{wled.state_for_note(60, velocity)['bri']}")
    return "\n".join(lines) + "\n"


def main() -> int:
    text = build()
    if "--check" in sys.argv[1:]:
        if OUT.read_text() != text:
            print(f"{OUT.name} does not match wled.py: run python test/make_wled_vectors.py")
            return 1
        print(f"{OUT.name} matches wled.py")
        return 0
    OUT.write_text(text)
    print(f"wrote {OUT.name}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
