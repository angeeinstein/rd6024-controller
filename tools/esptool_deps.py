# PlatformIO pre-script: makes sure PlatformIO's Python has what esptool 4.8.1 needs.
#
# platformio.ini pins esptool 4.8.1 (tool-esptoolpy 1.40801.0) instead of the platform's 4.5.1,
# which is cut off by a watchdog reset when uploading over the ESP32-S3's native USB port. 4.8.1
# imports the Python package "intelhex" at start-up, also for making the firmware image, and the
# pinned platform (espressif32 6.7.0) does not install it; newer platforms do. This installs it
# once, into the same Python PlatformIO runs esptool with, and does nothing when it is there.
#
# Used by platformio.ini and tools/esp32_bridge/platformio.ini (extra_scripts, pre:).
Import("env")  # noqa: F821  (provided by PlatformIO)
import subprocess

_python = env.subst("$PYTHONEXE")  # noqa: F821
if subprocess.call([_python, "-c", "import intelhex"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL) != 0:
    print("esptool_deps: installing intelhex for esptool 4.8.1 (once)")
    if subprocess.call([_python, "-m", "pip", "install", "--quiet", "intelhex>=2.3,<3"]) != 0:
        raise SystemExit("esptool_deps: could not install intelhex; run: \"%s\" -m pip install intelhex" % _python)
