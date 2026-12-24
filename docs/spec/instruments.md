# Instrument interfaces: SCPI, Modbus TCP, the RTU bridge

Phase 6 (PLAN 8.2) gives lab software three ways into the controller:

| Interface | Port | For |
|---|---|---|
| **SCPI**, raw socket | TCP 5025 | PyVISA (`TCPIP::<ip>::5025::SOCKET`), lxi-tools, EEZ Studio, Python scripts |
| **SCPI**, VXI-11 | TCP/UDP 111 (portmapper), TCP 9009 (core channel) | PyVISA with auto-discovery (`TCPIP::<ip>::INSTR`), LabVIEW, NI-MAX |
| **Modbus TCP** | TCP 502 | pymodbus, pyModbusTCP, Home Assistant's Modbus integration, PLCs; the Riden register map |
| **RTU bridge** | TCP 8899 | raw Modbus RTU frames over TCP: the original Riden PC software through a virtual COM port, `tools/rd_probe.py --port socket://<host>:8899` |

The command set follows riden-dongle (PLAN 8.2) where it has one, so scripts written for it work
here too. The API is in [`api.md`](api.md#instrument-interfaces).

[Rules for all three](#rules-for-all-three) · [SCPI](#scpi) · [Modbus TCP](#modbus-tcp) ·
[The RTU bridge](#the-rtu-bridge) · [Settings](#settings) · [Waiting for phase 0](#waiting-for-phase-0) ·
[Code](#code) · [Not tested](#not-tested)

## Rules for all three

- **Off by default.** These protocols have no login: anyone on the network who can reach the
  port can use them. Each interface is switched on in Settings › Interfaces, which needs the admin
  PIN (like the limits). **The allow list is the real protection:** the client limits below keep
  the controller responsive, but they do not keep anyone out who can reach the port. Use `read`
  where control is not needed, and list the PCs that may connect.
- **A mode per interface:**

  | Mode | Reads | Writes |
  |---|---|---|
  | `off` | port closed | — |
  | `read` (read only) | everything | refused, except output off and STOP |
  | `control` | everything | setpoints, output, presets, protection, settings, clock |

  Output off and STOP are accepted in `read` too: **STOP always works, from every source**
  (CLAUDE.md), and switching off is never unsafe. In SCPI that is `*RST`, `OUTP OFF` and
  `SYST:STOP`; in Modbus a write of 0 to register 18 alone. Releasing STOP and clearing a tripped
  protection need `control`. **They never wait:** not behind a `*OPC?` or `*WAI` (SCPI and
  VXI-11), not behind a forwarded read (Modbus, the bridge).
- **Allowed clients:** an optional list of up to 8 IPv4 addresses or networks (`192.168.1.0/24`,
  `10.0.0.5`). Empty means any. A refused client is disconnected at once, with no answer. A network
  with host bits set (`192.168.1.7/24`) is refused with a sentence, never widened silently to
  `192.168.1.0/24`; so are IPv6 entries and duplicates. A changed list disconnects at once the
  clients it no longer allows. Every change of these settings raises `interfaces_changed` (info,
  e.g. "SCPI: read only → control; allow list: 2 entries"), so there is a record of who opened a
  port.
- **The same guard as the web UI.** A write from an interface is a request from the source
  `remote` (shown in events as "SCPI 192.168.1.20", "Modbus TCP …", "RTU bridge …"). It is
  refused like the same request from the web UI:
  - above the limits in force or the power budget (the setpoint is not written);
  - while a charge or a run owns the output, in Local mode, with STOP latched, or while the
    supply link is not `ok`.
  - The calibration registers (55–62) and the system register (256) are **never written**, by
    any interface, whatever the request (CLAUDE.md).
- **Missing data is never a number.** A reading that is stale or missing answers SCPI's
  "not a number", `9.91E+37`, and Modbus exception 0x0B (gateway target device failed to
  respond). Never 0, never the last value as if it were current. A value counts as current while
  the supply link is `ok` and its register group was read at most 2 s ago (the status block,
  read 8 to 9 times a second) or 5 s ago (the slow groups: temperature, battery, clock, settings,
  presets; with the long read the first two come with every status and the others every 3 to 4 s,
  slower when the scheduler backs off; the recorder's rule too). Identity and calibration never change for one supply: once read, they count while the
  link is `ok`.
- **Clients:** at most 2 at a time per interface (SCPI: the raw socket and VXI-11 together; the
  RTU bridge: 1), and 1 per address and interface (SCPI: 2, a raw socket and a VXI-11 session from
  one PC). When an interface or an address is full, a client silent for over 30 s is closed to make
  room; otherwise the new one is refused. A client silent for 10 min is disconnected, and TCP
  keepalive (after 60 s idle, every 10 s, 3 tries) frees the slot of one that vanished. Received
  data goes into the protocol as far as it can take it, with the protocol running in between, so
  a TCP segment longer than 1 KB is fine when the protocol can work through it (two VXI-11
  `device_write`s of 512 bytes that TCP sent as one segment). Only what the protocol cannot take
  yet (a client sending while its `*OPC?` waits) is kept, up to 1 KB per client; more closes the
  client. `SYST:STOP`, `OUTP OFF` and `*RST` in kept lines still run at once (SCPI, `*OPC?`
  below). On Modbus TCP and the bridge the requests waiting behind a forwarded read are kept as
  received, up to 1 KB and the frame being received (all of it scanned for output off, below);
  more closes the client. On VXI-11 (and the portmapper) the calls waiting for room to answer are
  kept the same way, up to 1 KB and the call being received (VXI-11 below); more closes the
  client. Each segment is copied out of the network stack at once, so no Wi-Fi
  receive buffer is held while a client waits. A client that closes its side still gets what it
  is owed (at most 10 s), then the connection closes.
- **Events:** the first connect or disconnect of an address on an interface raises
  `remote_connected` or `remote_disconnected` (info) at once; further ones within a minute are
  counted into one summary a minute ("SCPI: 3 connections and 3 disconnections from 192.168.1.20
  in the last minute (1 connected now)"), so a client that reconnects in a loop cannot flood the
  event ring. A refused connection (not allowed, or no room) raises `remote_refused` (warning, at
  most one a minute, with the number refused since). Portmapper lookups (VXI-11) are not clients:
  they are not listed and raise no events (at most 2 at a time, closed 2 s after their answer).
- **Bus time:** the supply answers fewer than 10 queries a second, and the controller's own poll
  takes most of them. Reads are answered from the controller's own copy of the registers when it
  has one, so they cost no bus time. Anything else is forwarded to the supply at most twice a
  second, and only while no charge or run owns the output (a charge needs its readings on time).
  The psu task sends a forwarded read as one transaction of its own (the bus has one owner), after
  a pending STOP and the queued writes. One is on its way at a time for the whole controller, and
  the next starts at least 500 ms after the previous one ended (5 s after one the supply did not
  answer), so the controller's own poll and a STOP wait for at most one forwarded transaction. A
  request waits up to 2 s for its turn (then exception 0x06) and 3 s for the supply's answer
  (then 0x0B). In Local mode it is refused with 0x06 (no traffic, so the front panel unlocks).
- **mDNS:** while SCPI is on, the controller also advertises `_scpi-raw._tcp` (5025),
  `_lxi._tcp` and `_vxi-11._tcp`, so lxi-tools and PyVISA find it.

## SCPI

**Raw socket (5025):** one command line per `\n` (a `\r` before it is ignored), up to 256 bytes
(a longer line is dropped with −363); several commands on one line are separated by `;`. The
answers of all queries on a line come as one line, separated by `;`, ended by `\n`. Commands are
executed in order. A client may send many lines, or many queries on one line, without reading in
between: the answers go out as each query runs, and a query runs only while the 1 KB of answers
not read yet has room for the longest answer (144 bytes, `SYST:ERR?`'s), its `;` and the line's
`\n`. Otherwise the line waits there until the client reads, and goes on. So 40 lines of `*IDN?`,
or 40 `*IDN?` on one line, get every answer, however TCP splits them. Commands that are not
queries never wait for this, and `SYST:STOP`, `OUTP OFF` and `*RST` (in the rest of the waiting
line and in the lines after it) run at once, as behind a `*OPC?` (below). A client that never
reads fills the input and the 1 KB kept beyond it and is then closed. A client that closes its
sending side still gets every answer it is owed (within 10 s).

**VXI-11:** the ONC RPC portmapper (program 100000 version 2, TCP and UDP 111; `NULL` and
`GETPORT`) points the core channel (program 0x0607AF, version 1) to TCP 9009. The procedures
`create_link`, `device_write`, `device_read`, `device_readstb`, `device_clear` and
`destroy_link` are served; the other procedures of the core channel answer error 8 (operation
not supported). One link at a time for the whole controller (a second `create_link` answers
error 9, out of resources); the abort channel is not offered (its port is 0, as the
specification allows). `create_link` answers `maxRecvSize` 512: longer messages come as several
`device_write`s, the last with the END flag, which ends a line like `\n`. When the END comes
with the 512-byte input full and no room for that `\n`, the complete lines in the input stay and
run, and the END is kept for the last line: its `\n` is added once the lines before it have run,
and it runs in its turn (63 lines of `*CLS` and then `OUTP OFF` in one 512-byte write run all of
them). Until then that line counts as complete: `SYST:STOP`, `OUTP OFF` and `*RST` in it run at
once while a `*OPC?` waits (as below), and nothing sent later joins it. Only an input that is all
one line with no `\n` is dropped with −363 (it is longer than 256 bytes). A `device_read` returns
one answer line (or `requestSize` bytes, or up to `termChar`), and waits up to its `io_timeout`
(at most 60 s) for one: for a `*OPC?` to finish, or until it answers error 15 (I/O timeout) when
nothing was asked. A line whose answers are longer than the 1 KB output (40 `*IDN?` on one line)
is read in parts: while the line waits for room, a read returns what is there without END (the
client reads again, as VISA does until END), and the last part comes with END. Other calls on the channel are still answered while a read waits (RPC replies
carry their xid), so a `device_write` with `SYST:STOP` runs at once; a second `device_read`
answers error 15 at once. A `device_write` is taken as far as the 512-byte input has room; while a
`*OPC?` waits and the input is full, it is answered with the number of bytes taken (VXI-11's
way), and what the client sends again of the rest, a `SYST:STOP` included, runs once there is
room: a client that fills the input behind a waiting `*OPC?` and then sends `SYST:STOP` in a
`device_write` of its own has it run when the wait ends (at most 10 s). The command language is the same as on the raw socket.

**VXI-11 replies are sent before more calls are taken:** a client may send many calls at once
(pipelined `device_write`/`device_read` pairs); they are answered in order as it reads. A call is
taken only while the client's 1,400-byte reply buffer has room for the longest reply a call can
get, 1,064 bytes (a `device_read` of 1,024 bytes: 36 bytes of RPC header, error, reason and
length, then the data; 4 bytes of record mark); otherwise what is queued is sent and the calls
wait until the client reads. A waiting `device_read`'s answer waits for the same room. Without
this, two pipelined pairs that each write a line of 30 `*IDN?` (720 bytes of calls, 1,952 bytes
of replies) closed the client as one that did not read its answers. **STOP still never waits:**
while calls wait for room, `SYST:STOP`, `OUTP OFF` and `*RST` in every `device_write` already
received (up to 1 KB of calls, above) run at once, with the raw socket's rules (complete lines
only, also a line that spans several writes or began in the input; `SYST:STOP` once and marked
as run; `OUTP OFF` and `*RST` quietly now and again in their place). The calls themselves only run
in order, so every read gets the answer to the queries before it. A client that reads nothing
fills its 1 KB of calls and is then closed. The portmapper on TCP takes a call only with room for
its longest reply (36 bytes with the mark).

**Parsing:** keywords in short or long form, any case (`VOLT`, `voltage`, `Volt`); optional
parts in `[ ]` may be left out; a numeric suffix `1` is accepted on every keyword (`OUTP1`);
numbers with units `V`, `MV`, `A`, `MA`, `W`, `MW` (`MA` is milliampere here, not mega) and the
words `MIN`, `MAX`, `DEF`; booleans `ON`, `OFF` or a number (rounded; not 0 is on). After a `;`, a
header without a leading `:` is first tried below the path of the command before it
(`SOUR:VOLT 5;CURR 1` sets `SOUR:CURR`), then from the root (`VOLT:PROT 50;CURR 2` sets `CURR`):
scripts that never learned the path rule work too. Common commands (`*WAI`, `*CLS`, …) and a header
that names nothing leave the path as it is; every line starts at the root. The scans that run
`SYST:STOP`, `OUTP OFF` and `*RST` early (`*OPC?` below, VXI-11 above) read each header with the
same resolver (`resolve_header`), so they find these commands in every spelling the parser takes:
`OUTP:STAT ON;*WAI;STAT OFF` switches off at once (the path `OUTP` stays across `*WAI`), so does
`OUTP:STAT ON;*WAI;STAT 0`, and `SYST:ERR?;STOP` stops at once; `STAT OFF` on a line of its own is
no command (−113 in its turn) and runs nothing. Only a clear off runs early: `OUTP ON`, `OUTP 1`, a
bad or a second parameter wait for their turn. A `SYST:STOP` that ran early is marked as run, not
removed: in its turn it does not run again but still sets the path, so `*OPC?;SYST:STOP;ERR?` asks
`SYST:ERR?` as it does without the wait. The mark is the byte 0x01 in place of the command's first
character; so that no client can send it, every byte below 0x20 except tab, `\r` and `\n` is
refused where it arrives (raw socket and VXI-11): the command that holds one fails with −102 and
never runs early.

**Answers:** V with 3 decimals, A with 4, W with 3, the input voltage with 2, temperatures with 1,
Ah and Wh with 3; a missing or stale value `9.91E+37`. `MIN`, `MAX`, `DEF` of `VOLT` and `CURR`
are 0, the limit in force, and 0; of `VOLT:PROT` and `CURR:PROT` the setpoint (they cannot be below
it), the model's ceiling (62 V, I max × 1.05), and the ceiling. A query whose answer is not a
number (`OUTP:MODE?`, `SYST:DATE?`, `SYST:TIME?`) fails when the value is not known: no answer, −240
in the queue. `*IDN?` names what is not known yet `unknown`.

**Commands:**

| Command | What |
|---|---|
| `*IDN?` | `RIDEN,RD6024,<serial>,<supply firmware>/<controller firmware>`; model and serial from the supply |
| `*RST` | output off; setpoints unchanged (a reset must never switch anything on). While a charge or a run owns the output, −221 and nothing changes: VISA drivers send `*RST` when they connect, and that must not end a charge; `OUTP OFF` and `SYST:STOP` are the deliberate ways to end it |
| `*CLS`, `*ESE`, `*ESE?`, `*ESR?`, `*SRE`, `*SRE?`, `*STB?`, `*OPC`, `*OPC?`, `*WAI`, `*TST?` | IEEE 488.2 status, per client (`*ESR?` answers 128, power on, after connecting); `*TST?` answers 0. `*OPC?` answers 1 (and `*WAI` lets the next command run) once every write accepted before it, from any source, is confirmed: at some moment since then no write was queued or on the wire, every accepted setpoint was read back (or given up), and a status read sent after the last write had arrived. Writes that follow, such as a running ramp's, do not hold it up; after 10 s it answers 1 anyway with −240 in the queue. Commands after it wait, except `SYST:STOP`, `OUTP OFF` and `*RST` (in any spelling, the path rule included: Parsing above): those in the waiting line and in every complete line received while it waits run at once (`SYST:STOP` once, marked as run so the commands after it keep its path; `OUTP OFF` and `*RST` once more in their place, so the end state is the one of the commands in order). That holds for the lines in the 512-byte input and for those kept beyond it on the raw socket (up to 1 KB more, Clients above; a line may start in one and end in the other): 64 lines of `VOLT?` and then `OUTP OFF` switch the output off at once. A line counts once its `\n` has arrived; one longer than 256 bytes is dropped with −363 in its turn, so nothing of it runs early either. |
| `*RCL <n>` | recall preset 1–9 (as the web UI's Recall) |
| `[SOURce:]VOLTage[:LEVel][:IMMediate][:AMPLitude] <v>` and `?` (also `? MIN`/`? MAX`) | V set |
| `[SOURce:]CURRent[:LEVel][:IMMediate][:AMPLitude] <a>` and `?` | I set |
| `[SOURce:]VOLTage:PROTection[:LEVel] <v>` and `?` | OVP (M0), as `PUT /api/protection` |
| `[SOURce:]CURRent:PROTection[:LEVel] <a>` and `?` | OCP (M0) |
| `[SOURce:]VOLTage:PROTection:TRIPped?`, `[SOURce:]CURRent:PROTection:TRIPped?` | 1 when OVP or OCP has tripped |
| `OUTPut:PROTection:CLEar` | clear a tripped OVP/OCP; the output stays off |
| `[SOURce:]VOLTage:LIMit <v>`, `[SOURce:]CURRent:LIMit <a>` | riden-dongle's names: the same as setting V set and I set |
| `OUTPut[:STATe] <bool>` and `?` | output on or off |
| `OUTPut:MODE?` | `CV` or `CC` |
| `MEASure[:SCALar]:VOLTage[:DC]?`, `…:CURRent[:DC]?`, `…:POWer[:DC]?` | output voltage, current, power |
| `MEASure[:SCALar]:VOLTage:INPut?` | the supply's input voltage |
| `MEASure[:SCALar]:TEMPerature[:THERmistor][:DC]? [SYSTem\|PROBe]` | internal (default) or probe temperature, °C |
| `MEASure[:SCALar]:CHARge?`, `…:ENERgy?` | Ah and Wh since the output came on |
| `SYSTem:ERRor[:NEXT]?`, `SYSTem:ERRor:COUNt?` | the error queue (16 entries; on overflow the last is −350) |
| `SYSTem:VERSion?` | `1999.0` |
| `SYSTem:BEEPer[:STATe] <bool>` and `?`, `DISPlay:BRIGhtness <0–5>` and `?` | supply settings |
| `SYSTem:DATE <y>,<m>,<d>` and `?`, `SYSTem:TIME <h>,<m>,<s>` and `?` | the supply's clock (while the controller sets it by itself, Settings › Supply, a time more than 3 s off is soon put right again; the same goes for registers 48–53), written as a whole: the other half as the supply's clock stands now. That is this client's last clock write (advanced by its age) while the readings do not show it yet: a write is only queued, so `SYST:DATE 2027,1,2;:SYST:TIME 23,59,58` must not take the old date back from the readings. A clock read sent after the write that is within 2 s of it shows it; from then on, or 10 s after the write at the latest (it failed, or someone else set the clock), the readings count: the clock as read, advanced by the age of that reading |
| `SYSTem:STOP` | STOP, exactly as the STOP button (latched). With a parameter it stops anyway, then reports −108 |
| `SYSTem:STOP:STATe?` | 1 while STOP is latched |
| `SYSTem:STOP:RELease` | release the latch (the output stays off), as `POST /api/stop/release` |

**Errors** go into the error queue as `<code>,"<text>"`, with the controller's sentence as the
text where there is one:

| Code | When |
|---|---|
| −102 Syntax error, −113 Undefined header, −108 Parameter not allowed, −109 Missing parameter, −104 Data type error, −131 Invalid suffix | the command could not be read |
| −224 Illegal parameter value | a word that is not one of the command's (`MEAS:TEMP? FOO`) |
| −203 Command protected | a write in `read` mode |
| −221 Settings conflict | the guard refused it: a charge or run owns the output, Local mode, STOP latched; or the write queue is full |
| −222 Data out of range | above a limit or the budget, or out of the parameter's range |
| −240 Hardware error | the supply link is not `ok`; a value the command needs is not known; a write of this client that was accepted failed later (each client's writes carry its tag, so only the writer hears of it); `*OPC?` gave up after 10 s |
| −350 Queue overflow | more than 16 errors: the 16th becomes −350 |
| −363 Input buffer overrun | a line longer than 256 bytes |
| −410 Query INTERRUPTED | an answer that does not fit (a guard: a query waits for room instead, so it does not happen) |

A query that fails answers nothing (raw socket) or an empty answer (VXI-11), and puts its error
in the queue: SCPI clients read `SYST:ERR?` after an empty answer. Over VXI-11 the empty answer
keeps its place: after one `device_write` of `VOLT? BAD` and `CURR?` on two lines, the first
`device_read` gets the empty answer and the second the current (a line where only some queries
failed answers with the others).

## Modbus TCP

A Modbus TCP server (MBAP header, any unit id) that **shows the supply's own register map**
(PLAN 2.2), with the supply's own scaling, so tools written for the Riden over a serial cable work
over the network.

- **Functions:** 03 (read holding registers) and 04 (read input registers, the same map), 06
  (write one register), 16 (write several). Others answer exception 0x01.
- **Reads** of at most 125 registers:
  - from the controller's copy when every register of the range is in a group the controller
    reads: identity (0–3), temperature (4–7), status (8–18; 8–20 on range models such as the
    RD6012P), battery (32–41), clock (48–53), calibration (55–62, read only), settings (66–72),
    presets (80–119). A range with a group that is not current (above) answers exception 0x0B.
  - a range with any other register (19, and 20 on most models, is not in the status block; see
    [Waiting for phase 0](#waiting-for-phase-0)) is forwarded to the supply as one read (bus time,
    above); while a charge or run owns the output, or in Local mode, exception 0x06 (server device
    busy). An exception of the supply itself is passed on.
- **Writes** go through the same service functions as the web UI, register by register:

  | Registers | As |
  |---|---|
  | 8, 9 | V set, I set (`POST /api/output`) |
  | 18 | output on or off |
  | 19 | preset recall |
  | 48–53 | the clock, written as a whole when register 53 (seconds) is written |
  | 66–72 | settings (`PUT /api/supply/settings`) |
  | 82, 83 | OVP, OCP of M0 (`PUT /api/protection`) |
  | 84–119 | presets M1–M9 (`PUT /api/supply/presets/<n>`), a preset written as a whole when its fourth register is written |

  Any other register, and **always 55–62 and 256**, answers exception 0x02 (illegal data
  address); nothing is written. A write of several registers is checked as a whole first (every
  register writable, every value in its register's range, the mode) and must stay within one
  request: one row of the table, one preset. A range that spans two requests (18–19, 82–87, a
  measurement register between 8 and 18) answers 0x02, so a write is never applied in part.
  The registers before the completing one (48–52, a preset's first three) are kept for that
  connection for 10 s and answered as written. A clock part that was not written is taken from
  the connection's last clock write (advanced by its age) while the copy does not show it yet,
  as for SCPI (a time written right after a whole clock keeps the new date), else from the copy's
  clock advanced by the copy's age; a preset part from the copy, unless that preset was written
  and not read back yet (its copy may be old); else the write answers 0x0B.
- **Output off never waits:** while a request waits for a forwarded read, later requests of the
  same client wait in order, except a write of 0 to register 18 (function 6, or 16 with that one
  register), which runs and is answered at once. Everything the client sent is scanned for such
  requests, however many requests wait before one (up to 1 KB of them, above); the others keep
  their order and run once the forwarded read is answered. The scan stops at a frame that cannot
  be framed (Modbus TCP: the connection closes there anyway). Values are scaled with the model
  from the copy's identity (register 0; register 20 on range models); without a current
  identity, 0x0B.
- **Replies are sent before more requests are taken:** a client that sends many requests at once
  gets them answered as it reads. While the client's 1,400-byte reply buffer has no room for the
  largest reply (260 bytes), its ordinary requests wait, and only output off is taken, as above.
  A client that reads nothing fills its 1 KB of requests and is then closed.
- **A write is answered once it is accepted** (queued for the supply), as the supply itself
  answers before the value applies; a write that fails later shows in the events (`write_failed`).
- **Exceptions for refusals:** `read` mode → 0x01 (illegal function), except register 18 = 0
  (output off) on its own; a value out of its register's range or above a limit → 0x03 (illegal
  data value); a conflict (owner, Local, STOP latched) or a full write queue → 0x06 (busy); the link
  not `ok`, or a value the request needs not known → 0x0B.
- **A write of several registers applies all or nothing:** a request is checked whole before any
  of it is queued, and the writes it needs (one per setting for 66–72) are queued all or none, so
  a write of 66–67 with room for only one write answers 0x06 and changes neither.

## The RTU bridge

Raw Modbus RTU frames (address, function, data, CRC-16) over a TCP connection, answered with the
same register view and the same rules as Modbus TCP: the controller is the device at address 1
(the supply's default). It is for programs that only know a serial port:

- **The original Riden PC software**, through a virtual COM port that is connected to TCP 8899
  (for example HW VSP or com0com with com2tcp on Windows). Whether this software works this way
  is **not known yet**: it is checked with the owner's PC when the supply is on the bench.
- **`tools/rd_probe.py --port socket://rd6024.local:8899`**: phase 0 measurements through the
  ESP32 over Wi-Fi. Reads of unknown registers are forwarded, so `scan` and `scan-diff` work;
  writes keep the rules above.

A frame with a bad CRC is dropped, as on a serial line. Frames are delimited by the length the
function implies (functions 1–6: 8 bytes; 15 and 16: 9 plus the byte count) or, for any other
function, by the inter-frame gap (3.5 characters at 9,600 baud ≈ 4 ms); a frame cut short by the
gap is dropped. Only address 1 is answered; a broadcast (address 0) and other addresses get no
answer and change nothing. The scan for output off behind a forwarded read (above) covers frames
whose length the function gives; it stops at a frame with a bad CRC (a serial device drops it
with everything after it) and at one that only the gap ends (everything up to the gap belongs
to it).

**The UDP portmapper** answers anyone in the allow list with at most 28 bytes per request of at
least 40 (no amplification). As with every UDP portmapper, a forged source address can direct one
such small answer per datagram at another host; the allow list limits who is answered at all.

## Settings

`GET /api/interfaces` and `PUT /api/interfaces` (admin), stored in NVS under the new key
`remote/cfg` (a blob with version, size and CRC, as the others):

```json
{"scpi": {"mode": "off|read|control", "vxi11": true},
 "modbus_tcp": {"mode": "off|read|control"},
 "rtu_bridge": {"mode": "off|read|control"},
 "allow": ["192.168.1.0/24"]}
```

The ports are fixed (above), so the defaults of every tool work. A change takes effect at once:
switching an interface off closes its port and its clients. A port that cannot be opened (still in
use by a connection that is closing) is tried again every 30 s. A blob of another version or
size, or with a wrong CRC, leaves every interface off.

## Waiting for phase 0

These parts follow the community register map and riden-dongle; they are checked on the RD6024
when the supply is on the bench:
- which registers outside the map the Riden PC software reads, and whether it works through the
  bridge at all;
- the settings registers beyond 66–72 (Max Power, update rate, cut-off; PLAN 2.2): until they
  are known, they are not written (exception 0x02), only forwarded for reading;
- how fast the supply answers forwarded reads (the 2 per second above is a careful guess);
- what register 19 (preset) reads back on the RD6024. Libraries such as `riden` read 0–19 in one
  request, which is forwarded today because 19 is not in the status block (8–18). If 19 reads
  something useful, the status block becomes 8–19 and such reads come from the copy.

## Code

| Where | What |
|---|---|
| `src/core/remote.{h,cpp}` | What the interfaces share: the modes, `RemoteSupply` (the supply as typed requests; there is no register write, so 55–62 and 256 cannot be reached), the register copy and its freshness rules. |
| `src/core/scpi.{h,cpp}` | The SCPI parser, the command table, the error queue and the 488.2 status registers. Portable; it calls an interface the firmware implements, so the host tests use a fake supply. |
| `src/core/modbus_view.{h,cpp}` | The register view: which range is served from the copy, which is forwarded, which write maps to which request, the exception for each refusal. Portable, host-tested. |
| `src/core/modbus_tcp.{h,cpp}`, `src/core/rtu_frame.{h,cpp}` | MBAP and RTU framing (the RTU CRC is the one in `modbus_rtu`), and the scan that takes an output off from anywhere in what was received. |
| `src/core/modbus_stream.{h,cpp}` | The requests of one Modbus TCP or bridge client in the order they may run: all in order, or while a forwarded read is on its way only output off. Host-tested. |
| `src/core/rx_spill.{h,cpp}` | Received bytes into a protocol in chunks, running it in between; the rest kept up to 1 KB, where a waiting SCPI session scans it for `SYST:STOP`, `OUTP OFF` and `*RST` (`Session::run_urgent_in`). Host-tested. |
| `src/core/oncrpc.{h,cpp}` | ONC RPC / XDR for the portmapper and the VXI-11 core channel; the record reader keeps the calls that wait (1 KB), and `Vxi11Core::step` takes them in order only with room for the longest reply, running `SYST:STOP`, `OUTP OFF` and `*RST` of the waiting `device_write`s at once meanwhile (`Session::run_urgent_ahead`). Host-tested. |
| `src/core/netmask.{h,cpp}` | The allowed-clients list (addresses and CIDR networks). |
| `src/app/instruments.{h,cpp}` | The TCP/UDP servers (one task), the clients, mDNS, the settings, the link to the psu service as source `remote`. ESP-IDF 5.2 allows at most 16 BSD sockets and the web server keeps 10, so the task uses lwIP netconns (not counted against that limit) with an event callback that wakes it: the design of one `select` loop without socket descriptors. Its 12 KB stack (as httpd's: a write runs the same service calls) is in PSRAM (it never writes flash); the high-water mark is logged when the first client leaves. Clients live in PSRAM only (refused when there is none). |
| `src/app/api_instruments.cpp` | `GET`/`PUT /api/interfaces`. |

## Not tested

Nothing of this has run on the real controller. The protocol code is tested on the PC against a
fake supply (`test_host/fake_remote.h`), with a fuzz that proves no SCPI line and no Modbus write
of any address or range reaches 55–62 or 256; the netconn servers, mDNS, the forwarded reads
through the psu task, and the real tools (PyVISA, lxi-tools, pymodbus, the Riden PC software)
need the board.
