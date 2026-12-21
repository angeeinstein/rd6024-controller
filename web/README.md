# Web UI

The controller's web page: React 19 + TypeScript + Vite, state in zustand (PLAN section 7, D2).
It is built into the firmware image: `tools/embed_web.py` runs the build, gzips `dist/` and
writes `src/generated/web_assets.{c,h}`, so one OTA update carries the firmware and the UI.

The contract with the firmware is [`docs/spec/api.md`](../docs/spec/api.md). Its types are in
`src/api/types.ts`; the mock device in `mock/` implements it for development and tests.

## Needs

Node.js 18 or newer (22 LTS recommended) with npm. The firmware build needs it too: without it,
`tools/embed_web.py` stops with "Node.js 18+ is needed to build the firmware's web UI".

## Commands

Run them in `web/` (PowerShell or any shell):

| Command | What it does |
|---|---|
| `npm ci` | installs the exact versions from `package-lock.json` |
| `npm run dev:mock` | the UI with the mock device on http://localhost:5173: no hardware needed |
| `npm run dev` | the UI, with `/api` and `/ws` passed to a real controller: `DEVICE_URL` (default `http://rd6024.local`). PowerShell: `$env:DEVICE_URL="http://192.168.1.50"; npm run dev` |
| `npm run typecheck` | TypeScript, strict |
| `npm test` | unit tests (Vitest): store, WebSocket reconnect and history backfill, formatting, API errors, the mock |
| `npm run build` | the production build in `dist/` (hashed file names) |
| `npm run e2e` | browser tests (Playwright, Chromium): builds, starts the mock, opens every screen at 360×740, 768×1024 and 1920×1080 in dark and light, and runs the main flows. Once per machine: `npx playwright install chromium`. With `SHOTS_DIR=<folder>` it keeps a screenshot of every screen. |
| `npm run preview:mock` | the built `dist/` with the mock |

From the repository root, `python tools/embed_web.py` builds (only when something here changed)
and embeds; `--skip-build` embeds an existing `dist/`; `--check` exits 1 when the generated files
are out of date.

## Layout

```
index.html          the page; sets the theme before the first paint
src/api/            types.ts (from the spec), client.ts (REST, errors as sentences), ws.ts (live socket)
src/store/          app.ts (status, supply state, events), live.ts (heartbeat + socket), series.ts
                    (chart buffers), clock.ts (device time), route.ts, theme.ts
src/chart/          TimeChart.ts (canvas chart, ported from windtunnel-controller), ChartPanel.tsx
src/ui/             shell parts: StatusBar (with STOP), Modal, dialogs (confirm, keypad, PIN),
                    ValueInput (slider + ± + keypad), overlays and toasts, waitForReboot
src/views/          Control, battery/, automation/, files/, settings/ (one page each, loaded when
                    opened)
src/help/           one Markdown article per screen (<topic>.md), opened by the "?" buttons
src/styles/         global.css: dark (default) and light themes, colours per quantity
mock/               device.ts (the simulated controller), plugin.ts (Vite middleware + WebSocket),
                    charge.ts, automation.ts, recorder.ts, interfaces.ts (SCPI, Modbus TCP, bridge)
test/               Vitest unit tests
e2e/                Playwright browser tests
```

## Rules

- **Missing data is never 0:** `null` from the device is shown as "—", and stale values are
  greyed out (offline, supply link not OK, Local mode).
- **STOP always works:** the red button sends `{"type":"stop"}` over the WebSocket *and*
  `POST /api/stop`, with no preconditions.
- **Errors are the device's sentences:** a refused request (409, 422) is shown as it comes.
- **A change to a screen updates its help article** (`src/help/<screen>.md`) in the same pull
  request: short, numbered steps, and a "What you see | What to do" table.
- **The connection dot** follows the 1 s heartbeat (`/api/status`) and goes offline after 3.5 s
  without an answer, so one WebSocket hiccup does not make it flap.
- **The chart redraws on `requestAnimationFrame`,** not per message. After a reconnect, the
  missed samples come from `GET /api/history`, so the chart has no holes.
- **The page reloads itself** when `/api/status` reports another `fw.ui_hash` (after an update).
- **Size:** everything is served gzipped from flash; keep the UI well under 300 KB gzipped
  (`embed_web.py` prints the total). Larger screens are loaded with `React.lazy`. System fonts
  only.
- **Exact versions** in `package.json`; `package-lock.json` is committed.

## Mock device

`mock/device.ts` simulates an RD6024 with a 10 Ω load (CV and CC), the limits (60 V, 24 A,
1440 W) and a 100 W input budget, so refusals can be tried: 12 V with a 10 A limit is refused
with "12 V × 10 A = 120 W is more than the 100 W the input can deliver". It has STOP latching,
Local mode, protection trips, events, a 30 min history ring, presets, Wi-Fi with a scan list,
firmware upload and install (the mock "restarts" for 4 s), and the admin PIN **1234** (five
wrong PINs lock unlocking for 30 s). Its clock starts unset, so the page sends the browser's time
(`POST /api/time`). `POST /api/_mock {"refuse_ota": true}` is a test hook of the mock only: it
makes uploads answer 409 before the body, as while a charge runs.

The instrument interfaces (`mock/interfaces.ts`): `GET` and `PUT /api/interfaces` with the admin
check (401) and the controller's checks (422 for an unknown mode or a bad address in `allow`), and
`"remote": {"clients": n}` in the state and the status; every change raises `interfaces_changed`
and a changed allow list disconnects the clients it no longer allows. There are no sockets; fake clients come
from the test hook `POST /api/_mock {"remote_clients": [{"interface": "scpi", "address":
"192.168.1.20", "via": "socket"}]}` (the list connected now: new ones raise `remote_connected`,
missing ones `remote_disconnected`, an address outside `allow` raises `remote_refused`; 409 when
the interface is off or full). `{"remote_errors": 3}` sets the refused-requests count, and
`{"interfaces_reset": true}` switches everything off and empties the allow list.
