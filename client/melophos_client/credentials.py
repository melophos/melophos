"""The hub's identity on disk, so the simulator keeps its pairing between runs."""

import contextlib
import json
import os
import re
import tempfile
import time
from dataclasses import asdict, dataclass
from pathlib import Path

# a copy left by a save cut short is removed once nothing has written to it for this long, so a save running
# at the same moment keeps its own
STALE_COPY_S = 60.0


@dataclass
class Credentials:
    server: str
    device_id: str
    device_secret: str
    boot: int = 0

    def save(self, path: Path) -> None:
        """Writes the credential so that the file is always whole and owner-only. The secret is shown only
        once, so a failed write must never leave the old file empty."""
        # a link is refused, since writing through it would put the secret wherever the link points. anything
        # other than a plain file is refused too: opening a pipe to write waits for a reader for ever
        if path.is_symlink():
            raise PermissionError(f"{path} is a symbolic link: give the credentials file's real path")
        if path.exists() and not path.is_file():
            raise PermissionError(f"{path} is not a regular file: give the credentials file's real path")
        _remove_stale_copies(path)
        # a new file beside the old one, made owner-only and exclusive from its first byte (mkstemp), then
        # moved over the path in one step. the move replaces the name itself, even a link that appeared since
        # the check. it never writes through a link
        fd, temporary = tempfile.mkstemp(prefix=f".{path.name}.", suffix=".tmp", dir=path.parent)
        try:
            with os.fdopen(fd, "w") as handle:
                json.dump(asdict(self), handle)
                handle.flush()
                os.fsync(handle.fileno())
            os.replace(temporary, path)
        except BaseException:
            Path(temporary).unlink(missing_ok=True)
            raise
        _sync_folder(path.parent)

    @classmethod
    def load(cls, path: Path) -> "Credentials":
        # opening a pipe to read waits for a writer for ever, so anything other than a plain file is refused,
        # as it is when saving
        if path.exists() and not path.is_file():
            raise PermissionError(f"{path} is not a regular file: give the credentials file's real path")
        data = json.loads(path.read_text())
        return cls(
            server=str(data["server"]),
            device_id=str(data["device_id"]),
            device_secret=str(data["device_secret"]),
            boot=int(data.get("boot", 0)),
        )


def _remove_stale_copies(path: Path) -> None:
    """A crash in the middle of a save leaves its copy beside the file: owner-only, but holding part of the
    secret. Only names of the exact form mkstemp gives a copy of this file are removed."""
    copy = re.compile(rf"\.{re.escape(path.name)}\.[a-z0-9_]{{8}}\.tmp")
    now = time.time()
    try:
        entries = list(os.scandir(path.parent))
    except OSError:
        return
    for entry in entries:
        if not copy.fullmatch(entry.name):
            continue
        # a copy that cannot be read or removed now is tried again at the next save
        with contextlib.suppress(OSError):
            if entry.is_file(follow_symlinks=False) and now - entry.stat().st_mtime > STALE_COPY_S:
                os.unlink(entry.path)


def _sync_folder(folder: Path) -> None:
    """Makes the move itself survive a power cut where the system allows a folder to be synced."""
    if not hasattr(os, "O_DIRECTORY"):
        return
    try:
        fd = os.open(folder, os.O_RDONLY | os.O_DIRECTORY)
    except OSError:
        return
    try:
        os.fsync(fd)
    except OSError:
        pass
    finally:
        os.close(fd)
