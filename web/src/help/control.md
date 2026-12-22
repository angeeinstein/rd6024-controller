# Control

The Control screen sets the supply’s output by hand and shows what it delivers. New here? [Getting started](help:overview) explains the status bar, STOP and the admin PIN.

## Set a voltage and switch the output on

1. Under **Setpoints**, tap the big voltage number and type the voltage, for example `12`, then **Set**. The slider and the **−** / **+** buttons work too; the selector between them sets how much one press moves (0.01, 0.1 or 1). While you drag the slider, the controller gets a new value at most every 150 ms, and the last position always.
2. Set the **current limit** the same way. The supply never lets more current flow than this.
3. Tap **Switch on**. The line next to the button says **Switching on…** until the supply itself reports the new state, then **Output is on** with a green lamp and the measured voltage and current. The button says **Switch off** now. If the supply does not confirm within 3 s, the line shows the state as last read again.
4. Watch the readouts: **Constant voltage** (CV) means the load takes less than the current limit. **Constant current** (CC) means the load wants more, so the supply holds the current and the voltage drops. *for 3 min* next to it says how long the supply has been in that mode.

Every value you set goes through the controller first: it is refused above the limits in force (Settings › Limits) or above the available power, with a message that says why. Nothing is sent to the supply then.

## What the Output card shows

| Row | What it is |
|---|---|
| Voltage, Current, Power | What the output delivers now, measured by the supply about 5 times a second. The RD6024 measures the current to ±(0.5 % + 50 mA) in 10 mA steps, so below about 0.15 A the current is only roughly right. |
| Input voltage | What feeds the supply. If it sags under load, the source feeding it is at its limit. |
| Temperature | Inside the supply, and **probe** when the supply’s temperature probe is plugged in. Above 80 °C inside, the supply switches its output off by itself (over-temperature). |
| Charge counted | The supply’s own Ah and Wh counters (±2 %): they count while the output is on and are cleared when the supply is switched off. |
| Battery terminal | The voltage on the green battery terminal, shown only while the supply sees a battery there. |

A **—** means the value is not known; it is never shown as 0.

## When the setpoints cannot be changed

The output button and the setpoints are greyed out, and the line next to the button says why. It says **Output unknown** when the controller cannot tell whether the output is on (no connection, no answer from the supply, or Local mode):

| The line says | Why, and what to do |
|---|---|
| No connection to the controller. | This page lost the controller; it reconnects by itself. |
| Waiting for the first values from the supply. | Just connected; wait a moment. |
| STOP is latched. … | Release STOP in the red bar first. |
| Local mode: … | Tap **Back to remote** first. |
| Charger in control. … / Program in control. … | A charge, a program or constant power owns the output. Stop it on its screen (or with STOP). |
| The supply does not answer. | Check the cable to the supply. |

**STOP** (red, top right) works in every one of these cases.

## Stop

**STOP** switches the output off from every screen and stops everything that runs. It stays latched: nothing can switch the output on until you tap **Release STOP** in the red bar. Releasing does not switch the output on again. [Getting started](help:overview) says what to do if STOP could not be sent.

## What you see and what to do

| What you see | What to do |
|---|---|
| A message like “12.5 V is above the limit of 12 V.” | The value was refused. Choose a lower one, or raise the limit in Settings › Limits (admin PIN). |
| “… W is more than the … W the input can deliver.” | Voltage × current limit is more than the input source can supply. Lower one of them, or use a stronger source. |
| Values in grey | They are not current: the connection or the supply link is down, or Local mode is on. |
| **Local: front panel in use** (yellow bar) | The controller does not talk to the supply. Tap **Back to remote** when you are done at the supply. |
| **Over-voltage protection tripped** or **Over-current protection tripped** (red bar) | The supply switched the output off by itself. Find the cause, then tap **Reset protection**. The output stays off. |
| **Protection tripped (code unknown)** | The supply reported a protection the controller cannot name yet, most likely over-temperature. Let it cool, check the fan and the vents, then reset. |
| **Charging · …** in the status bar | A charge owns the output; the chip shows its phase and state of charge. Tap it for the Battery screen; stop the charge there before changing the output here. |
| **Program · step 4 of 12** or **Constant power · …** in the status bar | A program or constant power owns the output. Tap it for the Automation screen; stop it there (or with STOP) before changing the output here. |
| **1 remote client** or **2 remote clients** in the status bar (on a phone a line under it) | Lab software is connected through SCPI, Modbus TCP or the RTU bridge; in *Control* mode it may change the setpoints and the output too. Tap it for Settings › Interfaces to see which programs, or to switch them off. STOP still works from here. |

