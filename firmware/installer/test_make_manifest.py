import hashlib
import json
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

# importable whether the run starts in installer/ or in firmware/ (python -m unittest installer/test_make_manifest.py)
sys.path.insert(0, str(Path(__file__).resolve().parent))
import make_manifest  # noqa: E402


class ManifestTests(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.tmp)
        self.builds = self.tmp / "builds"
        for env in make_manifest.TARGETS:
            (self.builds / env).mkdir(parents=True)
            for name in ("bootloader.bin", "partitions.bin", "firmware.bin"):
                (self.builds / env / name).write_bytes(f"{env} {name}".encode())
        self.boot_app0 = self.tmp / "boot_app0.bin"
        self.boot_app0.write_bytes(b"b")

    def test_offsets_match_the_partition_table(self):
        manifest = make_manifest.build("0.1.0", self.tmp / "out", self.boot_app0, self.builds)
        by_chip = {b["chipFamily"]: {p["path"].rsplit("-", 1)[-1]: p["offset"] for p in b["parts"]} for b in manifest["builds"]}
        self.assertEqual(by_chip["ESP32-S3"]["bootloader.bin"], 0x0)
        self.assertEqual(by_chip["ESP32"]["bootloader.bin"], 0x1000)
        for chip in by_chip.values():
            self.assertEqual(chip["partitions.bin"], 0x8000)
            self.assertEqual(chip["boot_app0.bin"], 0xE000)
            self.assertEqual(chip["firmware.bin"], 0x10000)
        written = json.loads((self.tmp / "out/manifest.json").read_text())
        self.assertEqual(written, manifest)

    def test_a_missing_image_stops_the_build_before_anything_is_written(self):
        # the last image of the last build, so a script that copied as it went would already have written the first one
        (self.builds / "esp32-bringup-release/firmware.bin").unlink()
        out = self.tmp / "out"
        with self.assertRaises(SystemExit) as stop:
            make_manifest.build("0.1.0", out, self.boot_app0, self.builds)
        self.assertIn("esp32-bringup-release/firmware.bin", str(stop.exception.code))
        self.assertIn("pio run -e esp32-bringup-release", str(stop.exception.code))
        self.assertEqual(list(out.iterdir()) if out.exists() else [], [])

    def test_a_missing_boot_app0_points_at_the_framework_and_not_at_a_build(self):
        self.boot_app0.unlink()
        with self.assertRaises(SystemExit) as stop:
            make_manifest.build("0.1.0", self.tmp / "out", self.boot_app0, self.builds)
        message = str(stop.exception.code)
        self.assertIn(str(self.boot_app0), message)
        self.assertIn("framework-arduinoespressif32", message)
        self.assertNotIn("pio run -e", message)

    def test_a_bad_version_is_refused(self):
        # a version that only starts like 0.1.0 is as wrong as one that does not
        for version in ("latest", "", "1.2", "v1.2.3", "1.2.3-rc1", "1.2.3.4", "1.2.3\n", " 1.2.3"):
            with self.subTest(version=version), self.assertRaises(SystemExit):
                make_manifest.build(version, self.tmp / "out", self.boot_app0, self.builds)
        self.assertFalse((self.tmp / "out").exists())

    def test_the_manifest_asks_before_erasing(self):
        # ESP Web Tools erases a board without Improv unless the manifest asks, which would wipe saved profiles
        manifest = make_manifest.build("0.1.0", self.tmp / "out", self.boot_app0, self.builds)
        written = json.loads((self.tmp / "out/manifest.json").read_text())
        for m in (manifest, written):
            self.assertIs(m["new_install_prompt_erase"], True)
            self.assertEqual(m["name"], "MELOPHOS hub")
            self.assertEqual(m["version"], "0.1.0")

    def test_a_symlink_in_the_output_folder_is_replaced_and_never_written_through(self):
        out = self.tmp / "out"
        out.mkdir()
        elsewhere = self.tmp / "elsewhere.txt"
        elsewhere.write_bytes(b"keep me")
        for name in ("manifest.json", "SHA256SUMS", "esp32-s3-release-firmware.bin"):
            (out / name).symlink_to(elsewhere)
        make_manifest.build("0.1.0", out, self.boot_app0, self.builds)
        self.assertEqual(elsewhere.read_bytes(), b"keep me")
        for name in ("manifest.json", "SHA256SUMS", "esp32-s3-release-firmware.bin"):
            self.assertFalse((out / name).is_symlink(), name)
        self.assertEqual((out / "esp32-s3-release-firmware.bin").read_bytes(), b"esp32-s3-release firmware.bin")

    def test_the_release_builds_are_packed_and_never_the_development_ones(self):
        self.assertEqual(set(make_manifest.TARGETS), {"esp32-s3-release", "esp32-bringup-release"})
        # a development build sitting next to the release one must not be picked up
        for env in ("esp32-s3", "esp32-bringup"):
            (self.builds / env).mkdir()
            for name in ("bootloader.bin", "partitions.bin", "firmware.bin"):
                (self.builds / env / name).write_bytes(b"development")
        manifest = make_manifest.build("0.1.0", self.tmp / "out", self.boot_app0, self.builds)
        for build in manifest["builds"]:
            for part in build["parts"]:
                self.assertTrue(part["path"].startswith(("esp32-s3-release-", "esp32-bringup-release-")), part["path"])
                self.assertNotEqual((self.tmp / "out" / part["path"]).read_bytes(), b"development")
        firmware = {b["chipFamily"]: (self.tmp / "out" / b["parts"][-1]["path"]).read_bytes() for b in manifest["builds"]}
        self.assertEqual(firmware["ESP32-S3"], b"esp32-s3-release firmware.bin")
        self.assertEqual(firmware["ESP32"], b"esp32-bringup-release firmware.bin")

    def test_checksums_cover_every_image_and_the_manifest(self):
        out = self.tmp / "out"
        manifest = make_manifest.build("0.1.0", out, self.boot_app0, self.builds)
        # read as bytes: every line is 64 hex digits, two spaces and a name, ended by a bare newline. a carriage return
        # would break `shasum -a 256 -c` and `sha256sum -c` while a text read hides it
        raw = (out / "SHA256SUMS").read_bytes()
        self.assertTrue(raw.endswith(b"\n"))
        lines = raw[:-1].split(b"\n")
        for line in lines:
            self.assertRegex(line, rb"^[0-9a-f]{64}  [A-Za-z0-9._-]+$")
        sums = {name.decode(): digest.decode() for digest, name in (line.split(b"  ", 1) for line in lines)}
        expected = {p["path"] for b in manifest["builds"] for p in b["parts"]} | {"manifest.json"}
        self.assertEqual(set(sums), expected)
        self.assertEqual(len(lines), len(expected))
        for name, digest in sums.items():
            self.assertEqual(digest, hashlib.sha256((out / name).read_bytes()).hexdigest(), name)
        # the check the page tells people to run, where the tool is installed
        if shutil.which("shasum"):
            done = subprocess.run(["shasum", "-a", "256", "-c", "SHA256SUMS"], cwd=out, capture_output=True, text=True)
            self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
            self.assertEqual(len(re.findall(r": OK$", done.stdout, re.M)), len(expected))


if __name__ == "__main__":
    unittest.main()
