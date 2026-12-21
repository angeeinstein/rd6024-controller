# Settings: MQTT

MQTT is how many home and lab systems pass values around: a **broker** (for example the Mosquitto add-on of Home Assistant) takes messages from devices and hands them to everyone who subscribed. With MQTT on, the controller sends the supply's values, the charge, the program, the recording and every event to your broker. With **Home Assistant discovery**, the supply then shows up in Home Assistant as a device by itself, with its sensors and a STOP button: nothing to write in YAML.

MQTT is **off** until you switch it on. Every change needs the admin PIN.

## Switch it on

1. Tap **Unlock to change** and enter the admin PIN.
2. Under **Broker**, enter the broker's address and, if it asks for one, a user name and password. Save.
3. Switch **MQTT on**. The badge next to it says **Connected** within a few seconds.

| Broker address | Means |
|---|---|
| `mqtt://192.168.1.10` | a broker on your network, plain (port 1883) |
| `mqtt://homeassistant.local:1884` | another port |
| `mqtts://broker.example.com` | TLS, encrypted (port 8883) |
| `mqtts://[fd00::1]` | an IPv6 address, in brackets |

The address has at most 128 characters. The user name and the password (at most 64 characters each) go in their own fields, never into the address. The password is stored on the controller and **never shown again**, not even in a configuration backup; the page only says "(set)". Leave the field empty to keep it.

**Plain or TLS:** plain MQTT is not encrypted, so the password and the values can be read on your network. That is usual at home. Across the internet, use `mqtts://`. The broker's certificate is then checked against the built-in list of public certificate authorities, as a browser does. For a broker with a certificate of your own (a self-signed Mosquitto), paste its CA certificate (the PEM text from `-----BEGIN CERTIFICATE-----` to `-----END CERTIFICATE-----`, at most 6144 characters) into **The broker's CA certificate**.

**When the connection fails**, the page says why in plain words ("The broker refused the user name or the password.", "The broker's host name could not be found.") and when it tries again: after 2 s, then 4, 8, 16, 32 and then every 60 s. While the controller is not on a Wi-Fi network it waits for it. The events list records the first failure and every lost connection.

While MQTT is on, the status bar shows **MQTT** with a green dot when connected, or **MQTT offline** in orange when not (on a phone only the orange one). Tap it to come here.

## Topics

Every topic starts with the **topic root**, `rd6024/1a2b3c` by default (the last part is this controller's name, as in `rd6024-1a2b3c.local`). You can choose another one, such as `lab/psu1`: at most 64 characters of plain ASCII, no spaces, no `+` or `#`, not starting or ending with `/`, no empty level (`//`), not starting with `$`.

| Topic | What | Retained |
|---|---|---|
| `…/status` | `online`, or `offline` when the controller is gone (the broker sends this for it) | yes |
| `…/state` | the supply: setpoints, readings, output, mode, protection, link, limits | yes |
| `…/charge` | the running charge, or the last one since the controller started | yes |
| `…/run` | the running program or constant power, or the last one | yes |
| `…/recording` | the running recording, or `null` | yes |
| `…/event` | every event, as the events list shows it | no |

The values are JSON. **A value that is not known is `null`, never 0**, and every key is always there. The state is published at most every 2 s while it changes (a measurement that wobbles in its last digit would otherwise send 10 messages a second) and every 30 s without a change, so a client sees that values still come; a change of the output, the mode, the protection, the link, STOP or the limits goes out at once. The charge, the run and the recording are published when they change, at most every 5 s; a start, an end, a new phase or step at once.

## Home Assistant

With **discovery on** (the default), Home Assistant's MQTT integration finds the device **RD6024 (1a2b3c)** with: output voltage, current and power; the voltage and current set; input voltage, internal and probe temperature; the charge and energy counters (the energy counter can feed the energy dashboard); the charge phase, state of charge and time left; the program step; the supply link; output on, constant current, protection tripped, STOP latched, charging and recording; and a **STOP** button. With commands allowed, also the **Output** switch and the **Set voltage** and **Set current** numbers (their range is your limits).

The readings (voltage, current, power, the setpoints, the temperatures, the counters, output on, constant current, protection) and the output switch and setpoint numbers show as **unavailable** in Home Assistant while the supply does not answer (link stale or lost, Local mode, no supply): a value that is no longer current never looks current. The supply link, STOP latched, the charge, the program, the recording and the STOP button stay available.

When Home Assistant restarts, the controller announces everything again. Switching discovery or MQTT off removes the device from Home Assistant. Change the **discovery prefix** only if you changed it in Home Assistant's MQTT settings (default `homeassistant`).

## Commands from MQTT

Off by default. Then a client of the broker can only do what makes the supply safer: `…/set/output` with `OFF`, and `…/set/stop` (any message). **STOP always works**, whatever the setting.

With **commands allowed** (it asks once more), a client can also send:

| Topic | Message |
|---|---|
| `…/set/output` | `ON` or `OFF`, in capitals |
| `…/set/v_set` | the voltage, a plain number such as `12.5` |
| `…/set/i_set` | the current, such as `1.5` |
| `…/set/stop_release` | `PRESS` |

Each command goes through the same checks as this web page, as manual control: it is refused above your limits, while a charge or a program owns the output, in Local mode, while STOP is latched or while the supply does not answer, with the usual event ("Setpoint refused"). Switching the output off also ends a charge or a program, as on the Control screen. Events name the source as "MQTT".

A command sent with the **retain** flag is refused (except output off and STOP): a stored "ON" must never switch the output on when the controller connects again. A retained `OFF` or STOP is accepted, and so it runs again at **every** connect; each time the event **Retained MQTT command** says so. To clear it, publish an empty retained message to that topic (with mosquitto: `mosquitto_pub -t rd6024/1a2b3c/set/stop -r -n`); for `set/stop` that presses STOP once more, as any message there does.

A command that could not run within 2 s of its arrival (the controller was busy) is not run late: output ON, a voltage, a current and Release STOP are then refused ("Ignored a late … command"); send it again. Output OFF and STOP always run, however late. STOP is not queued at all: it runs the moment the message arrives. And STOP always wins: a command that arrived before a STOP (from MQTT, this page, the button or anywhere else) but had not run yet is not run after it, so a waiting "Release STOP" or "output ON" can never undo the STOP. Send it again if it is still meant.

A refused command shows as the event **MQTT command refused** with the reason, at most once per topic every 10 s and at most once every 2 s in all; the next one says how many were refused in between. If the broker does not let the controller subscribe to `…/set/+` (its access rules), the status says so and the event **MQTT commands not subscribed** appears: then neither commands nor STOP over MQTT reach the controller.

Anything that can publish to your broker can use the commands: protect the broker with a user name and password.

The counters under the switch say how many messages went out, how many commands were taken and refused, and how often the controller connected since it started.

**Not tried yet:** the messages, the topics, the commands and the Home Assistant configs are tested on a PC; the MQTT client in the firmware is built but has not yet run against a real broker. If something does not arrive, the events list and the status on this page say why.

Related: [Settings: Notifications](help:settings-notifications) (a message on your phone; every event also goes to `…/event` here), [Settings: Interfaces](help:settings-interfaces) (SCPI and Modbus TCP for lab software), [Settings: Device and firmware](help:settings-device) (the backup leaves out the password and the CA certificate).
