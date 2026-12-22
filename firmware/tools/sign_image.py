"""Signs a firmware image for the hub's Wi-Fi update.

    python tools/sign_image.py keygen --secret ~/melophos-update.key --public update.pub
    python tools/sign_image.py version --image IMAGE
    python tools/sign_image.py sign --key ~/melophos-update.key --image IMAGE --version N --board s3 --out dist/

IMAGE is the firmware.bin of a release build made with MELOPHOS_ENABLE_OTA and
the real include/secrets.h. The default environments leave the update code
out, so a hub that installed one of their images could not take another update.

N is the version the image carries, which `version` prints. It is
MELOPHOS_VERSION_NUMBER from include/melophos_config.h: major x 10000 +
minor x 100 + patch, so 0.1.0 is 100, 0.1.1 is 101 and 1.2.3 is 10203. Every
image holds the text MELOPHOS-VERSION-NUMBER:<n>; (src/ota_esp.cpp). `sign`
refuses any other number, an image with no marker and one with two different
ones: a mismatch would make the hub record a rollback that never happened.

The manifest layout is documented in lib/ota/ota.h. The secret key is 32
random bytes in a file you keep OUTSIDE this repository: keygen refuses to
write it anywhere inside a git work tree and the tool never prints it. keygen
and sign need the `cryptography` package. version does not.
"""

from __future__ import annotations

import argparse
import hashlib
import os
import re
import struct
import sys
from pathlib import Path
from typing import TYPE_CHECKING

if TYPE_CHECKING:
    from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

BOARDS = {"s3": 1, "bringup": 2}
MANIFEST_FORMAT = 1
# the same text as MELOPHOS_VERSION_MARKER in lib/ota/ota.h. No leading zero: C reads a 0101 literal as octal
VERSION_MARKER = re.compile(rb"MELOPHOS-VERSION-NUMBER:([1-9][0-9]{0,9});")


def image_version(image: bytes) -> int:
    """The version compiled into the image. Refuses an image with no marker or with two that disagree."""
    found = {int(m.group(1)) for m in VERSION_MARKER.finditer(image)}
    if not found:
        raise ValueError("the image carries no MELOPHOS-VERSION-NUMBER marker, so its version cannot be checked")
    if len(found) > 1:
        raise ValueError(f"the image carries more than one version: {sorted(found)}")
    return found.pop()


def read(path: Path, what: str) -> bytes:
    try:
        return path.read_bytes()
    except OSError as e:
        raise ValueError(f"cannot read {what} {path}: {e.strerror or e}") from None


def inside_git_tree(path: Path) -> bool:
    for parent in [path.resolve().parent, *path.resolve().parents]:
        if (parent / ".git").exists():
            return True
    return False


def public_bytes(key: Ed25519PrivateKey) -> bytes:
    from cryptography.hazmat.primitives import serialization

    return key.public_key().public_bytes(serialization.Encoding.Raw, serialization.PublicFormat.Raw)


def keygen(secret: Path, public: Path) -> int:
    from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

    if inside_git_tree(secret):
        print("refusing to write a secret key inside a git work tree", file=sys.stderr)
        return 2
    seed = os.urandom(32)
    try:
        fd = os.open(secret, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    except FileExistsError:
        print("refusing to overwrite the secret key file given with --secret: it already exists", file=sys.stderr)
        return 2
    with os.fdopen(fd, "wb") as f:
        f.write(seed)
    public.write_bytes(public_bytes(Ed25519PrivateKey.from_private_bytes(seed)))
    # only the public file is named: nothing about the secret key, not even where it was written, reaches the output
    print(f"wrote {public} (32 bytes, safe to publish). The secret key went to the file given with --secret")
    return 0


def build_manifest(key: Ed25519PrivateKey, image: bytes, version: int, board: int) -> bytes:
    if not 0 < version < 2**32:
        raise ValueError("version must be a positive 32 bit integer")
    if not image:
        raise ValueError("the image is empty")
    carried = image_version(image)
    if carried != version:
        raise ValueError(f"the image was built as version {carried}, not {version}: rebuild it or sign it as {carried}")
    body = b"MLPH" + struct.pack("<BBH", MANIFEST_FORMAT, board, 0) + struct.pack("<II", version, len(image))
    body += hashlib.sha512(image).digest()
    assert len(body) == 80
    return body + key.sign(body)


def sign(key_path: Path, image_path: Path, version: int, board: str, out: Path) -> int:
    from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

    try:
        # the key file is named in no message: only whether it could be read
        try:
            seed = key_path.read_bytes()
        except OSError:
            raise ValueError("cannot read the key file given with --key") from None
        if len(seed) != 32:
            raise ValueError("the key file must hold exactly 32 bytes")
        image = read(image_path, "the image")
        manifest = build_manifest(Ed25519PrivateKey.from_private_bytes(seed), image, version, BOARDS[board])
    except ValueError as e:
        print(f"refusing to sign: {e}", file=sys.stderr)
        return 2
    out.mkdir(parents=True, exist_ok=True)
    (out / "manifest.bin").write_bytes(manifest)
    (out / "image.bin").write_bytes(image)
    print(f"signed {len(image)} bytes as version {version} for {board}")
    return 0


def version_of(image_path: Path) -> int:
    try:
        print(image_version(read(image_path, "the image")))
    except ValueError as e:
        print(e, file=sys.stderr)
        return 2
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="command", required=True)
    gen = sub.add_parser("keygen")
    gen.add_argument("--secret", type=Path, required=True)
    gen.add_argument("--public", type=Path, required=True)
    sg = sub.add_parser("sign")
    sg.add_argument("--key", type=Path, required=True)
    sg.add_argument("--image", type=Path, required=True)
    sg.add_argument("--version", type=int, required=True)
    sg.add_argument("--board", choices=sorted(BOARDS), required=True)
    sg.add_argument("--out", type=Path, required=True)
    ver = sub.add_parser("version", help="print the version an image carries")
    ver.add_argument("--image", type=Path, required=True)
    args = parser.parse_args()
    if args.command == "keygen":
        return keygen(args.secret, args.public)
    if args.command == "version":
        return version_of(args.image)
    return sign(args.key, args.image, args.version, args.board, args.out)


if __name__ == "__main__":
    sys.exit(main())