## The supply's own protection (OVP and OCP)

Under *Protection of the supply*, **Over-voltage (OVP)** and **Over-current (OCP)** are the supply's own limits: above them it switches the output off by itself, even if the controller stops. Set them like the voltage: tap the number and type, or use − / + (0.5 V and 0.1 A a press). The controller refuses:

* OVP below the voltage setpoint, and OCP below the current limit: the supply would trip at once;
* OVP above the model's maximum × 62/60 (62 V on the RD6024), and OCP above 1.05 × its maximum current (25.2 A on the RD6024).

They can be changed only in manual control while the supply answers. While a charge runs they are locked: the charger sets them itself and puts yours back afterwards. While a program or constant power owns the output, a change is refused (“Stop it before changing OVP or OCP.”).

## Presets

The buttons **M1** to **M9** under the setpoints are the supply's stored presets, with their name or voltage. Tap one to recall it: its voltage and current go through your limits like any other setpoint, and its OVP and OCP come into force. The output switches on only if the supply's *Output on when recalling a preset* setting is on. To change a preset: [Settings: Supply](help:settings-supply).

## Local mode

While the controller talks to the supply, the supply’s keypad is locked (even its output key). Tap **Local control** next to *Setpoints* to stop all traffic: the front panel unlocks within 3 s, and the values here stay as last read, greyed out. **Back to remote** (yellow bar) reads the supply again and picks up what was changed on the front panel. Local is not possible while a charge, a program or constant power runs, because it would run unsupervised. STOP works in Local mode too, and ends it.

## Auto-off

At the bottom of *Setpoints*, **Auto-off** switches the output off once, when a condition you choose is met: after a time on, at a time of day, when the current stays below a value for a while, after a number of Ah or Wh, above a voltage or a probe temperature. Tap **Set up** to choose the conditions; the line then shows **armed** (waiting for the output to come on), **watching** (with the time on and the Ah and Wh), **paused** (a program, constant power or a charge owns the output) or **switching off…**. After it fired it is **not armed** again, and the output can be switched on as usual. The Automation screen has the same in a card; [its help](help:automation) explains every condition and what happens after a controller restart.

## The chart

* Drag sideways to look back; pinch or scroll to zoom; double-tap (double-click) to return to live, or tap **Back to live**.
* Tap the chips to show voltage, current, power, the setpoints (dashed), input voltage or temperature. Voltage and current are on at first.
* Thin dashed lines are events (warnings in yellow, alarms in red); tap near one to read it.
* The **⋯** menu exports the visible range as CSV or as a picture (PNG), or shows the chart full screen.
* **Live**, **2 days** and **30 days** above the chart. **Live** follows the newest readings at full rate (5 a second); it shows the last 5 minutes at first, and the span buttons choose 1 min, 5 min, 15 min, 30 min or 2 h (the controller keeps about the last 30 minutes at full rate, older ones as min/max/mean). The other two show the **long history**, which the controller keeps always, without a recording: one point a minute for the last 2 days, one every 10 minutes for the last 30 days, of the voltage, current, power, output on and the two temperatures. The line is the mean, the band the lowest to highest of each point. Times without readings (the controller was off, the supply did not answer) are gaps, never 0. It needs the controller's clock: without it the chart says the long history cannot be shown. Drag and zoom as in live; **Show all** or a double-tap shows all again.
* A recording with every channel and its own time step is on the [Files](help:files) screen; **REC 12:34** in the status bar means one is running.

## Available power

*Limits* shows the voltage, current and power limits in force. *V set × I set* is the most the output can deliver with the setpoints (yellow when it is above what is available). *Available* is what the input can deliver after the losses, for example “52.6 W of 65 W (USB-C PD 20 V 3.25 A)”, or the power limit when there is no input budget (“1440 W (power limit)” on an RD6024 without a limit of your own). Setpoints above it are refused, so the source never shuts down. This firmware does not set an input budget yet, so the power limit applies; see [Settings: Limits](help:settings-limits).
