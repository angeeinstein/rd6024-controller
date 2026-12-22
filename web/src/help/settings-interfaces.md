# Settings: Interfaces

Lab software can read and set the supply through the controller over the network. There are three ways in, all **off** until you switch them on:

| Interface | Port | For |
|---|---|---|
| **SCPI**, raw socket | TCP 5025 | PyVISA, lxi-tools, EEZ Studio, your own Python scripts |
| **SCPI**, VXI-11 | TCP and UDP 111, TCP 9009 | PyVISA with `TCPIP::…::INSTR`, NI-MAX, LabVIEW: they find the controller by themselves |
| **Modbus TCP** | TCP 502 | pymodbus, pyModbusTCP, Home Assistant's Modbus integration, PLCs |
| **RTU bridge** | TCP 8899 | programs that only know a serial port: the original Riden PC software through a virtual COM port, `rd_probe.py` |

The ports are fixed, so every tool's defaults work.

> **These protocols have no login.** Anyone who can reach the controller on the network can use an interface that is on: no PIN, no password. Prefer **Read only**, switch on only what you use, and fill in the allowed clients.

## The modes

| Mode | What a connected program may do |
|---|---|
| **Off** | Nothing: the port is closed. |
| **Read only** | Read every value; change nothing. Only **output off** and **STOP** are accepted, because STOP always works and switching off is never unsafe. |
| **Control** | Also change the setpoints, the output, presets, protection, the supply's settings and its clock. |

A program's change goes through the same checks as this web page: it is refused above your limits or the available power, while a charge or a program owns the output, in Local mode, while STOP is latched, or while the supply does not answer. The calibration registers (55–62) and the system register (256) are never written, whatever a program asks. Events name the source, for example “SCPI 192.168.1.20”.

## Switch an interface on

1. Tap **Unlock to change** and enter the admin PIN (or just choose a mode: the PIN is asked for).
2. Optional, but better: add your computer or network under **Allowed clients**.
3. Choose **Read only** or **Control** on the interface's card. Control asks once more, because a program can then switch the output on.
4. Copy the address from the card into your tool.

Every change is recorded as an event and shown as a message, for example “SCPI: read only → control; allow list: 2 entries.”, so there is a record of who opened a port (⋯ › Recent events).

At the top, **Address the controller as** chooses the name used in every address: `rd6024.local` (when the controller also answers to it, Settings › Wi-Fi), its own name such as `rd6024-1a2b3c.local`, or its IP address. A `.local` name keeps working when the IP address changes; the IP address works where `.local` names are not resolved.

## Addresses for the tools

| Tool | Address |
|---|---|
| PyVISA, raw socket | `TCPIP::rd6024.local::5025::SOCKET` (set `read_termination` and `write_termination` to `"\n"`) |
| PyVISA, VXI-11 | `TCPIP::192.168.1.50::INSTR` |
| lxi-tools | `lxi scpi --address 192.168.1.50 --raw "*IDN?"` (raw socket, port 5025) |
| EEZ Studio | a TCP/IP instrument, address `rd6024.local`, port 5025 |
| pymodbus | `ModbusTcpClient("rd6024.local", port=502)`; any unit id |
| Home Assistant | the Modbus integration, type `tcp`, host and port 502, holding registers with the supply's scaling (register 10 is the output voltage in 0.01 V on the RD6024) |
| `rd_probe.py`, pyserial | `socket://rd6024.local:8899` |
| Riden PC software | a virtual COM port (for example HW VSP, or com0com with com2tcp) as a TCP client to the controller, port 8899; then choose that COM port in the software. **Not checked yet** (see below). |

## Connected now and allowed clients

