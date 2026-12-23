# Working agreements for rd6024-controller

ESP32-S3 firmware (ESP-IDF, PlatformIO) plus a React web UI that controls Riden RD60xx power
supplies (RD6024 first) over Modbus, with battery charging and benchlink. Start with
[`docs/PLAN.md`](docs/PLAN.md): goals, architecture and decisions (section 11). The hardware facts
are in [`docs/hardware/`](docs/hardware).

**Principle (D0): good rather than easy.** Make no compromises on functionality or performance
for a simpler build. Earlier projects (VibraShock, windtunnel-controller, can-tool, benchlink) are
sources of lessons, not templates to copy.

## Branches, pull requests, merging

- **Never work on `main` directly.** Work on a branch; changes reach `main` only through a pull
  request.
- **Pull requests:**
  1. Open the pull request as a **draft**.
  2. Run the checks locally.
  3. Ask Codex on the draft (`@codex review`). Check each finding, fix the real ones, answer and
     resolve the threads, and ask again until it finds nothing.
  4. Push the fixes together, not one push each.
  5. Mark the pull request ready. That runs CI once.
- **Larger or safety-relevant changes** (the guard, the charger, Modbus writes, OTA) also get a
  separate review with a fresh context, one area each.
- **Merging, now (development phase):** merge the pull request yourself once CI is green, Codex has
  no open finding and there is no conflict. Use a merge commit, then tell the owner.
- **Merging, later:** once the controller is in real use, or others use it, new features and larger
  changes wait for the owner's OK. The owner says when that point is reached.
- **Write down what could not be tested** in the pull request, e.g. anything that needs the real
  supply.

## Checks before pushing

```bash
python -m unittest discover -s tools/tests -v        # tools: probe, simulator, embed script, profiles
python tools/gen_profiles.py --check                 # charge profiles valid and built in
python tools/gen_programs.py --check                 # example programs built in
python tools/release.py check --base origin/main     # version raised if the firmware changed (git fetch --tags first)
```

```bash
cmake -S test_host -B build/host && cmake --build build/host -j && ctest --test-dir build/host --output-on-failure
```

The second line builds and tests the portable core (`src/core`) on the PC, with sanitizers.

```bash
cmake -S test_bench -B build/bench && cmake --build build/bench -j && python test_bench/test_bench.py
```

This one does the same for the Benchlink device (`src/bench`), with Benchlink's own test tool; it needs
`pip install websockets`.

```bash
(cd web && npm ci && npm run typecheck && npm test && npm run build && npm run e2e)
```

The next line covers the web UI: types, unit tests, build, and browser tests against the mock.

```bash
pio run -e esp32s3
```

The last line builds the firmware. It also builds the web UI and embeds it, through
`tools/embed_web.py`.

**A change is done only when it builds and its tests pass.**
- `src/core` stays portable: no ESP-IDF or Arduino includes, no exceptions, no RTTI. Time is
  passed in, never read.
- The firmware build must have 0 warnings.

## Hardware safety

- **Never write** these registers, in any code or tool, whatever the source of the request:
  - the calibration registers (55–62)
  - the bootloader/system register (256)

  The only exception would be a later calibration page, which is an owner decision (PLAN 4.1).
- **Real supply:** reading is always fine. Before the first time a new kind of write or behaviour
  runs on the real supply (output on, a new register, a charge profile on a real battery), tell
  the owner what will happen and wait for the OK.
- **The supply must stay safe on its own:** its setpoints are always ones that are safe if the
  ESP32 stops (PLAN section 3). Every setpoint passes the guard.
- **Missing data is never 0.** Stale values are shown as stale.
- **STOP always works,** from every source, with no preconditions.

## Firmware rules (from VibraShock; they apply once the firmware exists)

- **The `nvs` partition never moves.** `partitions_ota.csv` keeps `nvs` at its offset, or devices
  lose their settings on update.
- **NVS keys keep their meaning and format.** New settings go into new keys.
- **OTA rollback is a crash test only.**
  - `app_main` ends with `ota_mark_valid()`.
  - Every init before it warns and continues on missing hardware, a missing supply included.
  - Only `nvs_flash_init` may hard-fail.
- **Pin the PlatformIO platform** and bump it only on purpose.
- **Keep the httpd limits in step:** `max_uri_handlers` must cover every endpoint, or the extra
  ones silently 404.
- **Internal RAM is the real limit.** Tasks that never write flash get PSRAM stacks. Print heap at
  each boot stage.
- **Every pull request that changes the firmware or the web UI raises the last number of
  `FIRMWARE_VERSION`** and gives it a section in the CHANGELOG. CI checks this, and publishes the
  version as a GitHub pre-release after the merge (RELEASING.md, D18). The owner decides on the first
  two numbers, and on making a pre-release a full release after testing it on the board.

## Documentation

- **CHANGELOG.md:** every user-facing change gets a line: under the new version's section when the
  firmware changes, otherwise under `## [Unreleased]`. The next version takes those lines along.
- **Decisions** go in PLAN section 11 (later `docs/decisions.md`): numbered, dated, with the
  reason, so they are not re-argued. A decision the owner made is changed only with the owner.
- **README and the docs:** keep them current when behaviour or setup changes.
- **On-card format:** anything a recording writes to the SD card updates the card's `FORMAT.md`
  text in the same change.
- **Help pages:** once the web UI exists, a change to a screen updates its help article in the
  same pull request.
- **Write for a person reading it the first time:** plain words in the UI, the tool output and the
  docs. Give exact numbers from the code, and the reason for each choice.
- **Commands for the owner:** the owner works on Windows with PowerShell and PlatformIO.

## Other repositories

- **benchlink** (`angeeinstein/benchlink`): use its ESP32 library; changes to it are made there,
  as pull requests in that repository, never as a copy here (D4). Writing there needs the owner's
  OK.
- **VibraShock** and the other projects: read only.

## Never commit

- secrets, Wi-Fi passwords, device keys, `LOCAL_NOTES.md`
- build output (`.pio/`, `dist/`, `node_modules/`)
- the probe's working files
- the Riden manual PDF (copyrighted; facts go into `docs/hardware/rd6024.md`)
