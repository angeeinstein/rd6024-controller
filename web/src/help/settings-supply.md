# Settings: Supply

What the supply is and how it is set up. Everything here is read from the supply and written to it; **Read again** reads it once more.

## What the page shows

* **Supply:** the model (with its id number), serial number, the supply's own firmware, and how the controller is connected (**TTL**, the cable to the supply's communication port, or **SIM** for the simulated supply).
* **Supply settings** (stored in the supply): the backlight (0 to 5), the buzzer, *Output on at power-up*, *Ask before recalling a preset* (“Take OK”), *Output on when recalling a preset* (“Take Out”), the boot logo and the language of its display. A change is written at once and confirmed with “Saved on the supply.”; if the supply refuses it, the page reads the settings again. *Output on at power-up* and *Output on when recalling a preset* cannot be switched on while STOP is latched, because they would switch the output on later.
* **Presets M1–M9:** voltage, current, OVP and OCP of each, with **Edit** and **Recall**.
* **Clock:** what the clock on the supply's display shows, whether the controller sets it, and the time zone.
* **Modbus statistics:** how well the link to the supply works.
* **Calibration** (read only).

The supply's other menu settings (update rate, Max Power, temperature unit, battery cut-off values, display style) can only be changed on the supply: its connection does not offer them.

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
| Timeouts counting up under *Modbus statistics* | A few are normal. Many mean a loose cable or the wrong baud rate; each timeout makes the controller poll more slowly for a while. *Readings per second* is normally 8 to 9, and 5 for a supply that cannot answer long requests; *Answer time* is the median time the supply takes to answer, about 105 ms. |
| Damaged answers (CRC) or refused (exceptions) counting up | Damaged answers point to the cable or interference; a few exceptions can come from registers this supply does not have. |
| Calibration values | Read only. Tap **Save a copy** and keep the file: it is this unit’s factory fine-tuning. The controller never writes the calibration. |
| A setting is missing | It can only be changed on the supply itself. |
| “The supply does not keep the time it is given” | The controller set the clock three times and it was wrong again each time, so it stopped trying. It tries again after a restart, when the supply was off, or when you change something in the *Clock* card. |

## The supply's clock

The supply shows local time but knows nothing of time zones or daylight saving time. With **Set it automatically** (on by default) the controller sets it after a start, at a change to or from daylight saving time, and whenever it is more than 3 s off. It takes the time from the internet, or from this browser when there is no internet. While a charge or a program controls the output it waits until that has ended.

The **time zone** comes from the first browser that opens this web interface; choose another one here. Everything else in the web interface keeps showing times as before.

**Set the supply's clock now** does it at once. The supply must answer, and the controller needs its time and a time zone.

If you set the clock on the supply yourself, the controller puts it back within seconds: switch **Set it automatically** off first.

Related: [Control](help:control) (the presets as buttons, OVP and OCP), [Settings: Limits](help:settings-limits).
