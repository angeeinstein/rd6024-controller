# Settings: Device and firmware

## Update the firmware from a file

1. Download the new `.bin` file (for example from the project’s releases).
2. Drop it on the box, or tap **Choose file**.
3. Tap **Install file** and confirm; enter the admin PIN if asked.
4. Wait: the bar shows the upload, then the controller restarts and this page reloads by itself (about a minute).

**Check for updates** asks GitHub for a newer release; **Install** downloads and installs it the same way. If a release has no file the controller can install by itself, open its release page, download the `.bin` and install the file.

## What you see and what to do

| What you see | What to do |
|---|---|
| “A charge or sequence controls the output” | Stop it first: the controller restarts during an update. |
| “The controller could not reach … GitHub” | The controller has no internet. Check its Wi-Fi, or install a downloaded file instead. |
| “The controller did not come back within 2 minutes” | Check its power and Wi-Fi, then reload. If the new firmware fails to start, the controller goes back to the old one by itself. |
| *Last crash* is not “none” | Note the text and report it; the controller restarted after a fault. |

## Security

*Security* shows whether the factory admin PIN (1234) and the access point's factory password are still in use. Until both are changed, a reminder is shown here and under the **⋯** menu. **Change PIN** asks for the current PIN and the new one twice.

## Backup and restore

**Download backup** saves all settings without passwords. **Restore from a file** puts them back (admin PIN).

## Simulated supply

For trying things out without a supply: the controller simulates one, with a resistor as the load. The **SIM** badge in the status bar shows it is on.
