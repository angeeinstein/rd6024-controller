# Settings: Supply

What the supply is and how it is set up. Everything here is read from the supply and written to it.

## Edit a preset

1. In **Presets M1–M9**, tap **Edit** next to the preset.
2. Enter voltage, current, over-voltage protection (OVP) and over-current protection (OCP). A name is optional; the controller keeps it, because the supply only stores numbers.
3. Tap **Save**.
4. **Recall** loads the preset’s voltage and current, through the controller’s limits like any other setpoint.

## What you see and what to do

| What you see | What to do |
|---|---|
| “The supply is not answering right now” | Check the cable and that the supply’s interface menu says TTL. Values may be old. |
| Timeouts counting up under *Modbus statistics* | A few are normal. Many mean a loose cable or the wrong baud rate; the controller slows down by itself. |
| Calibration values | Read only. Tap **Save a copy** and keep the file: it is this unit’s factory fine-tuning. |
| A setting is missing | Only settings whose registers are known are shown. More come as they are found. |

The **clock** of the supply follows the controller’s by itself; **Sync** sets it at once.
