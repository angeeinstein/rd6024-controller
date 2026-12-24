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

- The **RAM history** (`src/core/history.h`): every channel, 5 values a second (the newest reading of each 200 ms), for the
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
| Time step | `every reading` (each status read, 8 to 9 a second), 1, 2, 5, 10, 30, 60 s | 1 s | "Every reading" keeps each read with its own time. A step of 1 s or more keeps the minimum, maximum and mean of the reads in it, so short peaks are not lost. |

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

**The maximum duration** counts the time the controller was recording, whether the supply answered
or not; the time between parts, while the controller was off or restarting, does not count.

The 60 s after a session's end show the voltage settling with the output off. That matters for a
battery's rest voltage.

**STOP does not end a recording.** STOP is about the output; the recording keeps what happened
around it, with STOP as a marker. A recording that belongs to a charge or a run ends 60 s after
STOP ended that session, as after any end.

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
  reading; its length is the hole less 200 ms.

## Storage and space

- **Where:** LittleFS at `/data/rec/` now. On the SD card later (D11), the same format in
  `/sdcard/rd/rec/`.
- **Layout:** one directory per recording, `/data/rec/r<n>/`, holding:
  - `info.json`: name, channels, time step, source, state, end and part list. It is written
    atomically (temporary file, then rename) at the start, at a rename, at a new part, at a clean
    reboot and at the end. It is never written per sample.
  - `p<k>.rec`: the data of part k, from 1 (format below). It is append-only (a failed write is
    the one exception: it is cut off and written again, "Writing" below).
  - `marks.bin`: the markers, append-only.
- **Ids:** `r<n>`, counting up and never reused while the directory exists.
- **At most 64 recordings.** Listing reads 64 small `info.json` files. More would make the list
  slow over Wi-Fi.
- **Space:** recordings may use the flash's free space minus a reserve of 256 KB. The reserve keeps
  room for the battery library, charge sessions, programs and settings files. The long history is
  made at the first boot and never competes for space later: its 94 files have a fixed size
  (376 KB on the flash, "Long history" below).
