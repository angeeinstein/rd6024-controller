# Phase 0: find out what the supply really does

Before any firmware, we measure the supply. The register map, scaling, speed and quirks in the
plan come from community projects and the manual ([rd6024.md](rd6024.md)); this checks them on
the real RD6024. The tools work the same on any RD60xx.

There are two questions:
1. **What does the supply do over Modbus?** Registers, scaling, speed, keypad lock, the
   registers of the newer settings. The easiest way to find out is the **micro USB port**: no
   wiring, no adapter.
2. **How will the ESP32 connect?** It goes on the **8-pin communication module connector** on the
   back, in place of the Wi-Fi module. `TTL` mode is the goal. The fallbacks on the same pins are
   `RS485` mode, or the ESP32 pretending to be the Wi-Fi module. The manual says "TTL is not
   available now", but your unit offers it in the menu, so we test it. The firmware does not use
   USB; part A uses it only because it is the easiest way to measure.

**Keep the original Wi-Fi module until B4 is done:** it is the only way to record its protocol.

Everything runs on your PC with `tools/rd_probe.py`. Later, the ESP32 firmware offers a bridge, so
the same script also runs over Wi-Fi.

## What you need

- **Python 3.9 or newer** and pyserial: `py -m pip install pyserial` (Windows) or
  `pip install pyserial`.
- A **micro USB cable**. The supply has a CH340 USB-serial chip; Windows may need its driver.
- For part B: a **USB-TTL adapter with 3.3 V logic** (CP2102, CH340, FT232 …), **or the ESP32-S3
  board with the bridge firmware** (below), some jumper wires, and a multimeter.
- **Nothing connected to the supply's output** for the whole phase, except in the optional
  battery check.

## Safety

- The probe only reads. It writes in exactly two commands, after asking first:
  - `write-test`: the setpoints by one step and back, and the clock. The output must be off.
  - `keypad`: the voltage setpoint with its own value.

  It never writes the output switch, preset recall, settings, calibration or the bootloader
  register. The code refuses those even if asked.
- `sniff` never sends a byte.
- **While a tool talks to the supply, its keys are locked** (only the power button works). This is
  normal for Riden supplies and ends 3 s after the tool stops.
- **Never connect the adapter's 5 V or 3.3 V pin to the supply.**
- The PC's ground becomes connected to the supply's logic ground, which is probably the output's
  minus. With nothing on the output this does no harm.

Each command below adds its results to `rd-probe-results.json` in the current folder. Replace
`COM5` with your port: on Windows it is in Device Manager, on Linux it is `/dev/ttyUSB0`.

## Part A: over USB (the register map, speed and behaviour)

1. On the supply, open the system settings, then **Communication**:
   - **Interface:** USB
   - **Address:** 1
   - **Baud rate:** the highest offered (note it: ________)
2. Note the **firmware version** under System Information: ________
3. Connect the micro USB port to the PC.

```bash
python tools/rd_probe.py --port COM5 --baud 115200 identify
```

`identify` shows the model, serial and firmware.

```bash
python tools/rd_probe.py --port COM5 --baud 115200 dump --scan 0-300
```

`dump` reads and decodes every known register; `--scan` also reads the unknown ones (read only).
**Compare V set, I set and V in with the display.** Then switch the output on at 5 V (nothing
connected), run `dump` again to check V out, and switch it off.

```bash
python tools/rd_probe.py --port COM5 --baud 115200 speed
```

Repeat `speed` for each baud rate the supply offers. Change it in the menu first, and pass the same
value with `--baud`. The numbers that matter are **rate/s** and **device** for the status block.

```bash
python tools/rd_probe.py --port COM5 --baud 115200 watch --csv watch.csv
```

`watch` shows live values while you change things. Turning the knob will not work, because the
keys are locked while it runs. That is itself a result: note whether the **output button** still
works. Stop with Ctrl+C, then change V and I on the panel, and run `watch` again for a few seconds
to see that the new values arrive.

```bash
python tools/rd_probe.py --port COM5 --baud 115200 keypad
```

`keypad` is interactive: when do the keys lock and unlock? Note whether the **Update Rate**
setting (Low/Mid/High) changes how fast `watch` shows changes.

```bash
python tools/rd_probe.py --port COM5 --baud 115200 write-test
```

`write-test` needs the output off. It times writes and read-back, and sets the clock.

```bash
python tools/rd_probe.py --port COM5 --baud 115200 scan-diff
```

`scan-diff` finds the registers of the settings that are not in the known map. It asks what you
are going to change, sends nothing while you change it (so the keys unlock), and then shows which
register changed. Change one at a time, and use values you can recognise:

| Setting | Change | Register found |
|---|---|---|
| Max Power | e.g. to 1000 W | |
| Update Rate | Low → High | |
| Battery charger cut-off current | e.g. to 150 mA | |
| Battery charger cut-off temperature | e.g. to 45 °C | |
| Temperature unit | °C → °F | |
| Take OK, Take Out, Boot Power, Buzzer, Backlight | one each | (known: 66–72, to confirm) |
| Display style (home style) | 0 → 1 | |
| Data group M1 voltage | to 12.34 V | (known: 84) |

Change everything back afterwards. Leave the interface, address and baud rate alone during
`scan-diff`: changing them breaks the connection.

## Part B: the Wi-Fi module header (how the ESP32 will connect)

### B1. The 8-pin connector

