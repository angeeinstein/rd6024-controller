"""Tests for release.py: the version check and the pre-release, in small git repositories made
here. Nothing is published: `gh` is never run. Run from the repository root:

    python -m unittest discover -s tools/tests -v
"""

import io
import os
import struct
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
from unittest import mock

TOOLS = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
sys.path.insert(0, os.path.abspath(TOOLS))

import release  # noqa: E402

TOKEN = "RDC1-test"


def image(version: str, token: str = TOKEN) -> bytes:
    head = bytes([0xE9]) + bytes(31)
    desc = struct.pack("<I12x32s", release.APP_DESC_MAGIC, version.encode())
    return head + desc + bytes(64) + token.encode()


class ReleaseTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.git("init", "-q")
        self.write("src/ota_token.h", f'#define OTA_UPDATE_TOKEN "{TOKEN}"\n')
        self.write("docs/PLAN.md", "plan\n")
        self.version("0.1.1", "- First notes.")

    def git(self, *args):
        cfg = ["-c", "user.name=t", "-c", "user.email=t@example.com", "-c", "commit.gpgsign=false",
               "-c", "tag.gpgsign=false", "-c", "core.autocrlf=false"]
        subprocess.run(["git", *cfg, *args], cwd=self.root, check=True, capture_output=True)

    def write(self, name, text):
        f = self.root / name
        f.parent.mkdir(parents=True, exist_ok=True)
        f.write_text(text, encoding="utf-8")
        self.git("add", "-A")
        self.git("commit", "-q", "--allow-empty", "-m", name)

    def version(self, version, notes=None):
        self.write("src/version.h", '#define FIRMWARE_NAME "rd6024-controller"\n'
                                    f'#define FIRMWARE_VERSION "{version}"\n')
        if notes is not None:
            self.write("CHANGELOG.md", f"# Changelog\n\n## [Unreleased]\n\n## [{version}] - 2026-12-22\n\n"
                                       f"### Fixed\n{notes}\n\n## [0.0.9] - 2026-01-01\n- Old.\n")

    def refused(self, text):
        with self.assertRaisesRegex(release.ReleaseError, text):
            release.check(self.root)

    def test_first_version_is_due(self):
        self.assertEqual(release.check(self.root), ("0.1.1", True))

    def test_docs_only_change_publishes_nothing(self):
        self.git("tag", "v0.1.1")
        self.write("docs/PLAN.md", "plan 2\n")
        self.assertEqual(release.check(self.root), ("0.1.1", False))
        with mock.patch.object(release, "release_command") as command:
            self.assertIn("nothing to publish", release.publish(self.root, self.root / "missing.bin"))
        command.assert_not_called()

    def test_forgotten_version_is_refused(self):
        self.git("tag", "v0.1.1")
        for name in ("src/main.cpp", "web/src/App.tsx", "sdkconfig.defaults.esp32s3"):
            with self.subTest(name):
                self.write(name, "changed\n")
                self.refused("already released, but the firmware has changed")
                self.git("reset", "-q", "--hard", "HEAD~1")

    def test_forgotten_version_while_the_last_one_is_not_published_yet(self):
        # No tag: 0.1.1 is merged, but its release is still being made.
        self.git("branch", "base")
        self.write("docs/PLAN.md", "plan 2\n")
        self.assertEqual(release.check(self.root, "base"), ("0.1.1", True))
        self.write("src/main.cpp", "changed\n")
        with self.assertRaisesRegex(release.ReleaseError, r"changes \(src/main.cpp\), but the version stays 0.1.1"):
            release.check(self.root, "base")
        self.version("0.1.2", "- Notes.")
        self.assertEqual(release.check(self.root, "base"), ("0.1.2", True))

    def test_going_back_to_a_released_version_needs_a_new_number(self):
        self.git("tag", "v0.1.1")
        self.version("0.1.2", "- Bad.")
        self.git("tag", "v0.1.2")
        self.version("0.1.1", "- Back.")
        with self.assertRaisesRegex(release.ReleaseError, "lower than v0.1.2, which is already released"):
            release.check(self.root)
        # The same while 0.1.2 is merged but not published yet.
        self.git("tag", "-d", "v0.1.2")
        with self.assertRaisesRegex(release.ReleaseError, "lower than 0.1.2, the version it replaces"):
            release.check(self.root, "HEAD~2")

    def test_version_must_go_up(self):
        self.git("tag", "v0.1.10")
        self.version("0.1.9", "- Notes.")
        self.refused("lower than v0.1.10")
        self.version("0.1.11", "- Notes.")
        self.assertEqual(release.check(self.root), ("0.1.11", True))

    def test_version_needs_notes_and_the_right_form(self):
        self.version("0.1.2")
        self.refused(r"no notes under '## \[0.1.2\]'")
        self.version("0.1.2-beta", "- Notes.")
        self.refused("not of the form")

    def test_changelog_section(self):
        text = (self.root / "CHANGELOG.md").read_text(encoding="utf-8")
        self.assertEqual(release.changelog_section(text, "0.1.1"), "### Fixed\n- First notes.")
        self.assertEqual(release.changelog_section(text, "0.0.9"), "- Old.")
        self.assertEqual(release.changelog_section(text, "0.1.2"), "")

    def test_image(self):
        release.check_image(image("0.1.1"), "0.1.1", TOKEN)
        for data, text in ((image("0.1.0"), "version 0.1.0, not 0.1.1"),
                           (image("0.1.1", ""), "OTA token"),
                           (b"not an image", "not an ESP32"),
                           (bytes([0xE9]) + bytes(200), "no app description")):
            with self.subTest(text), self.assertRaisesRegex(release.ReleaseError, text):
                release.check_image(data, "0.1.1", TOKEN)

    def test_publishes_a_prerelease_with_the_name_the_device_wants(self):
        # A stand-in for gh that prints its arguments, the asset's size and the notes.
        fake = ("import os,sys; a=sys.argv[1:]; "
                "print(a[0], os.path.basename(a[1]), os.path.getsize(a[1]), open(a[2]).read())")
        real = release.release_command("v0.1.1", "x.bin", "n.md", "abc")
        self.assertIn("--prerelease", real)
        self.assertEqual(real[real.index("--target") + 1], "abc")
        bin_path = self.root / "firmware.bin"
        bin_path.write_bytes(image("0.1.1"))
        with mock.patch.object(release, "release_command",
                               lambda tag, asset, notes, sha: [sys.executable, "-c", fake, tag, asset, notes]):
            out = release.publish(self.root, bin_path)
        self.assertIn(f"v0.1.1 rd6024-controller-v0.1.1.bin {len(image('0.1.1'))} ### Fixed", out)

    def test_exit_codes(self):
        with redirect_stdout(io.StringIO()) as out, redirect_stderr(io.StringIO()) as err:
            self.assertEqual(release.main(["check"], self.root), 0)
            self.version("0.1")
            self.assertEqual(release.main(["check"], self.root), 1)
        self.assertIn("publishes it as a pre-release", out.getvalue())
        self.assertIn("not of the form", err.getvalue())


if __name__ == "__main__":
    unittest.main()
