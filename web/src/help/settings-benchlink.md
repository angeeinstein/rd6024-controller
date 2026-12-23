# Settings: Benchlink

**Benchlink** connects lab devices to AI agents such as Claude, and to a dashboard of its own, also from outside your network. With the connection on, an agent can read the supply, set the output, charge a battery or run a program when you ask for it, and you can do the same in the Benchlink dashboard.

The controller connects **outwards** to your Benchlink hub. Nothing has to be opened in your router.

Benchlink is **off** until you switch it on. Every change needs the admin PIN.

## Connect

1. In the Benchlink dashboard, open **Devices** and tap **+ Add device**. It shows a link and a code of 8 digits, such as `1234 5678`. Both work **once**, for 10 minutes.
2. Here, paste the link into **Pairing link or code**. Or type the code; then the **Benchlink address** is needed too, such as `benchlink.example.com`.
3. Tap **Pair**. It takes up to 15 seconds, and the badge says **Connected** soon after.

Benchlink makes the device ID from the supply's model, such as `rd6024`, and sends the controller a key. The key is stored on the controller and **never shown**, not even in a configuration backup.

**When pairing fails**, the page says why, and an existing connection stays as it was. If Benchlink was not reachable, the same link or code still works. If it was wrong, used or expired, make a new one: after 10 tries, right or wrong, no code works any more until you make a new one. If the page says that the link is used up although the pairing did not finish, delete the new device in the dashboard first.

**Pairing again** makes a **new** device in Benchlink, with a new ID. The old one stays in the dashboard until you delete it there. Pairing itself never changes the output. Only a rule under **When the connection is lost** still counts: if you chose a time there, it runs while the controller is not connected.

**Enter a key by hand** is the way without pairing: in the dashboard, choose **With a device key**, tap **Copy the lines**, paste them here, and tap **Save and connect**. The key belongs to one address and one device ID: with another address or ID, the controller asks for the key again.

The address is `wss://` (encrypted; `https://` or only the name works too). `ws://` is not encrypted, so the key can be read on the network: use it only for a test on your own network.

**When the connection fails**, the page says why, and the controller tries again by itself. If the hub refuses the device ID or the key, check both in the dashboard. The events list records the first failure and every lost connection.

While Benchlink is on, the status bar shows **Benchlink** with a green dot when connected, or **Benchlink offline** in orange when not (on a phone only the orange one, as **BL**). Tap it to come here.

**Forget** disconnects and deletes the address, the ID and the key.

## What Benchlink can do

Everything goes through the same limits and checks as this page: a value above your [limits](help:settings-limits) is refused, and while a charge or a program controls the output, it cannot be set by hand.

| | |
|---|---|
| **Freely** | read the values, set the output and its protection, use the presets and auto-off, check a charge before it starts, run programs and constant power, record, look at the history, write and store programs, wait for something to happen, and stop anything |
| **Only when you ask for exactly this** | start a charge, change the limits, a battery or the supply's settings, delete a recording, **release a STOP** and **reset a tripped protection** |
| **Only you, in the dashboard** | look for a firmware update and install it (refused while the output is on) |
| **Never** | Wi-Fi, MQTT, notifications, interfaces, the PIN, the calibration |

- **A tripped protection stays locked for Benchlink** until it is reset as a step of its own, or until you switch the output on again here or at the supply. Switching the output off does not count as a reset.
- **STOP always works**, also from Benchlink. It does the same as the button here: the output goes off, everything ends, and the output stays locked until somebody releases the STOP. Benchlink reports success only when the supply confirms that the output is off; otherwise it says that this is not known.
- **Releasing a STOP or resetting a protection is always a step of its own.** No other action does it on the way, and afterwards the output is still off. A STOP can be released from there only when the supply has confirmed it and the output is off.
- In the Benchlink dashboard you can take rights away from AI agents, or make the supply read-only.
- The events say who asked, such as "Benchlink (Claude)" or a person's login name.
- The dashboard shows panels for the output, charging, programs and recordings. Its **own page** link opens this controller's page; it works only in the same network.

## When the connection is lost

By default the output **goes on**: a charge or a program supervises itself in the controller and does not need Benchlink, and what was set by hand stays as it is.

If you would rather not leave it unattended, choose a time from 10 seconds to 24 hours. When Benchlink has been away that long, the output is **switched off once**, whoever switched it on, and that also ends a charge or a program. The event **Output off: Benchlink away** says so (it is among the [notifications](help:settings-notifications) sent by default). You can switch the output on again here at any time; the time counts again after the next connection. After the controller starts, the time counts from the start, also if Benchlink was never reached.

A lost connection is noticed at once when the Wi-Fi is gone, otherwise after up to a minute, and the time counts from then. In Local mode (somebody works at the supply's front panel) it does not count. If the supply does not confirm that the output is off, the controller tries again every 10 seconds and sends an alarm.

**Tried so far:** on a real supply with nothing connected: pairing, setting the output, a program with a recording, STOP and its release. A charge, a load, a tripped protection and a lost connection are tested only on a PC, against a simulated supply. Whether the controller uses the simulated supply is in the answer of `get_status` (`simulated`).

Related: [Settings: Limits](help:settings-limits), [Settings: MQTT](help:settings-mqtt) (Home Assistant), [Settings: Interfaces](help:settings-interfaces) (lab software).
