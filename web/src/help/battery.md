# Battery

The Battery screen charges batteries with a **profile** per chemistry: you keep a library of your batteries, check one, start the charge and watch it. The controller decides every step; the supply only gets setpoints that are safe even if the controller stops. To try it without a battery, use the simulated supply with a battery as its load ([Settings: Device and firmware](help:settings-device)).

## What the screen shows

* **Batteries:** your library (at most 32). Tap a battery to see it. **Add** makes a new one.
* **Profile not available** (yellow, next to a battery): its profile is no longer built into this firmware, e.g. after an update removed or renamed it. The battery and its history stay, but it cannot be checked or charged until you tap **Edit** and choose another profile.
* **The chosen battery:** its profile, cells in series (with the nominal voltage), capacity, charge current, BMS and probe, your notes and when it was added. **Charge…** starts the charge flow (one charge at a time: *Another battery is charging* otherwise); **Edit** and the bin (delete) are blocked while it charges. Deleting a battery deletes its charge history too, after a question.
* **Charge history:** the last 50 charges of this battery, newest first: start, result, duration, Ah and Wh charged, the voltage at the start and the end, the state of charge at the start and the internal resistance (IR). Tap a row for all its values (also the charge current, the final voltage and the highest probe temperature) and the controller's sentence. A rising IR over the months shows the battery ageing.
* **Profile:** the profile's values per cell and for this battery (cells × volts, C-rate × capacity), its method, its notes and its sources. Values the profile's notes mark as to verify carry a yellow **to verify** mark (found from the words of the notes, so read the full text under the table, headed “Values the profile's notes mark as to verify”). Check those against your battery's datasheet.
* **The running charge** (on top while one runs): see below.

## Add a battery

| Field | What to enter |
|---|---|
| Name | 1 to 31 characters, e.g. “Drone pack 1”. Letters with accents and symbols count double or more (the controller stores 31 bytes). |
| Profile | The chemistry and its charge voltage, grouped by family. If unsure, read the cell's datasheet: “4.2 V” is Li-ion NMC/LCO, “3.6 V” or “3.65 V” is LiFePO4, a 12 V car battery is lead-acid. |
| Cells in series | 1 to 64. A “4S” pack has 4. A 12 V lead-acid battery has 6. |
| Capacity | In Ah, from 0.001 to 10000. For a supercapacitor: farads of one cell × rated volts per cell ÷ 3600 (100 F × 2.7 V = 0.075 Ah). |
| Charge current | **The profile's C-rate** (e.g. 0.5C: 2.5 A for 5 Ah), or **At most…** the battery's own maximum from its datasheet. The charge never goes above either. |
| BMS | Yes when a protection board or balancer watches every cell. Lithium, sodium and supercapacitor packs of more than one cell **need** one: the controller cannot see single cells and refuses them without. |
| Temperature probe | Yes when the supply's probe is taped to the battery. Then the charge stops when the battery is too hot or too cold or heats up fast, lead-acid voltages follow the temperature, and nickel may charge faster than C/10. |
| Notes | Optional, up to 200 bytes (the label shows how many are left). |

Under the fields, a summary shows what the profile makes of it, for example the nominal and the final voltage of the pack and the charge current. A refused value shows its reason under the field, or the controller's sentence at the bottom of the dialog.

## Charge a battery

**Before you start:**

1. Put a **fuse** in the battery line, always.
2. Switch the supply's output **off** and make sure nothing else charges or loads the battery.
3. Connect the battery to the right terminal (next step) with the right polarity.

Then tap **Charge…** and choose:

1. **Where the battery is connected.** There is no default; choose each time:
   * **Green battery terminal:** for batteries **without** a BMS. The supply measures the battery there, and its own cut-off ends the charge as a second stop.
   * **Red output terminal:** for packs **with** a BMS, as the supply's manual says. Only the controller ends the charge.
2. **The current:** the profile's current (shown on the button), your own current (at most what the profile and the battery allow; the field says how much), or **Finish by** a time in your local time, at least 10 minutes ahead (8 hours ahead at first): the controller works out the current from the state of charge, within the profile's maximum, and the check says when it cannot make it. “Finish by” needs the controller's clock (it is set from the internet or from this browser), and is not offered for profiles that are a list of stages.
3. **Options**, only where the profile allows them:
   * **Storage charge** (lithium): charge only to the storage voltage, e.g. 3.80 V per cell, for a battery that will be stored. A battery already above it is refused: the supply cannot discharge.
   * **Equalize** (flooded lead-acid only, when the maker allows it): a higher voltage for a while after absorption. Check the electrolyte level before and after.
   * **Maintain when charged:** lead-acid holds the float voltage, nickel gets a trickle current, until you stop it. Off: the charge ends when the battery is full.
4. **Recording:** **Record this charge** is on by default: the voltage, current, power and probe temperature every 10 s, named after the battery and the start, into the Files screen, with the charge's phases as markers. It ends 60 s after the charge (the voltage settling with the output off). Under *Channels and time step* you can choose others. The line under it says how long the free space lasts; with room for less than 10 minutes the charge starts without a recording, and if another recording runs, the charge's events are marked in that one instead. The running charge shows its recording with a link to it.
5. **Check.** Nothing is switched on: the controller measures the battery at rest and applies every rule of the profile. It shows a sentence and, when it passes, the state of charge (an estimate from the resting voltage; rough for flat curves such as LiFePO4), the charge current, the final voltage and the end current. **raised** next to the end current means the profile's end current is below what the supply can measure (about 0.15 A), so the charge ends at the raised current and then runs an estimated time more. **Fits … cells** shows which numbers of cells match the measured voltage.
6. **Start.** Only possible after a check that passed for exactly these choices; change anything and check again.

## The running charge

| Part | What it means |
|---|---|
| Phase strip | The phases of this method: **constant current → constant voltage → done** for lithium (with a **precharge** first for a deeply discharged battery), **bulk → absorption → float** for lead-acid, **constant current → top-off → done** for nickel, the stages of a stage list. The phase now is highlighted; done phases are ticked; a dashed phase happens only in some charges. |
| Sentence | What the charger does now, e.g. “Holding 16.80 V; the current falls (0.63 A). Ends below 0.25 A.” |
| Voltage, current, battery temp. | The battery as the supply measures it; the temperature only with the probe. Grey: not current (connection or supply link lost). |
| State of charge bar | An estimate: the resting voltage at the start plus the charge counted since. 100 % once charged. With the time left (an estimate too). |
| Charged in | Ah and Wh counted by the charger. |
| Time | How long the charge has run, and how long in the phase now. |
| Charge current · final voltage, Terminal, Started | What the check decided, the terminal you chose, and the start (local time; *clock not set* without a clock). |
| Recording | The charge's recording, with its length; tap it for the [Files](help:files) screen. |
| Internal resistance | Measured in constant current with a short step of the current (R = ΔV ÷ ΔI), with its uncertainty (±). Not measured for supercapacitors. |
| Ends below | The end current; **raised** as explained above. |
| Backstop | What the supply does **by itself** if the controller stops: over-voltage (OVP) and over-current (OCP) protection, Max Power, and on the green terminal its cut-off current and cut-off temperature. “The supply's lowest value” for the cut-off current means the phase ends by itself (float, trickle, nickel) or the red terminal is used. Settings marked **not set on the supply (register not known yet)** could not be written, because the supply's register for them is not known yet: do not count on them. Shown only while the charge runs: the OVP and OCP the supply had before the charge are put back when it ends. |
| Live chart | Voltage and current over time, as on the Control screen. |
| Greyed out | The values are not current: the connection or the supply link is down. Stop charge and STOP still work. |
| **Ending, fetching the result…** | The controller reports that the charge is over, and the page is still asking for its result (done or stopped, and why). It tries again by itself; nothing needs to be done. |

**Close** puts an ended charge away (also after reloading the page); **Charge again…** opens the charge dialog for the same battery. **Stop charge** ends the charge and switches the output off; switching the output off in any other way ends it too. **STOP** (red, top right) works as always: it ends the charge at once and also latches the output off until you release it. While a charge runs, the status bar shows **Charging** with the phase and the state of charge; tap it to come here.

## When the battery list cannot be read

If the controller's storage is not available, the screen says **The battery list cannot be read.** Your batteries and their histories cannot be shown or changed then, but a battery can still be charged: tap **Charge without the list…**, enter its values (as when adding a battery), tap **Next**, and go on as usual. These values are used for this one charge only: they are not saved, and the charge is not added to a history. Restarting the controller often brings the list back; **Try again** asks for it again.

## Nickel batteries

A constant current does not stop by itself when a nickel battery (NiMH, NiCd) is full, so these charges are the exception to “the supply stays safe on its own”. What stands in for it: the voltage cap, the supply's OVP, OCP and cut-off temperature, the timer and the Ah limit. Faster than C/10 needs the temperature probe on the battery; without it the charge runs at C/10 and ends by the timer.

## When a charge ends

**Done** says why it is full, e.g. “the current fell below the end current” or “the voltage dropped after its peak (−ΔV)”. **Stopped** says why it was stopped, in a sentence of the controller and in short:

| Stopped because … | What to do |
|---|---|
| it was stopped (STOP, Stop charge, or the output switched off) | Nothing; start again when you want. |
| the battery voltage went above the profile's limit | Check the number of cells and the profile. |
| the current went above the setpoint | Look for a short or a second charger on the battery. |
| the battery got too hot / is too cold / the temperature rose too fast | Let it cool or warm up; a fast rise can mean a damaged cell. |
| the charge took longer than its time limit | The battery may be worn, or its capacity set too low. |
| more charge went in than the battery can hold (Ah limit) | Check the capacity setting and the battery. |
| the battery seems to have been disconnected | Check the cables and the fuse. |
| the supply stopped answering | Check the cable to the supply. The supply keeps its safe setpoints. |
| the temperature probe stopped reporting | Check the probe on the battery. |
| someone changed the supply on its front panel | Use the controller, not the front panel, during a charge. |
| the supply's own protection tripped | Reset it on the Control screen after finding the cause. |
| the output went off without the charger asking | Someone switched it off, or the supply's own cut-off acted. |
| the deeply discharged battery did not recover | Do not use the battery: it may be damaged. |
| it could not continue after the controller restarted | A charge continues after a short restart only when everything still fits; start it again. |

## Refusals of the check

| Sentence | What to do |
|---|---|
| “… V is too high / too low for 4 cells of NMC … It fits 3 cells.” | The number of cells or the profile is wrong; fix the battery. Deep-discharged cells (below the floor) are not charged. |
| “A pack of 4 NMC cells needs a BMS …” | Use a pack with a BMS or balancer, or charge the cells one by one. |
| “This battery can reach 63.00 V … above the 60 V the supply allows.” | The battery is too big for this supply. |
| “The supply does not see a battery on the green battery terminal (its battery mode is off) …” | Check the connection and the polarity on the green terminal, or use the red output terminal for a pack with a BMS. |
| “The output is on …” | Switch the output off first. |
| “The battery library is not available …” | The controller's storage could not be read; restart it. If that does not help, the flash may need repair (Settings › Device and firmware). |
| “The supply does not answer …” | Check the supply's cable; then check again. |
| “This battery is too small for this supply …” | The end of the charge cannot be measured; use a supply with 1 mA steps, or a higher current. |
