# PlatformIO upload hook for the owner's serial monitor: it frees the serial port while flashing.
#
# Before an upload this sends "release" to the monitor's remote control (UDP 127.0.0.1:47811) and
# waits 0.5 s for it to close the port; afterwards it sends "resume". In the monitor, enable
# "Options -> Remote control". Without a monitor listening, the messages go nowhere and the upload
# runs as before.
#
# "resume" is also sent when the upload fails (at exit), so the monitor never stays released. It is
# sent once either way.
#
# Used by platformio.ini and tools/esp32_bridge/platformio.ini (extra_scripts).
Import("env")  # noqa: F821  (provided by PlatformIO)
import atexit
import socket
import time

_PORT = 47811
_released = False


def _send(msg):
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.sendto(msg.encode(), ("127.0.0.1", _PORT))
        s.close()
    except OSError:
        pass


def _resume():
    global _released
    if _released:
        _released = False
        _send("resume")


def _before_upload(source, target, env):
    global _released
    _send("release")
    _released = True
    atexit.register(_resume)  # a failed upload ends the run without the post action
    time.sleep(0.5)  # give the monitor time to close the port


def _after_upload(source, target, env):
    _resume()


env.AddPreAction("upload", _before_upload)  # noqa: F821
env.AddPostAction("upload", _after_upload)  # noqa: F821
