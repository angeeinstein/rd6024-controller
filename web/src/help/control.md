# Control

The Control screen sets the supply’s output by hand and shows what it delivers.

## Set a voltage and switch the output on

1. Under **Setpoints**, tap the big voltage number and type the voltage, for example `12`, then **Set**. The slider and the **−** / **+** buttons work too; tap **step** to change how much one press moves (0.1, 1 or 0.01).
2. Set the **current limit** the same way. The supply never lets more current flow than this.
3. Tap **Output OFF** to switch the output on. It turns green and says **Output ON**.
4. Watch the readouts: **CV** (constant voltage) means the load takes less than the current limit. **CC** (constant current) means the load wants more, so the supply holds the current and the voltage drops.

## Stop

**STOP** (red, top right) switches the output off from every screen and stops everything that runs. It stays latched: nothing can switch the output on until you tap **Release STOP** in the red bar. Releasing does not switch the output on again.

## What you see and what to do

| What you see | What to do |
|---|---|
| A toast like “12.5 V is above the limit of 12 V.” | The value was refused. Choose a lower one, or raise the limit in Settings › Limits (admin PIN). |
| “… W is more than the … W the input can deliver.” | Voltage × current limit is more than the input source can supply. Lower one of them, or use a stronger source. |
| Values in grey | They are not current: the connection or the supply link is down, or Local mode is on. |
| **Local: front panel in use** (yellow bar) | The controller does not talk to the supply. Tap **Back to remote** when you are done at the supply. |
| **Over-current protection tripped** (red bar) | The supply switched the output off by itself. Find the cause, then tap **Reset protection**. |
| **Protection tripped (code unknown)** | The supply reported a protection the controller cannot name yet, most likely over-temperature. Let it cool, check the fan and the vents, then reset. |
| **Charging · …** in the status bar | A charge owns the output; the chip shows its phase and state of charge. Tap it for the Battery screen; stop the charge there before changing the output here. |
| **Program · step 4 of 12** or **Constant power · …** in the status bar | A program or constant power owns the output. Tap it for the Automation screen; stop it there (or with STOP) before changing the output here. |
| **1 remote client** or **2 remote clients** in the status bar (on a phone a line under it) | Lab software is connected through SCPI, Modbus TCP or the RTU bridge; in *Control* mode it may change the setpoints and the output too. Tap it for Settings › Interfaces to see which programs, or to switch them off. STOP still works from here. |

## The supply's own protection (OVP and OCP)

Under *Protection of the supply*, **OVP** (over-voltage) and **OCP** (over-current) are the supply's own limits (locked while a charge runs: the charger sets them itself and puts yours back afterwards): above them it switches the output off by itself, even if the controller stops. Set them like the voltage: tap the number and type, or use the slider and − / +. OVP cannot be below the voltage setpoint, and OCP not below the current limit; the supply would trip at once.

## Local mode

While the controller talks to the supply, the supply’s keypad is locked (even its output key). Tap **Local** next to *Setpoints* to stop all traffic: the front panel unlocks within 3 s. Local is not possible while a charge, a program or constant power runs, because it would run unsupervised.

## Auto-off

At the bottom of *Setpoints*, **Auto-off** switches the output off once, when a condition you choose is met: after a time on, at a time of day, when the current stays below a value for a while, after a number of Ah or Wh, above a voltage or a probe temperature. Tap **Arm…** to choose the conditions; the line then shows **armed** (waiting for the output to come on), **watching** (with the time on and the Ah and Wh), **paused** (a program, constant power or a charge owns the output) or **switching off…**. After it fired it is **not armed** again, and the output can be switched on as usual. The Automation screen has the same in a card; its help article explains every condition and what happens after a controller restart.

## The chart

* Drag sideways to look back; pinch or scroll to zoom; double-tap (double-click) to return to live.
* Tap the chips to show voltage, current, power, the setpoints (dashed), input voltage or temperature.
* Thin dashed lines are events (warnings in yellow, alarms in red); tap near one to read it.
* The **⋯** menu exports the visible range as CSV or as a picture.
* **Live**, **2 days** and **30 days** above the chart. **Live** follows the newest readings at full rate (5 a second); it shows the last 5 minutes at first, and the span buttons choose 1 min to 2 h (the controller keeps the last 30 minutes at full rate, older ones as min/max/mean). The other two show the **long history**, which the controller keeps always, without a recording: one point a minute for the last 2 days, one every 10 minutes for the last 30 days, of the voltage, current, power, output on and the two temperatures. The line is the mean, the band the lowest to highest of each point. Times without readings (the controller was off, the supply did not answer) are gaps, never 0. It needs the controller's clock. Drag and zoom as in live; double-tap shows all again.
* A recording with every channel and its own time step is on the Files screen; **REC 12:34** in the status bar means one is running.

## Available power

*V set × I set* is the most the output can deliver with the setpoints. *Available* is what the input can deliver after the losses, for example “52.6 W of 65 W (USB-C PD 20 V 3.25 A)”, or the power limit when there is no input budget. Setpoints above it are refused, so the source never shuts down.