- **Size per time step:**

  | Time step | Bytes per record | Records |
  |---|---|---|
  | every reading | 8 + 4 × channels | one per status read, 8 to 9 per second |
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
  9 values, a "fresh" flag per value) to the recorder. It uses a ring of 128 readings in PSRAM,
  which is 14 s at 9 readings a second. When the ring is full, readings are dropped and counted
  (`dropped_readings` in the recording's info), never blocked on.
- **The recorder task** (low priority) folds readings into records and appends them. It writes
  when 4 KB are pending or the oldest reading not yet on the flash is 30 s old, whichever comes
  first. Each write is followed by an `fsync`. A 4 KB write is cut so the file ends exactly where
  LittleFS's next block begins, so the next append has no partly written block to copy. Those
  places are not multiples of 4 KB: LittleFS keeps a file as a chain of blocks, and block i > 0
  starts with ctz(i) + 1 pointers of 4 bytes, so with 4 KB blocks the data of blocks 1, 2, 3, 4
  begins at 4,096, 8,188, 12,276 and 16,368 bytes (`src/core/lfs_layout.h`). A write of the 30 s
  rule that reaches no such place is written whole.
- **A reader of the running recording** (chart, CSV, a part's file, Benchlink) first makes the recorder
  task write what is not on the flash yet (`RecSession::save_now`), the open time step included, as
  a provisional record (below). Without this an 11 s program read right after its end came back
  empty. At most once every 4 s: an open recording page
  (every 5 s) costs about 17,000 block erases a day, a reader that asks without a pause up to
  21,600, and only as long as it asks. When the recorder task is busy for more than 3 s, the
  reader gets what is on the flash.
- **Long time steps:** the 30 s rule includes the time step that is still open. A 60 s step is
  still open when its first reading is 30 s old, so it is then written as it stands: an ordinary
  time step record whose sample count says how many reads it has so far, the *provisional record*.
  It goes after everything written before, but it is not counted as written: the next write goes
  to the same place and replaces it, with the closed step or with the next provisional record.
  With a reading every 0.2 s from the step's start, the provisional record is written at 30.2 s
  with 151 reads; the closed step replaces it at 60.4 s with 299, when the first read after that
  write (30.4 s) is 30 s old. After a power cut the file ends with a good, CRC-checked record that
  holds the readings up to the last write; readers need nothing special. This costs no extra wear:
  without a reader there is still at most one write every 30 s, as with short steps, and each provisional write
  rewrites the file's last block, which LittleFS copies at every append to a partly written block
  anyway. Neither the provisional write nor the write that replaces it is cut at a block boundary,
  so the step's readings are never on the flash only as a cut-off record. A clean end (stop, the
  set length, the 60 s tail, a clean reboot) closes the step and replaces the provisional record
  once; its reads are counted once. Steps of 30 s and less normally close before their first
  reading is 30 s old, so they get a provisional record only when the supply stops answering
  within a step. "Every reading" has no open step.
- **A failed write** is tried again 2 s later at the same place: every write goes to the end of
  the last write that worked, and the file is cut back to there first. A write that broke off
  half way, or whose `fsync` failed after all the data was written, therefore leaves no record
  shifted or written twice. The third failure in a row ends the recording (`end: error`), and the
  file is cut back the same way. Markers are written the same way, each at its own place in
  `marks.bin`.
- **Stacks:** the recorder task and the two download workers (`rec_dl`, `rec_js`) have their stacks
  in internal RAM, because they read or write the flash: while the flash is written its cache is
  off, and a task whose stack is in PSRAM cannot run then. The control worker (`rec_ctl`) never
  touches the flash (it hands every write to the recorder task and waits), so its stack is in
  PSRAM. Internal RAM is the scarcer one (CLAUDE.md).
- **Late readings:** a reading older than the current time step (or, in "every reading", older
  than the last reading) is dropped and counted.
- **A long silence** (no reading for 10 minutes at 1 s steps) owes hundreds of gap records. They
  are written in batches of what the write buffer holds, never all at once; a reading that would
  close the next step waits in the ring until they are out.
- **Why 30 s and 4 KB:** LittleFS copies the last, partly written block of a file at the next
  append. Writing every 5 s would erase a 4 KB block about 17,000 times a day. Writing in whole
  blocks, or at most every 30 s, keeps that below 3,000 a day, spread over the free blocks by
  LittleFS's wear levelling. The cost: a power cut loses at most the last 30 s, at every time step
  (the provisional record above). A clean reboot (OTA, the Restart button) flushes first, the open
  time step included: it is written with the reads it has so far (its sample count says how many),
  and `info.json` gets the part's real length (`parts[].length_ms`). After the boot the recording
  goes on as the next part.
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
  known. The gap starts where the old part ended: at the clean reboot's flush
  (`parts[].length_ms`), or after a power cut at the end of its data. A provisional record at the
  end counts as its whole time step there, so with 60 s steps the end can be placed up to 30 s
  late (the record was written at least 30 s into its step): the gap and the time recorded toward
  the set length are then up to 30 s off.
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
  - **Runs** default to off: a sweep already has its result table, and a soft start is short. When a
    recording is asked for, it takes `out1.v`, `out1.i`, `out1.p`, `out1.on` at 1 s unless it says
    otherwise, as the web page does: a program may take only seconds (until 0.1.9 it was the
    charge's 10 s, 2 rows for a program of 11 s).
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

- **Two tiers in fixed files** in `/data/hist/`, made at the first boot:

  | Tier | Bucket | Kept | Records | Files |
  |---|---|---|---|---|
  | fine | 1 min | the last 2 days | 2,880 | `fine_00.bin` … `fine_36.bin` |
  | coarse | 10 min | the last 30 days | 4,320 | `coarse_00.bin` … `coarse_55.bin` |

  and `header.bin`. Each tier file holds 78 records (4,056 B, the last one of a tier fewer), so it
  fits in one 4 KB LittleFS block.
- **Why so many files:** LittleFS never changes a block in place. A write in the middle of a file
  copies the rest of the file to new blocks. In one 375 KB file, each 10-minute update would
  rewrite most of the file: 8,000 to 21,000 block erases a day, against about 3,000 for the whole
  flash's wear budget, and it would need up to 375 KB of free space for every update. With one
  block per file, an update rewrites only the two or three files it touches (one or two fine, one
  coarse): 300 to 430 block erases a day, plus LittleFS's own directory updates.
- **Made at the first boot, after a space check:** the files need about 376 KB (94 blocks of
  4 KB) beyond the 256 KB reserve. With less free space the controller logs a warning, runs
  without the long history (`GET /api/history/long` answers 503 with a sentence) and tries again
  at the next start. It never stops the boot. Once made, the long history never competes for space
  again: its files keep their size.

- **Each record** (52 B) holds:
  - the bucket's start as Unix minutes, the sample count and a CRC-16;
  - `out1.v` and `out1.i` as minimum, maximum and mean;
  - `out1.p` as mean and maximum;
  - `out1.on` as the mean, which is the fraction of the bucket with the output on;
  - `temp.int` and `temp.ext` as the mean.

  The two tiers come to 7,200 × 52 B = 374,400 B, plus a 512 B header.
- **Writing:** each tier is a ring, and its next slot follows from its time. The fine tier is
  written every 10 minutes (ten records at once), the coarse tier every 10 minutes (one record).
  The records due are grouped by file: each file touched is opened, written and synced once, so a
  10-minute update costs two or three block erases. A record leaves the queue only after its
  file's `fsync` worked; after a failed write the next try waits 60 s. A crash loses at most
  10 minutes; the RAM history still has them until the reboot.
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
| `src/core/long_history.{h,cpp}` | The two-tier ring: slot from time, bucket folding, the write plan per file, the header. No I/O. |
| `src/core/lfs_layout.{h,cpp}` | Where LittleFS's blocks begin in a file (the CTZ layout), for the cut of the writes. |
| `src/core/rec_session.{h,cpp}` | One recording's life: start, the flush rule and the block cut, space and the full end, the maximum duration, the 60 s tail, the parts after a restart and at the 49.7-day limit, markers, write failures. No I/O: it works on a `RecFiles` layer (LittleFS in the firmware, memory in `test_host/test_rec_session.cpp`). |
| `src/app/recorder.{h,cpp}` | The recorder task, the PSRAM ring, the files, space, the reboot continuation, the markers from the event stream, the long history's files. |
| `src/app/api_rec.cpp` | The endpoints. |
| `tools/rec2csv.py` | The reader on a PC, the same CSV as the API. |
| `src/core/rec_csv.{h,cpp}` | The CSV rows and header, the file name, the marker index, the streaming of a part. No heap. |
| `test_host/test_rec_*.cpp`, `test_host/test_long_history.cpp`, `tools/tests/test_rec2csv.py` | Tests. Small golden files in `tools/tests/data/` (`sample.rec`, `sample_r1.rec`, `sample_marks.bin`) are written by the C++ writer test and read by the Python test, so both sides agree on every byte. The expected CSV files next to them (`sample_expected.csv` without, `sample_expected_bom.csv` with the byte order mark, and two more) are made by the C++ formatter and must equal `rec2csv.py`'s output. Regenerate with `RDC_UPDATE_GOLDEN=1` (`test_host/rec_samples.h`). |

## Not tested

Nothing of this has run on the real controller yet. In particular:
- LittleFS timing and wear on the ESP32, including the block boundaries the writes are cut at and
  the one erase per long-history file update (both follow LittleFS's source, not a measurement);
- making the 94 long-history files at the first boot, and the 503 when the flash is too full;
- the 30 s flush under a saturated bus;
- a power cut during a write;
- the provisional record of a 60 s step after a real power cut, and its rewrite of the file's last
  block on LittleFS;
- the reboot continuation after a real restart.
