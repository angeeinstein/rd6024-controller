# Settings: Supply

What the supply is and how it is set up. Everything here is read from the supply and written to it; **Read again** reads it once more.

## What the page shows

* **Supply:** the model (with its id number), serial number, the supply's own firmware, and how the controller is connected (**TTL**, the cable to the supply's communication port, or **SIM** for the simulated supply).
* **Supply settings** (stored in the supply): the backlight (0 to 5), the buzzer, *Output on at power-up*, *Ask before recalling a preset* (“Take OK”), *Output on when recalling a preset* (“Take Out”), the boot logo and the language of its display. A change is written at once and confirmed with “Saved on the supply.”; if the supply refuses it, the page reads the settings again. *Output on at power-up* and *Output on when recalling a preset* cannot be switched on while STOP is latched, because they would switch the output on later.
* **Presets M1–M9:** voltage, current, OVP and OCP of each, with **Edit** and **Recall**.
* **Clock:** the supply's own clock.
* **Modbus statistics:** how well the link to the supply works.
* **Calibration** (read only).

Only settings whose registers are known are shown. More (the update rate, the supply's Max Power, the temperature unit, the battery cut-off values) appear once their registers are found on the real RD6024; until then they are never written.

## Edit a preset

1. In **Presets M1–M9**, tap **Edit** next to the preset.
2. Enter voltage, current, over-voltage protection (OVP) and over-current protection (OCP): all four, 0 or more. A name (up to 24 characters, fewer with accents or symbols) is optional; the controller keeps it, because the supply only stores numbers. The name shows on the preset's chip on the Control screen.
3. Tap **Save**.

The voltage and current of a preset must be within your limits in force (Settings › Limits), OVP and OCP within what the supply can take (62 V and 25.2 A on the RD6024). A refusal shows the controller's sentence in the dialog.

**Recall** loads the preset: its voltage and current, checked against the controller’s limits like any other setpoint, and its OVP and OCP, which are then in force. It switches the output on only when *Output on when recalling a preset* is on (that, too, is checked). Just after a preset was saved, recalling it waits until the supply has confirmed the new values (“… can be recalled once the supply has confirmed it”), so the controller checks exactly what will be recalled. A recall is refused like any setpoint while a charge or a program owns the output, in Local mode or while STOP is latched.

## What you see and what to do

| What you see | What to do |
|---|---|
| “The supply is not answering right now” | Check the cable and that the supply’s interface menu says TTL. Values may be old. |
| Timeouts counting up under *Modbus statistics* | A few are normal. Many mean a loose cable or the wrong baud rate; each timeout makes the controller poll more slowly for a while. *Readings per second* is normally about 5; *Answer time* is the median time the supply takes to answer. |
| Damaged answers (CRC) or refused (exceptions) counting up | Damaged answers point to the cable or interference; a few exceptions can come from registers this supply does not have. |
| Calibration values | Read only. Tap **Save a copy** and keep the file: it is this unit’s factory fine-tuning. The controller never writes the calibration. |
| A setting is missing | Only settings whose registers are known are shown. More come as they are found. |

The **clock** of the supply follows the controller’s by itself (internet time, or this browser’s clock as a fallback); **Sync the supply’s clock now** sets it at once. Syncing needs the supply to answer and the controller’s clock to be set. The supply’s clock is set to UTC: the controller has no time zone setting yet.

Related: [Control](help:control) (the presets as buttons, OVP and OCP), [Settings: Limits](help:settings-limits).
