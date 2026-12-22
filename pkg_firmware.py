# PlatformIO post-build helper: after firmware.bin is built, copies it to
# ./dist/rd6024-controller-v<version>.bin (name and version from src/version.h), ready to upload in
# the web UI. It changes nothing about `pio run` or `pio run -t upload` (USB).
#
# It publishes nothing. Releases come from CI (tools/release.py, RELEASING.md).
#
# Wired up via `extra_scripts = post:pkg_firmware.py`.

Import("env")  # noqa: F821  (PlatformIO SCons environment)

import os
import re
import shutil


def _version_define(name):
    with open(os.path.join("src", "version.h"), encoding="utf-8") as f:
        m = re.search(r'#define\s+' + name + r'\s+"([^"]+)"', f.read())
    return m.group(1) if m else "unknown"


# Runs after firmware.bin is (re)built, i.e. only on a real compile.
def _post_build(*args, **kwargs):
    try:
        src_bin = os.path.join(env.subst("$BUILD_DIR"), "firmware.bin")  # noqa: F821
        os.makedirs("dist", exist_ok=True)
        dst = os.path.join("dist", "%s-v%s.bin" % (_version_define("FIRMWARE_NAME"), _version_define("FIRMWARE_VERSION")))
        shutil.copyfile(src_bin, dst)
        print("pkg_firmware: OTA image -> %s" % dst)
    except Exception as e:  # a convenience step must never fail the build
        print("pkg_firmware: dist copy skipped (%s)" % e)


env.AddPostAction("$BUILD_DIR/firmware.bin", _post_build)  # noqa: F821
