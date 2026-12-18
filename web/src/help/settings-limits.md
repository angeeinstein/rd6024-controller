# Settings: Limits

The controller refuses every setpoint above the limits in force: from the Control screen, presets, the charger and benchlink. Use your own limits to protect what is connected, for example 5.5 V for a 5 V circuit.

For each of voltage, current and power the page shows:

* **Supply can do:** the supply's rating.
* **Your limit:** your own, lower limit; empty means none.
* **In force:** the lower of the two. This is what the controller uses.

## Change the limits

1. Tap **Unlock to change** and enter the admin PIN.
2. Type your limits, or empty a field to use what the supply can do.
3. Tap **Save limits**. Setpoints above the new limits are lowered at once.

| What you see | What to do |
|---|---|
| The fields are greyed out | Unlock with the admin PIN first. |
| “… is above what the supply can do” | Your limit cannot be above the supply's rating. |
| “Wrong PIN” | Try again. After five wrong PINs, unlocking is blocked for 30 s; each further round of five doubles the wait, up to 15 minutes. |

The *Input power budget* card shows what the input source can deliver (set by hand, or from a USB-C charger). V set × I set must stay below it.

**Change PIN** (after unlocking) sets a new admin PIN of 4 to 12 digits. The admin session ends after 10 minutes, or with **Lock**.
