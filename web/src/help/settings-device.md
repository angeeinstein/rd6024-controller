# Settings: Device and firmware

The controller itself: its firmware and how to update it, the admin PIN, the simulated supply, the backup of its settings, a restart, and its health.

## What the page shows

* **Device and firmware:** the firmware version and build, the firmware slot it runs from (the controller has two; an update goes into the other one), the version of this web page, the chip with its flash and PSRAM, the ESP-IDF version, the device ID, its name on the network (for example `rd6024-1a2b3c.local`) and how long it has been running.
* **Firmware update**, **Security**, **Simulated supply**, **Configuration and restart** and **Health**, below.

## Update the firmware from a file

An update replaces the firmware and this web page together. Settings are kept.

1. Switch the output off: while the file is sent, the controller answers nothing else, so STOP from this page cannot reach it. It refuses an update while the output is on, or while a charge, a program or constant power runs. (The STOP button on the controller's case still works.)
2. Download the new `.bin` file (for example from the project’s releases). Keep a backup of the settings first (below).
3. Drop it on the box, or tap **Choose file**. Only a file ending in `.bin` is taken.
4. Tap **Install file** and confirm; enter the admin PIN if asked.
5. Wait: the bar shows the upload (it may take at most 120 s), then the controller checks the file, restarts, and this page reloads by itself once it answers again.

**Check for updates** asks GitHub for a newer release (at most about a minute). If there is one, **Install** downloads and installs it the same way, with the same conditions; **What is new** opens its release page. If a release has no file the controller can install by itself, open its release page, download the `.bin` and install the file.

**Offer pre-releases** is off by default. A pre-release is a version that is published but may not have been tested on a real supply yet. With the switch on, the check offers the highest version, pre-release or not, and says which it is. Leave it off unless you want to help testing: if a pre-release crashes after it has started, you may need the USB cable to install another version. Switching it off does not go back to an older version; to do that, install its `.bin` file.

If the new firmware does not start, the controller goes back to the old one by itself.

## What you see and what to do

| What you see | What to do |
|---|---|
| “The output is on. Switch it off before uploading firmware …” | Switch the output off, then install again. |
| “A charge is running …” or “A program or constant power is running …”, or “… Stop it first.” | Stop the charge, the program or constant power first: the controller restarts during an update. |
| “Choose the firmware file: it ends in .bin …” | You chose another file. Choose the `.bin`. |
| “This is not an RD6024 controller build …”, “The image is damaged or not a valid build.” | The file is not firmware for this controller, or it is damaged. Download it again. |
| “The upload took longer than 120 s.” | The Wi-Fi is too slow or was interrupted. Move closer and try again; the old firmware keeps running. |
| “The controller could not reach … GitHub” | The controller has no internet. Check its Wi-Fi, or install a downloaded file instead. |
| “The controller did not come back within 2 minutes.” | Check its power and that this device is on the same Wi-Fi (or on the controller's access point), then reload. If the new firmware fails to start, the controller goes back to the old one by itself. |
| *Last crash* is not “none” | Note the text and report it; the controller restarted after a fault. |

## Security

*Security*:

* **Ask for the admin PIN** is off on a new controller: then nothing asks for a PIN, and anyone who can open this page can change every setting. Switch it on when others share the network. Switching it on asks for a new PIN (4 to 12 digits, not 1234) twice; it then protects the limits, Wi-Fi, firmware updates, restore, restart, the simulated supply, the instrument interfaces, MQTT and notifications. Switching it off asks for the PIN once more. A controller that had a PIN of its own before this switch existed keeps it on.
* **Change PIN** (while the PIN is on) asks for the current PIN and the new one twice; other open admin sessions end. There is no way to read the PIN back, so keep it somewhere safe.
* The access point's factory password: until it is changed, a reminder is shown here and under the **⋯** menu. It is changed on [Settings: Wi-Fi](help:settings-wifi).

Reading never needs the PIN. More: [Getting started](help:overview).

## Configuration and restart

**Download backup** saves the controller's settings as a JSON file, without any password or secret (and without the MQTT broker's CA certificate): your limits, the presets' names, the clock's settings, the simulated supply, the baud rate, the instrument interfaces, MQTT and notifications, and the names of the saved Wi-Fi networks. The ntfy topic and the webhook address are in it only while admin is unlocked, because each is the key to your messages. *Offer pre-releases* is not in it, so a restore never switches it on. Keep a backup before an update.

**Restore from a file** puts them back (admin PIN; it asks first). It restores the limits, the presets' names, the baud rate, the supply clock's settings and time zone, and the simulated supply, then the interfaces, MQTT and notifications, and the *Also answer as rd6024.local* choice. It does **not** add Wi-Fi networks (the backup has no passwords), and passwords, tokens and secrets that are not in the file stay as they are on this controller. The output is not changed. If one part is refused, the restore stops there with the reason, and the parts before it are already restored.

**Restart** restarts the controller (admin PIN; the page refuses it while a charge, a program or constant power runs). The page reconnects by itself after about 10 s. The supply keeps its output and setpoints meanwhile.

## Simulated supply

For trying things out without a supply: the controller simulates one. The **SIM** badge in the status bar shows it is on. Choose the model to simulate (RD6006 to RD6030) and the load:

* **Resistor:** a resistor of the given ohms on the output (0.01 Ω to 1,000,000 Ω; 10 Ω at first).
* **Battery:** a battery of the chosen profile, number of cells (1 to 64), capacity (up to 10000 Ah) and charge (0 to 100 %), with or without the temperature probe. The Battery screen can then check and charge it, so a charge can be tried from start to end without a battery. The simulated battery charges much faster than a real one; its voltages follow the profile's resting-voltage table, so the check and the phases behave as they would.

**Simulate** switches to it (it asks first), **Apply** changes the load, **Use the real supply** switches back. The real supply keeps its last setpoints and output meanwhile and gets only STOP: a STOP is sent to it as well. Switching or changing the simulated supply needs the admin PIN, and is refused while a charge, a program or constant power owns the output; switching it on is also refused while the real output is on or not known.

## Health

For finding problems: why the controller last started, how often it has started, the last crash (with its backtrace), the free memory, how long each stage of the start took, and, behind **Show tasks**, each task's free stack, core and priority. **Refresh** reads it again.
