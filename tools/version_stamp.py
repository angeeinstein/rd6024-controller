# PlatformIO pre-build step: makes a new FIRMWARE_VERSION reach the image header.
#
# CMakeLists.txt reads the version from src/version.h into the image header, but PlatformIO runs
# CMake again only when CMakeLists.txt or the sdkconfig changed. Without this step a build after a
# version change keeps the old number in the header. A clean build (CI) is not affected.
#
# Wired up via `extra_scripts = pre:tools/version_stamp.py`.

Import("env")  # noqa: F821  (PlatformIO SCons environment)

import os

cache = os.path.join(env.subst("$BUILD_DIR"), "CMakeCache.txt")  # noqa: F821
version = os.path.join(env.subst("$PROJECT_DIR"), "src", "version.h")  # noqa: F821
if os.path.isfile(cache) and os.path.getmtime(version) > os.path.getmtime(cache):
    print("version_stamp: src/version.h changed, configuring again")
    os.remove(cache)
