# Files

The Files screen keeps **recordings**: named sets of channels written to the controller's own flash at a time step you choose, kept until you delete them. A recording can be started by hand here, or by a [charge](help:battery) (on by default) or a [run](help:automation) (off by default). The chart on the Control screen also keeps a **long history** of the last 30 days without any recording (see [Control](help:control)).

## What the screen shows

* **The running recording** (on top, with a red dot): where it came from, how long it has recorded, its size, about how much time is left at this rate, the time step, its channels, its gaps and markers. **Note** marks this moment with your text (up to 214 characters, fewer with accents or symbols; it shows as a line in the chart and in the CSV's marker column). **View** shows it in the chart. **Stop recording** ends it; a recording that belongs to a charge or a run can be stopped here too, and the charge or run goes on. The status bar shows **REC 12:34** meanwhile (on a phone, a line under it); tap it to come here.
* **The space:** the flash is 1.8 MB (1,900,544 bytes). The bar shows the recordings, the space **free for recordings**, a **reserve** of 256 KB kept for the battery list, charge sessions, programs and settings, the long history (376 KB: 94 small files of a fixed size, made at the first start, so it never competes for space later) and the other files.
* **The recordings**, newest first (at most 64; **New recording** is off at 64 until you delete one): a small curve of the first channel, the name, where it came from (by hand, a charge with the battery's name, a program with its name), the start, the length, the size, and **clean** or **3 gaps, 41 s in all**. Tap one to see it in the chart. **CSV** opens the export; the pencil renames it; the bin deletes it (after a question; not while it records).

## Start a recording

Tap **New recording** and choose:

| Choice | What it means |
|---|---|
| Name | 1 to 48 characters. Empty: “Recording” and the start's date and time in UTC, e.g. “Recording 2026-12-20 14:03” (or “Recording 7” without a clock). It is also the start of the CSV file's name. |
| Channels | Any of the 9: voltage, current, power, the two setpoints, output on (1 or 0), input voltage, internal and probe temperature. The default is voltage, current, power and output on. Fewer channels last longer. |
| Time step | **Every reading** keeps each status read with its own time, 8 to 9 a second. **1, 2, 5, 10, 30 or 60 s** keeps the lowest, highest and mean value of the reads in each step, so short peaks are not lost. 1 s is the default. |
| Stop after | Optional, at least 1 minute. Empty: until you stop it or the space is used up. |

The dialog shows how long the free space lasts at this rate, for example “about 6 h 20 min with the free space”. It is worked out from the record sizes: every reading takes 8 + 4 bytes per channel about 5 times a second; a time step takes 4 + 12 bytes per channel once per step. The default 4 channels at 1 s are 52 bytes a second, 187,200 bytes an hour; at 10 s it lasts ten times longer. With 1,200,000 bytes free that is about 6 h 20 min at 1 s, or about 2 d 16 h at 10 s. With less than 1 minute of room the start is refused: “The flash has room for less than 1 minute at this rate. Delete old recordings, or choose fewer channels or a longer time step.”

Sizes on this screen count 1 KB as 1,024 bytes and 1 MB as 1,048,576 bytes (so 187,200 bytes are 183 KB).

**One recording runs at a time.** A charge or a run that would start its own while one runs adds its events to the running one as markers instead, and says so.

## Gaps, restarts and the end

* **A gap** is a time step without a reading: the supply did not answer, or the controller was off. Gaps are empty in the chart and in the CSV, never 0. They are counted: a lost link of 41 s at 1 s steps is one gap of 41 s.
* **After a restart of the controller** a running recording goes on as a new **part**, with the marker “The controller restarted; the recording was off for 41 s.” (or “… how long the recording was off is not known (the clock was not set).”) and that time as a gap in the chart. At most 16 parts. A part that reaches 49.7 days (in “every reading”) also continues as a new part, marked “A new part started after 49 days (the time field's limit).” A recording of a charge or a run ends 60 s after its session, and runs never continue after a restart.
* **STOP does not end a recording:** STOP is about the output; the recording keeps what happened around it, with STOP as a marker. A recording of a charge or a run ends 60 s after STOP ended its session.
* **It ends**, with the controller's sentence in the view:
  * Stop: “Stopped.”
  * 60 s after its charge or run (those 60 s show the voltage settling with the output off): “The charge ended; recorded 60 s more.” or “The run ended; recorded 60 s more.”
  * its own length: “Stopped after the set 2 h 00 min.”
  * the space used up, a clean stop that never overwrites: “The flash is full: the recording stopped at 3 h 12 min. Delete old recordings to make room.”
  * the 17th part: “Stopped after 16 restarts of the controller.”
  * writing failed 3 times: “The recording stopped: writing to the flash failed (…).”
* Shortly before the space is used up an event says “Recording "Bench test": room for only 9 min more.”
* **What a power cut costs:** the controller writes at most every 30 s (or every 4 KB), to spare the flash. Opening or downloading the running recording also writes what is there, so you get it up to that moment; while its page is open, that happens about every 5 s. A power cut loses up to the last 30 s; a clean restart (update, the Restart button) writes everything first.

## View

Tap a recording to see it in the chart:

* **Zoom and pan:** drag sideways, pinch, scroll, or **+** and **−**; double-tap or **All** shows all of it. A long recording opens fast: the chart fetches about one point per pixel for what it shows, and fetches again after each zoom or pan, as the lowest-to-highest band with the mean as the line.
* **Gaps** are breaks in the line, never 0. A restart shows as a longer break between two parts.
* **Markers** are thin dashed lines: your notes and the controller's ordinary events (charge phases, program steps, auto-off) in blue, warnings (a lost link) in yellow, alarms (STOP) in red. Point at one (or tap near it) for its text; the list under the chart has all of them.
* The chips choose the channels. A recording that still runs grows while you look at it.

## Export (CSV)

**CSV** (in the list or in the view) opens the export with these choices; the last ones are remembered in this browser:

| Choice | Values |
|---|---|
| Delimiter | comma, semicolon or tab |
| Decimal sign | point (1.5) or comma (1,5). A comma needs another delimiter: choosing it switches a comma delimiter to the semicolon. German Excel reads semicolon and comma. |
| Time | **UTC** (2026-12-20T14:03:00.000Z), **local** (with this browser's offset from UTC, for example +01:00), or **seconds** from the start (three decimals). Without a clock at the start only seconds are known. |
| Values | the **mean** per time step, or **min, mean and max** (three columns per channel). |
| Markers | a last column “marker” with the notes and events of each row (several are joined with “ \| ”). |
| Byte order mark | on by default: Excel on Windows needs it to read the file as UTF-8 and show °C right. |
| Range | all of it, the part shown in the chart, or from … to … seconds after the start. |

The header names each column with its unit, for example `time_utc,out1.v_V,out1.i_A`; numbers have the decimals of their channel (voltage 3, current 4, temperature 1); a missing value is an empty cell. The file is named after the recording and its start in UTC, for example `B_rotest_5_A_2026-12-20_140300.csv`.

**Daylight saving time:** “local” uses one offset for the whole file (the controller has no time zone list). If the clocks changed during the recording, the dialog says so: the local times after the change are off by an hour; choose UTC instead.

**Raw part files** download the data as the controller stores it, one file per part. `tools/rec2csv.py` makes the same CSV from them on a PC.

## What you see and what to do

| What you see | What to do |
|---|---|
| “The flash has room for less than 1 minute at this rate. …” | Delete old recordings (download their CSV first), or record fewer channels or with a longer time step. |
| “A recording is already running. Stop it first.” | One at a time: stop it first. |
| “There is room for only 8 min of recording; the charge starts without one.” (in a check) | The charge or run still starts, without a recording; make room if you want one. |
| “Recording "Bench test" is already running; the charge's events are marked in it.” | The charge or run starts; its events go into the running recording. |
| “The recording is being downloaded. Try again when that is done.” | A CSV or part download of it is running; delete it afterwards. |
| “Another download is running. Try again in a moment.” | The controller serves one download at a time; the chart tries once more by itself. |
| “Recording is not available: the controller's flash file system is not mounted.” | Charging and the rest still work; restart the controller, and if it stays, see Settings › Device and firmware. |
| A recording ended with “the flash was full” | Delete old recordings to make room. |
| **N gaps** on a recording | Times without readings, e.g. the supply cable or the controller was off. The other values are complete. |
| Values greyed in the running card | The connection or the supply link is down: the last values received. |
| **…** instead of a length, a size or the gaps | The controller has just started and has not counted its recordings yet; they appear within moments. Nothing is lost. |
