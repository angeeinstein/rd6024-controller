# tools

| File | What |
|---|---|
| `rd_probe.py` | Phase 0 probe: identifies an RD60xx, reads and decodes its registers, measures speed, watches live values, tests the keypad lock and writes, makes a report. Steps in [`docs/hardware/phase0.md`](../docs/hardware/phase0.md). |
| `rd_sim.py` | A simulated RD60xx on a TCP port (Modbus RTU frames), for trying the probe and later the firmware without a supply |
| `gen_profiles.py` | Checks the charge profiles in [`profiles/`](../profiles) against the format in [`docs/spec/charging.md`](../docs/spec/charging.md) and writes them into the firmware as `src/core/profiles_builtin.inc`. Run it after changing a profile; `--check` only checks and fails when the generated file is out of date (CI runs that). |
| `gen_programs.py` | Embeds the example programs in [`programs/`](../programs) into the firmware as `src/core/programs_builtin.inc` (the built-in programs of `GET /api/programs`). It checks only what embedding needs (UTF-8, strict JSON, `format` 1, a name, at most 32 KB); the program rules are C++ and `test_host/test_program.cpp` validates every embedded program with the core. Run it after changing an example; `--check` fails when the generated file is out of date (CI runs that). |
| `release.py` | Checks that a change to the firmware raised its version (`check`, on every pull request) and publishes a new version as a GitHub pre-release (`publish`, only in CI on `main`). See [RELEASING.md](../RELEASING.md). |
| `version_stamp.py` | PlatformIO pre-build step: makes a changed `FIRMWARE_VERSION` reach the image header in an incremental build. |
| `rec2csv.py` | The reader of record for recordings (format: [`docs/spec/recording-format.md`](../docs/spec/recording-format.md)): turns the raw part files (`p1.rec`, `p2.rec`, ...) into the same CSV as the controller's export, byte for byte, with the same choices (`--delimiter`, `--decimal`, `--time`, `--tz-offset-min`, `--values`, `--from-s`, `--to-s`, `--bom`/`--no-bom`). The marker column is on, as in the API: it reads `marks.bin` next to the first part (or `--marks FILE`); `--no-marks` leaves the column out. The byte order mark is on by default, for Excel. Skips and counts damaged records. Standard library only. |
| `rdlib.py` | Shared: Modbus RTU framing, model table, register map, decoding |
| `tests/` | Tests: `python -m unittest discover -s tools/tests -v` |

Needs Python 3.9 or newer and `pyserial` (`pip install -r tools/requirements.txt`); `rec2csv.py`
needs nothing else.

```powershell
python tools\rec2csv.py r12\p1.rec r12\p2.rec --delimiter semicolon --decimal comma -o bench.csv
```

The golden recordings in `tests/data/` are written by the C++ tests; after a deliberate format
change, regenerate them with `RDC_UPDATE_GOLDEN=1` (see `test_host/rec_samples.h`).
