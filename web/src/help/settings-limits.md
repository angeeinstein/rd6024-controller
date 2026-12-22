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

## Input power

The supply can be fed from a source with limited power, such as a USB-C charger with a step-up converter behind it. If the output asked for more than that source can deliver, the source would shut down, and the supply and the controller with it. The controller therefore keeps V set × I set below what is **available at the output**.

| Source | Use it when |
|---|---|
| **Strong enough for the supply** | The source can deliver everything the supply can. Only the limits above apply. This is the setting at first. |
| **Limited, set by hand** | You know the power of the source: type it in. |
| **USB-C, read from its chip** | A USB-C power delivery chip (HUSB238, STUSB4500 or AP33772S) is wired to the controller: data to pin 8, clock to pin 9. The controller reads what the charger agreed to deliver. It has not been tried on real hardware yet. |

**Usable at the output** is the share of the source's power that may be used. 75 % covers the losses of the converter (about 8 %) and of the supply (about 10 %), and a reserve of 10 %. Raise it only when you have measured less loss.

With the USB-C chip:

* A lower offer counts at once. Setpoints above it are lowered, and a charge or a program that no longer fits stops.
* A higher offer counts after 2 seconds.
* When the chip does not answer for 3 seconds, or no charger is connected to it, 15 W are assumed (or the last value, if that was less).

The controller only reads the chip and never asks the charger for another voltage: which voltage your converter can take is set on the USB-C board.

The **Control** screen shows the same as *Available*. Changing the source needs the admin PIN.

## Related

* [Control](help:control): where most setpoints are made, with *Limits* and *Available* under the setpoints.
* [Settings: Device and firmware](help:settings-device): the admin PIN and its factory value.