Each card lists the programs connected now: their address, since when (“since 11:04:07 (12 min)”, or “connected 12 min ago” while the controller's clock is not set), and for SCPI whether through the raw socket or VXI-11. Connecting and leaving are in the events list, without a message, because scripts connect and disconnect often. At most 2 programs at a time per interface (the RTU bridge: 1). A program silent for 10 minutes is disconnected.

While programs are connected, the status bar shows **“1 remote client”** or **“2 remote clients”** (on a phone a line under it): something else may change the setpoints. Tap it to come here. It is greyed out while the values are not current.

**Allowed clients** is one list for all three interfaces: IPv4 addresses (`192.168.1.20`) or networks (`192.168.1.0/24`), at most 8, each once; IPv6 is not supported. Empty means any address. Programs already connected from an address the new list no longer allows are disconnected at once. Any other address is disconnected at once, without an answer, and the event “… tried to connect … but is not in the allowed clients” is shown (at most once a minute). A network is written with its first address: `192.168.1.0/24` covers 192.168.1.0 to 192.168.1.255; the number after `/` is 0 to 32. `192.168.1.7/24` is refused rather than widened to the whole network on its own; `10.0.0.5/32` is listed as `10.0.0.5`. This web page is not affected by the list.

## SCPI commands

One command per line (ended by a newline), several separated by `;`, at most 256 bytes. Short or long form, any case (`VOLT`, `voltage`); parts in `[ ]` may be left out. Numbers may carry `V`, `mV`, `A`, `mA`, `W`, `mW`, or be `MIN`, `MAX`, `DEF`; switches are `0`, `1`, `ON`, `OFF`. Names follow riden-dongle, so its scripts work here.

| Command | What |
|---|---|
| `*IDN?` | `RIDEN,RD6024,<serial>,<supply firmware>/<controller firmware>` |
| `*RST` | output off; the setpoints stay |
| `*CLS`, `*ESE`, `*ESE?`, `*ESR?`, `*SRE`, `*SRE?`, `*STB?`, `*OPC`, `*OPC?`, `*WAI`, `*TST?` | IEEE 488.2 status; `*TST?` answers 0; `*OPC?` answers 1 once every earlier write was read back from the supply (or failed) |
| `*RCL <n>` | recall preset 1–9 |
| `[SOUR:]VOLT <v>`, `VOLT?` (also `VOLT? MIN`, `VOLT? MAX`) | V set |
| `[SOUR:]CURR <a>`, `CURR?` | I set |
| `VOLT:PROT <v>`, `CURR:PROT <a>` and `?` | OVP and OCP |
| `VOLT:PROT:TRIP?`, `CURR:PROT:TRIP?` | 1 when OVP or OCP has tripped |
| `OUTP:PROT:CLE` | clear a tripped OVP or OCP; the output stays off |
| `VOLT:LIM <v>`, `CURR:LIM <a>` | riden-dongle's names for V set and I set |
| `OUTP <0/1>`, `OUTP?` | output off or on |
| `OUTP:MODE?` | `CV` or `CC` |
| `MEAS:VOLT?`, `MEAS:CURR?`, `MEAS:POW?` | output voltage, current, power |
| `MEAS:VOLT:INP?` | the supply's input voltage |
| `MEAS:TEMP? [SYST\|PROB]` | internal (the default) or probe temperature, °C |
| `MEAS:CHAR?`, `MEAS:ENER?` | Ah and Wh since the output came on |
| `SYST:ERR?`, `SYST:ERR:COUN?` | the error queue (16 entries) |
| `SYST:VERS?` | `1999.0` |
| `SYST:BEEP <0/1>`, `DISP:BRIG <0–5>` and `?` | the supply's buzzer and brightness |
| `SYST:DATE <y>,<m>,<d>`, `SYST:TIME <h>,<m>,<s>` and `?` | the supply's clock (while *Set it automatically* is on under Settings › Supply, the controller soon puts it back) |
| `SYST:STOP` | STOP, exactly as the STOP button (latched) |
| `SYST:STOP:STAT?` | 1 while STOP is latched |
| `SYST:STOP:REL` | release STOP; the output stays off |

A value that is missing or not current answers `9.91E+37` (“not a number”), never 0. A refused command puts its reason in the error queue: −203 *Command protected* (a write in Read only), −221 *Settings conflict* (a charge or program owns the output, Local mode, STOP latched), −222 *Data out of range* (above a limit or the available power), −240 *Hardware error* (the supply does not answer, or the write was not read back), and the usual −102 to −131 for a command that could not be read. A query that fails answers nothing: read `SYST:ERR?` then.

## Modbus TCP and the RTU bridge

Both show **the supply's own register map** with its own scaling, so programs written for the Riden over a serial cable work over the network. Functions 03 and 04 read (at most 125 registers), 06 and 16 write.

| Registers | Read | Write |
|---|---|---|
| 0–19: identity, temperature, output, V set and I set (8, 9), output on (18), preset (19) | from the controller's copy | 8, 9, 18, 19 |
| 32–41 battery, 48–53 clock | from the copy | the clock (48–53), all at once when 53 is written |
| 55–62 calibration | from the copy | **never** |
| 66–72 settings, 80–119 presets | from the copy | 66–72; OVP and OCP (82, 83); presets M1–M9 (84–119), each as a whole when its fourth register is written |
| anything else | forwarded to the supply (slow) | **never** (256 included) |

| Exception | Means |
|---|---|
| 0x01 illegal function | an unknown function, or a write in Read only (output off, register 18 = 0, is still accepted) |
| 0x02 illegal data address | a register that cannot be written; nothing was written |
| 0x03 illegal data value | above a limit or the available power |
| 0x06 server device busy | a charge or program owns the output, Local mode, STOP latched; or a forwarded read while a charge or program runs |
| 0x0B gateway target failed to respond | the value is not current (older than 2 s), the supply does not answer, or the write was not read back |

A write of several registers is checked as a whole: if one is refused, none is written. The RTU bridge answers as device address 1 and drops frames with a bad CRC, as a serial line would.

**Bus time:** the supply answers fewer than 10 queries a second, and the controller's own readings need most of them. Reads from the controller's copy cost nothing; anything forwarded to the supply goes at most twice a second, and not while a charge or program owns the output.

## What you see and what to do

| What you see | What to do |
|---|---|
| “Changing the instrument interfaces needs the admin PIN.” | Enter the admin PIN. The admin session ends after 10 minutes. |
| A sentence in red under a card | The controller refused the change, for example an address it does not accept. Correct it and try again. |
| “… is not the start of its network” | Write the network with its first address (`192.168.1.0/24`), or leave out `/24` for one address. |
| The tool cannot connect | Check that the interface is not Off, that your computer is in the allowed clients, and that 2 programs (the bridge: 1) are not connected already. Try the IP address instead of the `.local` name. |
| PyVISA waits until it times out | Set `read_termination = "\n"` and `write_termination = "\n"` for the raw socket. After an empty answer, read `SYST:ERR?`. |
| “2 remote clients” in the status bar | Programs are connected; in Control they may change the setpoints. Tap it to see which. |
| A value reads `9.91E+37` or Modbus exception 0x0B | The value is not current: the supply does not answer, or it is in Local mode. |
| “… requests from programs were refused …” | A program sent commands that were refused or not understood. A SCPI script sees the reason with `SYST:ERR?`. |

## Not tried yet

The interfaces follow the community's register map and riden-dongle. They are tested on a PC against a simulated supply, not yet with real instrument software. Open points:

* whether the original Riden PC software works through the RTU bridge and a virtual COM port, and which registers outside the map it reads;
* how fast the supply answers forwarded reads (“twice a second” is a careful guess).

Max Power, the update rate and the battery cut-off values have no register on the RD6024 (looked for from 0 to 1000): no program can read or set them.

Related: [Settings: Limits](help:settings-limits) (what every program's change is checked against), [Settings: MQTT](help:settings-mqtt) (Home Assistant without Modbus), [Control](help:control) (STOP and the remote clients chip).