1. Switch the supply off and unplug it. Remove the Wi-Fi module.
2. Write down the connector: labels on the board, pitch, which side pin 1 is. Take a photo of the
   connector and of both sides of the module, so the module's traces show which pins it uses.
3. Switch the supply on. Measure every pin against GND:

| Pin | Label | Voltage, interface = TTL | Voltage, interface = WiFi | Used by the module? |
|---|---|---|---|---|
| 1 | | | | |
| 2 | | | | |
| 3 | | | | |
| 4 | | | | |
| 5 | | | | |
| 6 | | | | |
| 7 | | | | |
| 8 | | | | |

Expected:
- 5 V and GND
- TX from the supply, idle at about 3.3 V
- RX into the supply
- maybe EN, and the rest unused or for the RS485 board

If you can, also note how much current the 5 V pin may supply (a regulator marking near the
connector helps). The ESP32-S3 with Wi-Fi draws peaks of 300–500 mA.

**A TX line idling at 5 V would need a level shifter for the ESP32.**

### The ESP32-S3 as the adapter (if you have no USB-TTL adapter)

`tools/esp32_bridge` is a small firmware that makes the ESP32-S3 board a USB-TTL adapter. The
board's native **USB** port becomes a serial port on the PC (in Device Manager: "USB Serial
Device (COMx)"). Everything the PC sends goes out on GPIO17, everything that arrives on GPIO18
comes back, at the baud rate the PC opens the port with. `rd_probe.py` works through it unchanged.
It uses the same pins as the controller firmware, so the wiring can stay.

Flash it once, over the board's **UART** port, so the native USB port stays free for the bridge
(PowerShell, in the project folder):

```powershell
cd tools\esp32_bridge
pio run -t upload --upload-port COM7
```

`COM7` is the UART port's number in Device Manager. Then plug a second cable into the board's
**USB** port: that is the port for `rd_probe.py` (`--port COM8`, the new "USB Serial Device").
The board's log on the UART port (115200 baud) shows the baud rate the PC set and how many bytes
went each way, which helps when nothing answers.

Wiring for B2 and B3: **GPIO17 to the supply's RX, GPIO18 to the supply's TX, GND to GND**. For B4
(listen only): **GPIO18 and GND only**.

**First do B1 and measure the supply's TX pin.** The ESP32-S3's pins take at most 3.3 V: a TX that
idles at 5 V would damage it and needs a level shifter first. **Never connect the board's 5 V or
3.3 V pin to the supply.**

The bridge adds about 1 ms of USB delay to each answer, so `speed` through it reads a little
slower than the supply really is; the controller firmware talks to the UART directly and does not
have that delay.

### B2. TTL mode

1. Interface **TTL**, address 1, a baud rate (start at 9600).
2. Wire the adapter: adapter GND to header GND, adapter RX to the supply's TX, adapter TX to the
   supply's RX.

```bash
python tools/rd_probe.py --port COM6 --baud 9600 identify
```

If it answers, run `speed` at each baud rate, as in part A. TTL might answer more slowly or more
quickly than USB, and that is what the firmware will see.

No answer? Swap TX and RX, check GND and the settings. If it still does not answer, try B3.

### B3. RS485 mode on the same pins

The RS485 board probably only converts the same serial line to RS485. Set Interface to **RS485**,
keep the wiring from B2, and run `identify` again. If it answers, the header works in this mode
too, and `speed` follows.

### B4. What the Wi-Fi module says (listen only)

This shows what the supply and its own module exchange in WiFi mode. We need it only if neither
TTL nor RS485 works, but it is quick:

1. Interface **WiFi**, the original module plugged in.
2. Connect **only GND and the adapter's RX** to the supply's TX pin, e.g. with a clip on the header
   pin next to the module.

```bash
python tools/rd_probe.py --port COM6 --baud 115200 sniff --log sniff-supply-tx.txt
```

3. Switch the supply on. After a minute, stop with Ctrl+C.
4. Move the adapter's RX to the module's TX pin and repeat with `--log sniff-module-tx.txt`.

If the text looks like garbage, try `--baud 9600`, 57600 or 921600.

## Part C (optional): battery mode and back-feed

Only with a small battery, e.g. a single 18650 cell with a fuse, and only if you are comfortable
with it.

1. **Battery terminal:** output off, connect the battery to the **green battery terminal** and
   the black one, then run `dump`. What do `battery_mode` and `v_battery` show? Repeat on the red
   output terminal.
2. **Back-feed:** put an ammeter in series. With the supply switched off at its input, does current
   flow from the battery into the supply? Check on the green terminal and on the red one.
3. **The supply's own cut-off:** what is the lowest cut-off current the menu allows (10 mA or
   100 mA; the manual gives both), and can it be switched off? With the cell nearly full on the
   green terminal, set the output to 4.10 V and 0.5 A: at which current does the output switch off
   by itself? This decides whether a lead-acid float or a nickel trickle (a few mA) can run on the
   green terminal, or whether the supply's cut-off would end it.

## What to send back

- `rd-probe-results.json`, plus `watch.csv` and `sniff-*.txt` if you made them
- the filled-in tables
- the firmware version and the baud rates offered
- photos of the header and the module
- anything that surprised you

From that, the measured part of [rd6024.md](rd6024.md) is written, and the firmware's Modbus driver
is built on measured numbers.

## Trying it without a supply

The simulator pretends to be an RD60xx:

```bash
python tools/rd_sim.py --port 5020
```

```bash
python tools/rd_probe.py --port socket://127.0.0.1:5020 identify
```
