# Getting started

This web page controls a Riden RD60xx bench supply (the RD6024 first) through the controller, a small computer that is wired to the supply's communication port. The controller reads the supply about 5 times a second, refuses any setting above your limits, charges batteries, runs programs, records, and talks to lab software, Home Assistant, AI agents and your phone. The page only shows and asks; the controller decides, so a closed page or a lost Wi-Fi never leaves a charge or a program unwatched.

**STOP** (red, top right, on every screen) switches the output off and ends whatever runs. It always works, from every screen and every source; *The STOP button* below says more.

## The screens

| Screen | What for |
|---|---|
| [Control](help:control) | Set the voltage and the current limit by hand, switch the output, watch the readings and the chart. |
| [Battery](help:battery) | Your batteries, charging with a profile per chemistry, the charge history. |
| [Automation](help:automation) | Soft start, timed output, sweeps, constant power, programs of steps, and auto-off. |
| [Files](help:files) | Recordings on the controller's flash, and their export as CSV. |
| Settings | One page each for [Supply](help:settings-supply), [Limits](help:settings-limits), [Wi-Fi](help:settings-wifi), [Interfaces](help:settings-interfaces) (SCPI, Modbus TCP), [MQTT](help:settings-mqtt), [Benchlink](help:settings-benchlink) (AI agents), [Notifications](help:settings-notifications), [Device and firmware](help:settings-device) and [Appearance](help:settings-appearance). |

Every screen and most dialogs have a **?** button next to their title: it opens the help for that screen. Links in a help page open the page they name; **‹ Back** goes back, **All help topics** comes here.

## First steps

1. **Connect.** Join the controller's own Wi-Fi network **RD6024-xxxxxx** and open http://192.168.4.1, or open http://rd6024.local on a network the controller has joined. How to add your network: [Settings: Wi-Fi](help:settings-wifi).
2. **Finish the setup.** Until you change it, the access point has its factory password: the **⋯** menu shows a dot and *Finish the setup*. Change it under [Settings: Wi-Fi](help:settings-wifi). The admin PIN is off on a new controller; switch it on under [Settings: Device and firmware](help:settings-device) › Security if others share the network.
3. **Set your limits.** [Settings: Limits](help:settings-limits): for example 5.5 V for a 5 V circuit. The controller then refuses anything above them, from every screen, program, charge and remote program.
4. **Try it without a supply.** Settings › Device and firmware › *Simulated supply* simulates one, with a resistor or a battery as the load. The **SIM** badge in the status bar shows it is on.

## The status bar

From left to right:

| You see | It means |
|---|---|
| **live** (green dot) | The page has an answer from the controller. **offline**: no answer for over 3.5 s; the values shown are the last ones received, and the page reconnects by itself. **connecting…**: no answer yet since the page was opened. |
| Wi-Fi bars and a name | The network the controller is on, or **AP only** when it has joined none (its own access point is always on). |
| A clock | The controller's clock in UTC, or **no clock** while it is not set. It comes from the internet, or from this browser when there is no internet. A few things need it: *Finish by* for a charge, auto-off at a time of day, the long history, times in recordings. |
| **Supply OK** | The supply answers. **Supply slow**: no answer for over 1 s. **Supply lost**: none for over 5 s (check the cable on the back of the supply). **Local**: Local mode, see [Control](help:control). **No supply**: none found since the controller started. **SIM**: a simulated supply. |
| **ON** / **OFF** with **CV** or **CC** | The output, and whether it holds the voltage (CV) or the current (CC). Greyed while not current. |
| **Charging · …**, **Program · step 4 of 12**, **Constant power · …** | A charge, a program or constant power owns the output. Tap it for its screen. |
| **REC 12:34** | A recording runs. Tap it for the Files screen. |
| **1 remote client** | Lab software is connected through SCPI, Modbus TCP or the RTU bridge. Tap it for Settings › Interfaces. |
| **MQTT** / **MQTT offline** | MQTT is on, and connected to the broker or not. Tap it for Settings › MQTT. |
| **⋯** | The menu: *Recent events*, *Unlock admin…* or *Lock admin*, light or dark theme, *Device and firmware*, this help, and *Reload the page*. |

On a phone, the owner, the recording and the remote clients are lines under the status bar instead, so STOP keeps its room.

## The STOP button

**STOP** switches the output off and ends every charge, program, constant power and auto-off at once. It has no preconditions: no PIN, no check, also in Local mode and while something else owns the output. The page sends it over its live connection and as a separate request at the same time, so it gets through when one of them is slow.

* STOP **latches**: the red bar *STOP is latched* stays, and nothing can switch the output on, until you tap **Release STOP**. Releasing does not switch the output on.
* If the page could not send STOP, or the controller did not confirm it, a red message says so: then use the STOP button on the controller's case or the supply's own output key.
* The button on the controller's case is STOP too, at the moment it is pressed. Held for 2 to 10 s and released, it also switches Local mode on or off.

## Banners under the status bar

| Banner | What to do |
|---|---|
| **No connection to the controller.** | Check the Wi-Fi of this phone or computer. The page reconnects by itself; the values shown are old until then. |
| **STOP is latched.** | Tap **Release STOP** when you are ready. The output stays off. |
| **Over-voltage / Over-current protection tripped**, **Protection tripped (code unknown)** | The supply switched the output off by itself. Find the cause, then **Reset protection**. The output stays off. |
| **Local: front panel in use.** | The controller does not talk to the supply. **Back to remote** reads it again. |
| **The supply does not answer.** | Check the cable on the back of the supply and that its interface menu says TTL. |
| **No supply found.** | Connect the controller to the supply, or use the simulated supply. |

## Values you can trust

* **Missing data is never 0.** A value the controller does not have shows as **—**; a chart has a gap there, a CSV an empty cell.
* **Grey means old.** Values in grey are the last ones received: the connection or the supply link is down, or Local mode is on.
* **Messages** at the bottom of the screen are the controller's events and the answers to what you did: warnings in yellow, alarms and refusals in red. **⋯ › Recent events** lists up to the last 100 events with their time (or the seconds since the controller started, while its clock was not set).

## The admin PIN

The admin PIN is **off** on a new controller: nothing asks for it, and anyone who can open the page can change every setting. Switch it on under [Settings: Device and firmware](help:settings-device) › Security when others share the network; switching it on sets your own PIN.

With the PIN on, reading still never needs it. Changing what protects the supply or the controller does: the limits, Wi-Fi, firmware updates, restore, restart, the simulated supply, the instrument interfaces, MQTT and notifications. The page asks for the PIN when it is needed; **⋯ › Unlock admin…** unlocks ahead.

* An admin session lasts 10 minutes, or until **Lock admin** (⋯ menu) or the Lock button on a settings page.
* After 5 wrong PINs in a row, unlocking is blocked for 30 s; every further round of 5 doubles the wait, up to 15 minutes. A correct PIN resets it.
* The PIN has 4 to 12 digits. Changing it ends every other admin session.

## When the controller stops

The supply keeps its last setpoints and its output when the controller restarts, crashes or loses power. That is why every setpoint must pass your limits first: whatever the controller set is safe on its own. A charge continues after a short restart only when everything still fits; a program never continues (the output is switched off when the controller is back). Each screen's help says what happens in its case.
