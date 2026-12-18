# Phase 0: find out what the supply really does

Before any firmware, we measure the supply. The register map, scaling, speed and quirks in the
plan come from community projects for other RD60xx models; this checks them on a real RD6024 (and
works the same on any RD60xx). It takes about an hour.

The probe runs on your PC with a USB-TTL adapter. Later, the ESP32 firmware will offer a
bridge, so the same script can also run over Wi-Fi (`--port socket://rd6024.local:<port>`).

## What you need

- A **USB-TTL adapter with 3.3 V logic** (CP2102, CH340, FT232 …). Only GND, TX and RX are used.
- **Python 3.9 or newer** and pyserial: `py -m pip install pyserial` (Windows) or
  `pip install pyserial`.
- A multimeter.
- **Nothing connected to the supply's output** for the whole phase, except in the optional
  battery check at the end.

## Safety

- **Never connect the adapter's 5 V or 3.3 V pin** to the supply.
- The PC's ground becomes connected to the supply's logic ground. That is probably the output's
  minus (to verify). With nothing on the output this does no harm. If in doubt, use a laptop on
  battery.
- The probe only reads. It writes in exactly two commands, after asking first:
  - `write-test`: the setpoints by one step and back, and the clock. The output must be off.
  - `keypad`: the voltage setpoint with its own value.

  It never writes the output switch, preset recall, settings, calibration or the bootloader
  register. The code refuses those even if asked.

## Step 1: the module header

1. Switch the supply off and unplug it. Remove the Wi-Fi module.
2. Write down the header: number of pins, labels printed on the board, and the pitch. Take a photo.
3. Switch the supply on. With the multimeter, measure every pin against GND and write the values
   in the table:

| Pin | Label | Voltage, supply idle | Note |
|---|---|---|---|
| 1 | | | |
| 2 | | | |
| 3 | | | |
| 4 | | | |
| 5 | | | |

Expected:
- 5 V and GND
- TX from the supply, idle at about 3.3 V
- RX into the supply
- maybe EN (used by the `TTL+EN` setting)

Logic at 3.3 V is to be confirmed. **A TX line idling at 5 V would need a level shifter for the
ESP32.**

## Step 2: supply settings

In the supply's system settings menu (see its manual):

- **Interface (UART Interface):** `TTL`
- **Baud rate:** 9600 to start
- **Address:** 1

Also note the **firmware version** shown at boot: ________

## Step 3: wiring

| Adapter | Supply header |
|---|---|
| GND | GND |
| RX | TX of the supply |
| TX | RX of the supply |

Find the adapter's port: on Windows in Device Manager (`COM5` …), on Linux `/dev/ttyUSB0`.

## Step 4: the probe

Run these from the repository folder, replacing `COM5` with your port. Each command adds its
results to `rd-probe-results.json`.

```bash
python tools/rd_probe.py --port COM5 --baud 9600 identify
```

`identify` shows the model, serial and firmware. **No answer:**
- swap TX and RX
- check GND
- check the interface setting (TTL), the baud rate and the address

```bash
python tools/rd_probe.py --port COM5 --baud 9600 dump --scan 0-300
```

`dump` reads every known register and decodes it, and `--scan` also reads the unknown ones (read
only). **Compare V set, I set and V in with the display.** Then switch the output on at 5 V from
the front panel (nothing connected) and run `dump` again to check V out. Switch the output off.

```bash
python tools/rd_probe.py --port COM5 --baud 9600 speed
```

Then repeat `speed` for each baud rate the supply offers. Change the rate in the supply's menu
first, and pass the same value with `--baud`. The important numbers are **rate/s** and
**device** for the status block. They decide how often the controller can read the supply.

```bash
python tools/rd_probe.py --port COM5 --baud 115200 watch --csv watch.csv
```

`watch` shows live values. Use the baud rate that worked best in `speed`. While it runs:
1. Turn the voltage knob.
2. Change the current.
3. Switch the output on and off (nothing connected).

The lines marked `*` show the changes, and their timing tells how fast front-panel changes reach
the controller. Stop with Ctrl+C.

```bash
python tools/rd_probe.py --port COM5 --baud 115200 keypad
```

`keypad` is interactive and needs you at the supply. It checks whether reading alone locks the
front panel, and how long a write keeps it locked.

```bash
python tools/rd_probe.py --port COM5 --baud 115200 write-test
```

`write-test` needs the output off. It times writes and read-back, and sets the supply's clock.

```bash
python tools/rd_probe.py report --md rd-probe-results.md
```

`report` turns the results file into Markdown.

## Step 5 (optional): battery mode and back-feed

Only with a small battery, e.g. a single 18650 cell with a fuse, and only if you are comfortable
with it.

1. **Battery mode:** output off, connect the battery to the output, run `dump`. What do
   `battery_mode` and `v_battery` show?
2. **Back-feed:** put an ammeter (mA range) in series with the battery. With the supply switched
   off at its input, does current flow from the battery into the supply? How much?

## What to send back

- `rd-probe-results.json` (and `watch.csv` if you made one)
- the filled-in header table and the firmware version
- a photo of the header
- anything that surprised you

From that, `docs/hardware/rd6024.md` is written, and the firmware's Modbus driver is built on
measured numbers.

## Trying it without a supply

The simulator pretends to be an RD60xx, which is handy for checking the setup:

```bash
python tools/rd_sim.py --port 5020
```

```bash
python tools/rd_probe.py --port socket://127.0.0.1:5020 identify
```
