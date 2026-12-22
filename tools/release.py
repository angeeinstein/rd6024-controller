#!/usr/bin/env python3
"""The release step of CI: one GitHub pre-release per firmware version (see RELEASING.md).

    python tools/release.py check                  is the version in order? (every pull request)
    python tools/release.py publish firmware.bin   publish it as a pre-release (CI, on main only)

The version is FIRMWARE_VERSION in src/version.h. A version is released when its git tag
v<version> exists.

check fails when
  - the version is already released but something that goes into the firmware image differs from
    that release: the version must be raised, or the change would never reach a release;
  - with --base <commit> (what the pull request merges into): the firmware differs from that commit
    but the version does not, also while the version in it is still waiting to be published;
  - the version is not released yet and is not higher than every released one, or CHANGELOG.md has
    no section for it (that section becomes the release notes).

publish runs the same check, looks into the image (it must carry this version and the project's OTA
token, or devices would refuse it) and creates the release, marked as a pre-release. The device's
update check asks GitHub for the latest full release, so it does not see a pre-release. A version
that is already released publishes nothing: that is a merge that did not touch the firmware.

Needs the full git history with tags. publish needs the GitHub CLI (gh) with a token that may write
the repository's contents. Python 3.9+, standard library only.
"""

import argparse
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import List, Optional, Sequence, Tuple

ROOT = Path(__file__).resolve().parent.parent

# Everything the firmware image is built from (git pathspecs). The profiles and programs are built
# in through generated files in src/, so src covers them.
FIRMWARE_PATHS = (
    "src",
    "web/src",
    "web/public",
    "web/index.html",
    "web/package.json",
    "web/package-lock.json",
    "web/vite.config.ts",
    "web/tsconfig*.json",
    "tools/embed_web.py",
    "CMakeLists.txt",
    "dependencies.lock",
    "partitions_ota.csv",
    "platformio.ini",
    "sdkconfig.defaults*",
)

VERSION_RE = re.compile(r"(0|[1-9]\d*)\.(0|[1-9]\d*)\.(0|[1-9]\d*)")

# esp_app_desc_t follows the image header (24 bytes) and the first segment's header (8 bytes).
APP_DESC_OFFSET = 32
APP_DESC_MAGIC = 0xABCD5432


class ReleaseError(Exception):
    """A problem with a plain sentence for the person reading the CI log."""


def git(root: Path, *args: str) -> str:
    p = subprocess.run(["git", *args], cwd=root, capture_output=True, text=True, encoding="utf-8")
    if p.returncode != 0:
        raise ReleaseError(f"git {args[0]} failed: {p.stderr.strip()}")
    return p.stdout


def define(root: Path, file: str, name: str) -> str:
    text = (root / file).read_text(encoding="utf-8")
    m = re.search(r'^#define\s+' + name + r'\s+"([^"]*)"', text, re.M)
    if not m:
        raise ReleaseError(f"{name} not found in {file}.")
    return m.group(1)


def parse_version(text: str) -> Optional[Tuple[int, int, int]]:
    m = VERSION_RE.fullmatch(text)
    return (int(m.group(1)), int(m.group(2)), int(m.group(3))) if m else None


def released_versions(root: Path) -> List[Tuple[int, int, int]]:
    tags = (t.strip() for t in git(root, "tag", "--list", "v*").splitlines())
    return sorted(v for v in (parse_version(t[1:]) for t in tags) if v)


def changelog_section(text: str, version: str) -> str:
    """The body under '## [<version>]', without the heading; '' when there is none."""
    m = re.search(r"^## \[" + re.escape(version) + r"\][^\n]*\n(.*?)(?=^## \[|\Z)", text, re.M | re.S)
    return m.group(1).strip() if m else ""


def firmware_changes(root: Path, since: str) -> str:
    """The firmware files that differ from a commit, for a sentence; '' when none do."""
    changed = [c for c in git(root, "diff", "--name-only", since, "HEAD", "--", *FIRMWARE_PATHS).split("\n") if c]
    more = f" and {len(changed) - 5} more" if len(changed) > 5 else ""
    return ", ".join(changed[:5]) + more


RAISE = "Raise FIRMWARE_VERSION in src/version.h and give the new version a section in CHANGELOG.md."


