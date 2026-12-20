# Recording: named recordings, the long history, export

This spec covers three parts of phase 4 (PLAN 5, 7.2 and 9.2):
- **named recordings** of the channels into the controller's flash: started by hand, or with a
  charge or a run;
- the **long history**: always on, days of a few channels at coarse buckets;
- the **export**: CSV with the windtunnel choices, and the raw file.

The API is in [`api.md`](api.md#recording). The file format is in
[`recording-format.md`](recording-format.md). That page becomes the SD card's `FORMAT.md` once a
card is supported.

[What already exists](#what-already-exists) · [Recordings](#recordings) · [Storage and space](#storage-and-space) ·
[Writing](#writing) · [After a reboot](#after-a-reboot) · [Markers](#markers) ·
[Recording with a charge or a run](#recording-with-a-charge-or-a-run) · [Long history](#long-history) ·
[Export](#export) · [The Files screen](#the-files-screen) · [Code](#code) · [Not tested](#not-tested)

## What already exists

- The **RAM history** (`src/core/history.h`): every channel at the status rate (200 ms) for the
  last 30 min (9,000 slots), in PSRAM. It feeds the live chart and `GET /api/history`. It is lost
  on a reboot.
- The **chart** exports the visible range as CSV or PNG.
- **Charge sessions** keep their own summary and curve in the battery's history (`charging.md`).
  A recording adds the full data next to it.

## Recordings

A recording is a named set of channels at a chosen time step, kept until it is deleted.

| Choice | Values | Default | Why |
|---|---|---|---|
| Name | 1–48 characters | `Recording <YYYY-MM-DD HH:MM>`, or `Recording <n>` without a clock | Shown in the Files screen and in the file name of the CSV. |
| Channels | any of the 9 in `api.md` (`out1.v`, `out1.i`, `out1.p`, `out1.v_set`, `out1.i_set`, `out1.on`, `in.v`, `temp.int`, `temp.ext`), at least 1 | `out1.v`, `out1.i`, `out1.p`, `out1.on` | Fewer channels make the recording last longer. |
| Time step | `every reading` (each status read, nominally 0.2 s), 1, 2, 5, 10, 30, 60 s | 1 s | "Every reading" keeps each read with its own time. A step of 1 s or more keeps the minimum, maximum and mean of the reads in it, so short peaks are not lost. |

**One recording runs at a time.** Every recording writes to the same small flash, so two at once
would halve each one's length. A charge or a run that would start its own recording while
another runs adds markers to the running one instead and says so (below).

**A recording ends** in one of these ways:

| `end` | When | Text |
|---|---|---|
| `stopped` | Stop in the UI or `POST /api/recordings/stop` | "Stopped." |
| `session_ended` | 60 s after the charge or run it belongs to ended | "The charge ended; recorded 60 s more." |
| `full` | the space for recordings is used up | "The flash is full: the recording stopped at 3 h 12 min. Delete old recordings to make room." |
| `max_duration` | the recording's own optional limit (`max_duration_s`) | "Stopped after the set 2 h." |
| `error` | a write failed 3 times in a row | "The recording stopped: writing to the flash failed (<reason>)." |
| `parts` | a 16th restart would start part 17 | "Stopped after 16 restarts of the controller." |

The 60 s after a session's end show the voltage settling with the output off. That matters for a
battery's rest voltage.

**Gaps:** a time step with no status read (link lost, the supply not answering) is stored as a
gap: its sample count is 0 and its values are missing. Gaps are counted. The Files screen shows
"clean" or "3 gaps, 41 s in all". A channel without a value in a read (for example `temp.ext`
without a probe) is stored as missing (NaN) in that read only. Missing data is never 0.

- **A status read** is a reading with at least one fresh value. A reading with no fresh value at
  all (the supply did not answer) adds nothing: in "every reading" no record, in a time step no
  read. A value counts only when it is fresh and a finite number.
- **Counting:** a gap is a run of gap records (a link loss of 41 s at 1 s steps is one gap of
  41 s, not 41 gaps). A bad record counts as a gap record. In "every reading" a gap is a hole of
  more than 1 s (5 nominal reads) between two readings, or from the part's start to its first
  reading; its length is the hole less one nominal read (200 ms).

## Storage and space

- **Where:** LittleFS at `/data/rec/` now. On the SD card later (D11), the same format in
  `/sdcard/rd/rec/`.
- **Layout:** one directory per recording, `/data/rec/r<n>/`, holding:
  - `info.json`: name, channels, time step, source, state, end and part list. It is written
    atomically (temporary file, then rename) at the start, at a rename, at a new part and at the
    end. It is never written per sample.
  - `p<k>.rec`: the data of part k, from 1 (format below). It is append-only.
  - `marks.bin`: the markers, append-only.
- **Ids:** `r<n>`, counting up and never reused while the directory exists.
- **At most 64 recordings.** Listing reads 64 small `info.json` files. More would make the list
  slow over Wi-Fi.
- **Space:** recordings may use the flash's free space minus a reserve of 256 KB. The reserve keeps
  room for the battery library, charge sessions, programs and settings files. The long history is
  a fixed file made at the first boot, so it never competes for space later.
- **Size per time step:**

  | Time step | Bytes per record | Records |
  |---|---|---|
  | every reading | 8 + 4 × channels | one per status read, about 5 per second |
  | 1 s and more | 4 + 12 × channels | one per time step |

  Example: the default 4 channels at 1 s is 52 B/s, or 187 KB per hour. The `littlefs` partition
  is 1.8 MB (1,900,544 B). With about 1.2 MB free, that is about 6.5 h. At 10 s it is about
  65 h. The UI shows this estimate before the start, from `GET /api/recordings` `space`.
- **Low space:** the event `recording_low_space` comes once when less than 10 minutes, or less
  than 5 % of the recording's own size so far, remain at the current rate.
- **Full** is a clean stop with `end: full`, never an error and never a silent overwrite. Old
  recordings are only deleted by the user.

## Writing

- **The psu task never writes the flash.** After each status read it hands the reading (time,
  9 values, a "fresh" flag per value) to the recorder. It uses a ring of 64 readings in PSRAM,
  which is 13 s at 5 Hz. When the ring is full, readings are dropped and counted
  (`dropped_readings` in the recording's info), never blocked on.
- **The recorder task** (low priority, PSRAM stack) folds readings into records and appends them.
  It writes when 4 KB are pending or 30 s have passed, whichever comes first. Each write is
  followed by an `fsync`. A 4 KB write is cut so the file ends on a 4 KB boundary, so the next
  `fsync` has no partly written block to copy.
- **Late readings:** a reading older than the current time step (or, in "every reading", older
  than the last reading) is dropped and counted.
- **A long silence** (no reading for 10 minutes at 1 s steps) owes hundreds of gap records. They
  are written in batches of what the write buffer holds, never all at once; a reading that would
  close the next step waits in the ring until they are out.
- **Why 30 s and 4 KB:** LittleFS copies the last, partly written block of a file at every
  `fsync`. Writing every 5 s would erase a 4 KB block about 17,000 times a day. Writing in whole
  blocks, or at most every 30 s, keeps that below 3,000 a day, spread over the free blocks by
  LittleFS's wear levelling. The cost: a power cut loses at most the last 30 s. A clean reboot
  (OTA, the Restart button) flushes first.
- **Each record carries a CRC-16.** A write torn by a power cut damages at most the records of the
  last write. A reader skips records whose CRC fails and counts them (`bad_records`). Their time
  steps show as gaps.

## After a reboot

A recording that was running when the controller stopped goes on after the reboot as a **new
part** (`p2.rec`, ...), with the same channels and time step. Until a recording is stopped, it
should not stop because the controller restarted; that would lose the hours after the restart
without anyone noticing.

- The marker "The controller restarted." is added at the start of the new part, with the gap's
  length when the clock was set before and after the restart. Otherwise it says the length is not
  known.
- A recording that belongs to a charge or a run goes on only if that session goes on after the
  reboot. Runs do not resume, so a run's recording ends with `end: session_ended` and the 60 s tail
  is recorded. A charge that resumes (`charging.md`) keeps its recording going.
- At most 16 parts. The next restart ends the recording with `end: parts`, so a controller in a
  boot loop does not fill the flash with tiny parts.
- **49.7 days:** in "every reading" a part's times are 32-bit milliseconds. A part that reaches
  2^32 − 1 ms is closed and the next one starts at once, with the same channels, at the first
  reading that did not fit. No reading is lost and it is not a restart: the marker is "A new part
  started after 49 days (the time field's limit).", not "The controller restarted.". Such a part
  counts toward the 16 (16 parts of 49 days are over two years).
- The Files screen shows the parts as one recording, with a gap at each restart.

## Markers

Markers are points in time with a sentence: the user's notes and the controller's events.

- **Events:** every event raised while the recording runs is stored as a marker with its level,
  name and text: charge phases, program steps, auto-off, STOP, link loss, setpoint changes from
  the front panel. `program_step` comes at most every 30 s (`automation.md`).
- **Notes:** `POST /api/recordings/<id>/markers {"text"}` adds a note now, while the recording runs.
  With `"t_s"` it adds one at a time inside a finished recording.
- **Size:** a marker takes 256 B, so a whole event fits (name 32 B, text 214 B); a note's text is
  at most 214 bytes. 1,000 markers come to 256 KB.
- At most 1,000 markers per recording. Notes after that are refused (409). Events after that are
  counted but not stored (`markers_dropped`).

## Recording with a charge or a run

- `POST /api/charge/start` takes `options.record`; `POST /api/run/start` takes `record` next to the
  request. Either is `false`, or `{"channels": [...], "step_s": 10, "name": null}`.
  - **Charges** default to on: `out1.v`, `out1.i`, `out1.p`, `temp.ext` at 10 s, named after the
    battery and the start ("NMC 4S 5Ah, 2026-12-20 14:03"). A charge takes hours, and its full
    curve is often wanted later.
  - **Runs** default to off: a sweep already has its result table, and a soft start is short.
- The recording starts with the session, marked with the session's name. It ends 60 s after the
  session ends (`end: session_ended`), unless it was stopped before.
- **If a recording already runs**, no second one starts. The session's events go into the
  running recording as markers, and the start answer carries
  `"record_note": "Recording \"Bench test\" is already running; the charge's events are marked in it."`.
- **If there is no space** for at least 10 minutes at the chosen rate, the check says so, as a
  warning and not a refusal: "There is room for only 8 min of recording; the charge starts without
  one." The session is more important than its recording.

## Long history

The long history is always on. It keeps a few channels for days, so "what did the output do last
night" can be answered without having started a recording.

- **Two tiers in one fixed file**, `/data/hist/long.bin`, made at the first boot:

  | Tier | Bucket | Kept | Records |
  |---|---|---|---|
  | fine | 1 min | the last 2 days | 2,880 |
  | coarse | 10 min | the last 30 days | 4,320 |

- **Each record** (52 B) holds:
  - the bucket's start as Unix minutes, the sample count and a CRC-16;
  - `out1.v` and `out1.i` as minimum, maximum and mean;
  - `out1.p` as mean and maximum;
  - `out1.on` as the mean, which is the fraction of the bucket with the output on;
  - `temp.int` and `temp.ext` as the mean.

  The two tiers come to 7,200 × 52 B = 374,400 B, plus a 512 B header.
- **Writing:** each tier is a ring, and its next slot follows from its time. The fine tier is
  written every 10 minutes (ten records at once), the coarse tier every 10 minutes (one record).
  A crash loses at most 10 minutes; the RAM history still has them until the reboot.
- **The 10-min buckets** are merged from the 1-min ones (minimum of the minima, maximum of the
  maxima, means weighted by the sample counts), so both tiers agree.
- **It needs the clock:** records are keyed by Unix time, so the long history is written only
  while the clock is set. Before the clock is set, the 1-min buckets wait in RAM for up to 60
  minutes, keyed by the time since boot, and are then written with their real times. A bucket
  goes to the Unix minute nearest to its start, so its time is off by at most 30 s. Older ones
  are dropped and counted.
- **Gaps:** a bucket without readings (the controller was off, or the supply did not answer) has a
  sample count of 0 and is sent as `null`. A minute in which readings came but none had a fresh
  value is written with count 0. A minute without any reading is not written at all: its slot
  still holds a minute from 2 (or 30) days before, which a reader takes as no data.
- **Range rule:** a range that starts within the last 2 days is answered from the fine tier, any
  other from the coarse tier. The range is cut to what the tier holds (the last 2,880 minutes, or
  the last 4,320 10-min buckets) and to the current minute. The buckets not yet written (up to
  10 minutes) come from RAM.
- **In the UI:** the chart on the Control screen gets the ranges "Live (30 min)", "2 days" and
  "30 days". The last two read the long history.

## Export

`GET /api/recordings/<id>/csv` streams the CSV; it is not built in memory. The choices are the
windtunnel export dialog's:

| Choice | Values | Default |
|---|---|---|
| `delimiter` | `comma`, `semicolon`, `tab` | `comma` |
| `decimal` | `point`, `comma` (refused with `comma` as the delimiter) | `point` |
| `time` | `utc` (ISO 8601), `local` (with `tz_offset_min` from the browser), `seconds` (since the start) | `utc` when the clock was set, else `seconds` |
| `values` | `mean`; `all` (min, mean and max columns for time steps of 1 s and more) | `mean` |
| `markers` | `true`: a last column `marker` with the text of markers at that row's time step | `true` |
| `bom` | `true`: the UTF-8 byte order mark (EF BB BF) first. Excel on Windows needs it to read the file as UTF-8 and show `°C` right; other programs ignore it or can be told `false` | `true` |
| `from_s`, `to_s` | a part of the recording | all |

- **The header row** names each column with its unit, for example `time_utc,out1.v_V,out1.i_A`.
  With `values=all` it is `out1.v_min_V,out1.v_mean_V,out1.v_max_V`. A channel without a unit
  (`out1.on`) has none. The time column is `time_utc`, `time_local` or `time_s`. Lines end in
  CRLF, the text is UTF-8 (after the byte order mark, with `bom=true`), and a missing value is an
  empty cell.
- **Rows:** one per time step, at its start; in "every reading" one per reading. A time step that
  is a gap or a bad record is a row with empty value cells; a bad reading has no row.
- **Times:** `utc` is ISO 8601 with milliseconds, `2026-12-20T14:03:00.000Z`; `local` adds the
  offset, `2026-12-20T15:03:00.000+01:00`; `seconds` counts from the recording's start with three
  decimals (`12.200`), with the parts placed as in `/data` (`t0_s`). A part recorded without a
  clock has an empty time cell for `utc` and `local`.
- **Numbers** have the decimals of their channel (out1.v 3, out1.i 4, temp 1, ...), rounded half
  away from zero.
- **Markers** go into the row whose time step (in "every reading": from that reading to the next)
  holds their time. Markers before the first row go into the first, after the last into the
  last. Several are joined with ` | `. A marker cell is always quoted, with `"` doubled.
- **A part's length**, which places the next part without a clock: time steps × step, or the
  time of the last reading.
- **The local time** uses one offset for the whole file: the ESP32 has no time zone database. When
  daylight saving time changed during the recording, the UI says that the times after the change
  are off by an hour, and offers UTC.
- **The file name** is `<name>_<YYYY-MM-DD_HHMMSS>.csv` from the start, in UTC, or `<name>.csv`
  without a clock. Only ASCII letters, digits, `-` and `.` are kept; every other character (a
  UTF-8 character counts once) becomes `_`, runs of `_` become one, and `_` and `.` at the ends
  are dropped (no hidden file). At most 48 bytes of the name are kept. An empty result is
  `recording`. "Bürotest: 5 A" becomes `B_rotest_5_A_2026-12-20_140300.csv`.
- **The raw part files** download as they are, from `GET /api/recordings/<id>/parts/<k>.rec`.
  `tools/rec2csv.py` makes the same CSV from them on a PC; it is the reader of record for the
  format. Given the part files of a recording's directory, it finds `marks.bin` next to them, and
  its defaults are the API's (markers on, byte order mark on; `--no-marks`, `--no-bom`).

## The Files screen

Recordings are shown as objects, not raw files (VibraShock):
- Each recording: name, source (a battery or program name when it has one), start, length, size,
  a small cover curve of the first channel, and the "clean" or "gaps" badge.
- The running one is on top, with its elapsed time, its size, the time left at this rate, a
  "Note" button for a marker, and Stop.
- Actions: rename, delete (with a confirmation), view, CSV (the export dialog), raw.
- **View:** the recording in the chart, with zoom and pan. It loads min/max/mean buckets for the
  visible range (`/data?from_s&to_s&max_points`), so a 3-day recording opens as fast as a short
  one. Markers are shown as lines with their text on hover.
- **New recording:** name, channels, time step, an optional length, and the estimate ("about
  6 h 30 min with the free space").
- The space used and free, as a bar.

## Code

| Where | What |
|---|---|
| `src/core/rec_format.{h,cpp}` | The file format: header, records, CRC; encode and decode. Portable, host-tested. |
| `src/core/rec_writer.{h,cpp}` | Folds readings into records for a time step: min, max, mean, sample count, gaps. No I/O: it fills a buffer the caller writes. |
| `src/core/rec_reader.{h,cpp}` | Reads records from a byte source the caller gives: seek by time, buckets for `max_points`, bad-record counting. |
| `src/core/long_history.{h,cpp}` | The two-tier ring: slot from time, bucket folding, the header. No I/O. |
| `src/app/recorder.{h,cpp}` | The recorder task, the PSRAM ring, the files, space, the reboot continuation, the markers from the event stream. |
| `src/app/api_rec.cpp` | The endpoints. |
| `tools/rec2csv.py` | The reader on a PC, the same CSV as the API. |
| `src/core/rec_csv.{h,cpp}` | The CSV rows and header, the file name, the marker index, the streaming of a part. No heap. |
| `test_host/test_rec_*.cpp`, `test_host/test_long_history.cpp`, `tools/tests/test_rec2csv.py` | Tests. Small golden files in `tools/tests/data/` (`sample.rec`, `sample_r1.rec`, `sample_marks.bin`) are written by the C++ writer test and read by the Python test, so both sides agree on every byte. The expected CSV files next to them (`sample_expected.csv` without, `sample_expected_bom.csv` with the byte order mark, and two more) are made by the C++ formatter and must equal `rec2csv.py`'s output. Regenerate with `RDC_UPDATE_GOLDEN=1` (`test_host/rec_samples.h`). |

## Not tested

Nothing of this has run on the real controller yet. In particular:
- LittleFS timing and wear on the ESP32;
- the 30 s flush under a saturated bus;
- a power cut during a write;
- the reboot continuation after a real restart.
