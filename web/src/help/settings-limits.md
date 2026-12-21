# Settings: Limits

The controller refuses every setpoint above the limits in force: from the Control screen, presets, the charger, programs, remote software (SCPI, Modbus TCP, MQTT) and benchlink. Use your own limits to protect what is connected, for example 5.5 V for a 5 V circuit. Because the supply keeps its last setpoints when the controller stops, a limit here also bounds what the supply does on its own then.

For each of voltage, current and power the page shows:

* **Supply can do:** the supply's rating (RD6024: 60 V, 24 A, 1440 W).
* **Your limit:** your own, lower limit; empty means none.
* **In force:** the lower of the two. This is what the controller uses, rounded down to the supply's register step (10 mV, 10 mA on the RD6024).

Reading the limits needs nothing; changing them needs the admin PIN.

## Change the limits

1. Tap **Unlock to change** and enter the admin PIN.
2. Type your limits, or empty a field to use what the supply can do.
3. Tap **Save limits**. Setpoints above the new limits are lowered at once; a charge, a program or constant power that runs is stopped when a limit in force is lowered. **Undo** puts the fields back as they were saved.

| What you see | What to do |
|---|---|
| The fields are greyed out | Unlock with the admin PIN first. |
| “Each limit must be above 0 and at most what the supply can do …” | A limit must be above 0 and not above the supply's rating; leave the field empty for none. |
| “Wrong PIN” | Try again. After five wrong PINs, unlocking is blocked for 30 s; each further round of five doubles the wait, up to 15 minutes. |

**Change PIN** (after unlocking) sets a new admin PIN of 4 to 12 digits; other open admin sessions end. The admin session ends after 10 minutes, or with **Lock**.

## Input power budget

The supply is meant to be fed through a step-up converter from a source with a limited power, such as a USB-C charger. If the output asked for more than that source can deliver, the source would shut down, and the supply and the controller with it. So V set × I set must stay below what is **available at the output**: the source's power after the converter's and the supply's losses.

The card shows the source, its power and what is available. **This firmware does not set an input budget yet** (the setting for a source's power, and a USB-C PD input that reports the charger's power, come later): the card says *No input budget*, and the power limit in force is the limit. The Control screen shows the same as *Available*.

## Related

* [Control](help:control): where most setpoints are made, with *Limits* and *Available* under the setpoints.
* [Settings: Device and firmware](help:settings-device): the admin PIN and its factory value.
