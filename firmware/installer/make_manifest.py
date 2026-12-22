"""Collects a build's flash images and writes the manifest ESP Web Tools reads.

    pio run -e esp32-s3-release -e esp32-bringup-release
    python installer/make_manifest.py --version 0.1.0 --out dist/

The images are read from the folder given with --build-dir. Without it they
come from $PLATFORMIO_BUILD_DIR/<env> when that is set and from .pio/build/<env>
when it is not.

It packs the release builds (MELOPHOS_RELEASE: no plain MQTT path and no
`provision insecure`), never the development ones. Beside the manifest it
writes SHA256SUMS, the SHA-256 of every image and of the manifest, in the
format `shasum -a 256 -c SHA256SUMS` checks.

The offsets are the ones the ROM bootloader and partitions.csv fix: the second
stage bootloader at 0x0 on the ESP32-S3 and 0x1000 on the classic ESP32, the
partition table at 0x8000, boot_app0 at 0xe000 and the first app slot at
0x10000. The script checks the last against partitions.csv so the two cannot
drift apart.

Every image is checked before anything is written. Each file is written beside
its final name and renamed into place, so a symlink already in the output
folder is replaced rather than written through.
"""

import argparse
import hashlib
import json
import os
import re
import sys
import tempfile
from pathlib import Path

FIRMWARE = Path(__file__).resolve().parent.parent
# boot_app0.bin comes with the Arduino framework package, which PlatformIO installs on the first build
PLATFORMIO = Path(os.environ.get("PLATFORMIO_CORE_DIR") or Path.home() / ".platformio")
BOOT_APP0 = PLATFORMIO / "packages/framework-arduinoespressif32/tools/partitions/boot_app0.bin"
# where pio run put the images: PlatformIO's own default unless PLATFORMIO_BUILD_DIR moves it
BUILD_DIR = Path(os.environ.get("PLATFORMIO_BUILD_DIR") or FIRMWARE / ".pio/build")
# the release environments in platformio.ini: these are the images a person installs
TARGETS = {
    "esp32-s3-release": {"chip": "ESP32-S3", "bootloader": 0x0},
    "esp32-bringup-release": {"chip": "ESP32", "bootloader": 0x1000},
}


def app_offset(partitions: Path) -> int:
    for line in partitions.read_text().splitlines():
        fields = [f.strip() for f in line.split(",")]
        if len(fields) >= 5 and fields[0] == "app0":
            return int(fields[3], 16)
    raise SystemExit("partitions.csv has no app0 partition")


def build(version: str, out: Path, boot_app0: Path = BOOT_APP0, build_dir: Path = BUILD_DIR) -> dict:
    if not re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+", version):
        raise SystemExit("version must look like 0.1.0")
    firmware_offset = app_offset(FIRMWARE / "partitions.csv")
    plan = {
        env: [
            ("bootloader.bin", target["bootloader"], build_dir / env / "bootloader.bin"),
            ("partitions.bin", 0x8000, build_dir / env / "partitions.bin"),
            ("boot_app0.bin", 0xE000, boot_app0),
            ("firmware.bin", firmware_offset, build_dir / env / "firmware.bin"),
        ]
        for env, target in TARGETS.items()
    }
    missing = {source: hint(env, source, boot_app0) for env, parts in plan.items() for _, _, source in parts if not source.is_file()}
    if missing:
        raise SystemExit("nothing was written. Missing:\n" + "\n".join(f"  {source}: {why}" for source, why in missing.items()))
    out.mkdir(parents=True, exist_ok=True)
    builds = []
    for env, parts in plan.items():
        entries = []
        for name, offset, source in parts:
            destination = f"{env}-{name}"
            write(out / destination, source.read_bytes())
            entries.append({"path": destination, "offset": offset})
        builds.append({"chipFamily": TARGETS[env]["chip"], "parts": entries})
    manifest = {"name": "MELOPHOS hub", "version": version, "new_install_prompt_erase": True, "builds": builds}
    write(out / "manifest.json", (json.dumps(manifest, indent=2) + "\n").encode())
    names = [p["path"] for b in builds for p in b["parts"]] + ["manifest.json"]
    # bytes with a bare newline, so the file is the same on every system and `shasum -c` reads it anywhere
    write(out / "SHA256SUMS", "".join(f"{sha256(out / n)}  {n}\n" for n in names).encode())
    return manifest


def hint(env: str, source: Path, boot_app0: Path) -> str:
    if source == boot_app0:
        return "it comes with PlatformIO's framework-arduinoespressif32 package, which pio run installs. Set PLATFORMIO_CORE_DIR if PlatformIO keeps its packages elsewhere"
    return f"run pio run -e {env} first or point --build-dir at the folder that holds its images"


def write(path: Path, data: bytes) -> None:
    # a new file renamed over the name: a symlink there is replaced, never followed
    fd, temporary = tempfile.mkstemp(dir=path.parent, prefix=f".{path.name}.")
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(data)
        os.chmod(temporary, 0o644)
        os.replace(temporary, path)
    except BaseException:
        Path(temporary).unlink(missing_ok=True)
        raise


def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--version", required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--build-dir", type=Path, default=BUILD_DIR, help="the folder that holds one folder of images for each environment")
    args = parser.parse_args()
    build(args.version, args.out, build_dir=args.build_dir)
    print(f"wrote {args.out}/manifest.json and SHA256SUMS. Copy index.html, style.css and vendor/ next to them and serve the folder over https")
    return 0


if __name__ == "__main__":
    sys.exit(main())