def check(root: Path, base: Optional[str] = None) -> Tuple[str, bool]:
    """(version, whether it is still to be released); raises when the version is not in order."""
    version = define(root, "src/version.h", "FIRMWARE_VERSION")
    number = parse_version(version)
    if number is None:
        raise ReleaseError(f'FIRMWARE_VERSION "{version}" is not of the form 1.2.3.')
    # Never downwards, not even back to a released version: devices only take a higher one, so going
    # back to older firmware needs a new version as well.
    released = released_versions(root)
    if released and number < released[-1]:
        newest = ".".join(str(n) for n in released[-1])
        raise ReleaseError(f"{version} is lower than v{newest}, which is already released. {RAISE}")
    if base:
        found = re.search(r'FIRMWARE_VERSION "([^"]*)"', git(root, "show", f"{base}:src/version.h"))
        before = parse_version(found.group(1)) if found else None
        if before and number < before:
            raise ReleaseError(f"{version} is lower than {found.group(1)}, the version it replaces. {RAISE}")
        changed = firmware_changes(root, base) if before == number else ""
        if changed:
            raise ReleaseError(f"The firmware changes ({changed}), but the version stays {version}. {RAISE}")
    if number in released:
        changed = firmware_changes(root, f"v{version}")
        if changed:
            raise ReleaseError(f"v{version} is already released, but the firmware has changed since ({changed}). {RAISE}")
        return version, False
    if not changelog_section((root / "CHANGELOG.md").read_text(encoding="utf-8"), version):
        raise ReleaseError(f"CHANGELOG.md has no notes under '## [{version}]'.")
    return version, True


def check_image(image: bytes, version: str, token: str) -> None:
    if len(image) < APP_DESC_OFFSET + 48 or image[0] != 0xE9:
        raise ReleaseError("The file is not an ESP32 firmware image.")
    if struct.unpack_from("<I", image, APP_DESC_OFFSET)[0] != APP_DESC_MAGIC:
        raise ReleaseError("The image has no app description.")
    raw = image[APP_DESC_OFFSET + 16:APP_DESC_OFFSET + 48]
    built = raw.split(b"\0")[0].decode("ascii", "replace")
    if built != version:
        raise ReleaseError(f"The image is version {built}, not {version}.")
    if token and token.encode("ascii") not in image:
        raise ReleaseError("The image lacks the project's OTA token: devices would refuse it.")


def release_command(tag: str, asset: str, notes_file: str, sha: str) -> List[str]:
    return ["gh", "release", "create", tag, asset, "--prerelease", "--target", sha,
            "--title", tag, "--notes-file", notes_file]


def publish(root: Path, image_path: Path) -> str:
    version, due = check(root)
    if not due:
        return f"v{version} is already released and the firmware has not changed: nothing to publish."
    check_image(image_path.read_bytes(), version, define(root, "src/ota_token.h", "OTA_UPDATE_TOKEN"))
    notes = changelog_section((root / "CHANGELOG.md").read_text(encoding="utf-8"), version)
    sha = git(root, "rev-parse", "HEAD").strip()
    with tempfile.TemporaryDirectory() as tmp:
        # The device looks for exactly this file name.
        name = define(root, "src/version.h", "FIRMWARE_NAME")
        asset = os.path.join(tmp, f"{name}-v{version}.bin")
        shutil.copyfile(image_path, asset)
        notes_file = os.path.join(tmp, "notes.md")
        Path(notes_file).write_text(notes + "\n", encoding="utf-8")
        p = subprocess.run(release_command(f"v{version}", asset, notes_file, sha), cwd=root,
                           capture_output=True, text=True, encoding="utf-8")
    if p.returncode != 0:
        raise ReleaseError(f"gh release create failed: {(p.stderr or p.stdout).strip()}")
    return f"Published v{version} as a pre-release: {p.stdout.strip()}"


def main(argv: Optional[Sequence[str]] = None, root: Path = ROOT) -> int:
    parser = argparse.ArgumentParser(description="Check the firmware version, or publish it as a pre-release.")
    sub = parser.add_subparsers(dest="command", required=True)
    chk = sub.add_parser("check", help="is the version in order?")
    chk.add_argument("--base", help="the commit the change merges into, e.g. origin/main")
    pub = sub.add_parser("publish", help="publish the version as a pre-release (CI, on main)")
    pub.add_argument("image", type=Path, help="the built firmware.bin")
    args = parser.parse_args(argv)
    try:
        if args.command == "publish":
            print(publish(root, args.image))
        else:
            version, due = check(root, args.base)
            print(f"v{version}: " + ("new, merging to main publishes it as a pre-release." if due
                                      else "already released, the firmware has not changed since."))
    except (ReleaseError, OSError) as e:
        print(f"release: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
