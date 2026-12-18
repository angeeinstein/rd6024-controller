# Settings: Device and firmware

## Update the firmware from a file

1. Switch the output off: while the file is sent, STOP over the network cannot reach the controller, so it refuses an update with the output on.
2. Download the new `.bin` file (for example from the project’s releases).
3. Drop it on the box, or tap **Choose file**.
4. Tap **Install file** and confirm; enter the admin PIN if asked.
5. Wait: the bar shows the upload (up to about two minutes), then the controller restarts and this page reloads by itself.

**Check for updates** asks GitHub for a newer release; **Install** downloads and installs it the same way. If a release has no file the controller can install by itself, open its release page, download the `.bin` and install the file.

## What you see and what to do

| What you see | What to do |
|---|---|
| “Switch the output off before updating” | Switch the output off, then install again. |
| “A charge or sequence controls the output” | Stop it first: the controller restarts during an update. |
| “The controller could not reach … GitHub” | The controller has no internet. Check its Wi-Fi, or install a downloaded file instead. |
| “The controller did not come back within 2 minutes” | Check its power and Wi-Fi, then reload. If the new firmware fails to start, the controller goes back to the old one by itself. |
| *Last crash* is not “none” | Note the text and report it; the controller restarted after a fault. |

## Security

*Security* shows whether the factory admin PIN (1234) and the access point's factory password are still in use. Until both are changed, a reminder is shown here and under the **⋯** menu. **Change PIN** asks for the current PIN and the new one (4 to 12 digits) twice. Other open admin sessions end.

## Backup and restore

**Download backup** saves all settings without passwords. **Restore from a file** puts them back (admin PIN).

## Simulated supply

For trying things out without a supply: the controller simulates one. The **SIM** badge in the status bar shows it is on.

* **Resistor:** a resistor of the given ohms on the output.
* **Battery:** a battery of the chosen profile, number of cells, capacity and charge (in %), with or without the temperature probe. The Battery screen can then check and charge it, so a charge can be tried from start to end without a battery. The simulated battery charges much faster than a real one; its voltages follow the profile's resting-voltage table, so the check and the phases behave as they would.

Changing the simulated load is refused while a charge runs. It needs the admin PIN.
