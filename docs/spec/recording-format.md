# Recording file format, version 1

This page describes the files that a recording writes. It is written for someone who wants to read
them without the controller. When the SD card is supported, it is copied to the card as
`FORMAT.md` (CLAUDE.md: anything a recording writes to the card updates this text in the same
change). The reader of record is [`tools/rec2csv.py`](../../tools/rec2csv.py).

- **Byte order and types:** every number is little-endian.
  - `u8`/`u16`/`u32` are unsigned integers and `i64` is signed.
  - `f32` is an IEEE 754 single.
  - Text fields are UTF-8, padded with NUL bytes to their size, and not always NUL-terminated.
- **Missing values:** a missing value is a NaN (`0x7FC00000`). Missing data is never written as 0.

## A recording's directory

`/data/rec/r<n>/` on the controller's flash. Later the same layout is used on the SD card, in
`/sdcard/rd/rec/r<n>/`.

| File | What |
|---|---|
| `info.json` | name, state and parts (below) |
| `p1.rec`, `p2.rec`, ... | the data, one file per part; a new part starts after each restart of the controller |
| `marks.bin` | the markers |

## `info.json`

```json
{"format": 1, "id": "r12", "name": "Bench test", "created_unix_ms": 1766239380000,
 "channels": ["out1.v", "out1.i", "out1.p", "out1.on"], "step_ms": 1000,
 "source": "manual|charge|run", "source_name": null, "max_duration_s": null,
 "state": "recording|done", "end": null | "stopped" | "session_ended" | "full" | "max_duration" | "error" | "parts",
 "end_text": null, "ended_unix_ms": null,
 "parts": [{"k": 1, "start_unix_ms": 1766239380000, "start_boot_ms": 52000, "length_ms": 3600000}],
 "dropped_readings": 0, "markers_dropped": 0}
```

- `step_ms` is 0 for "every reading".
- `dropped_readings`: readings lost because the recorder's ring was full, or late ones.
  `markers_dropped`: events after 1,000 markers, counted but not stored. Both are written with the
  rest of the file (at the start, a new part, a clean reboot and the end), so a running recording's counts on the
  flash lag behind; the API shows the live ones.
- A reader takes a missing field as its default (0, `null`).
- `*_unix_ms` is 0 when the controller's clock was not set.
- `parts[].start_unix_ms`: a part that began before the clock was set (the clock comes a few
  seconds after a restart) gets its start here once the clock is known; its part header keeps 0.
  **When the part header's `start_unix_ms` is 0, this value wins**: readers place the part and
  give its rows a UTC time from it. When the header has a time, the header's is used.
- `parts[].length_ms`: how long the part ran, in ms from its time 0, written when it ended in
  order (the recording's end, a clean reboot, the 49.7-day change). Missing after a power cut;
  the part file's length then stands in. A part closed by a clean reboot holds its last time step
  as a whole record (with the reads it had), so its file's length can be up to one step longer.
  A reader places the next part after this running length (when there is no clock to place it
  by), not after the file's length; `tools/rec2csv.py` and the controller do the same.
- The file is replaced as a whole (a temporary file, then a rename), never edited in place.

## `p<k>.rec`: header

512 bytes at the start of every part file:

| Offset | Type | Field |
|---|---|---|
| 0 | 8 bytes | magic `RDCREC\r\n` (`52 44 43 52 45 43 0D 0A`); the CR LF shows a text-mode copy that damaged the file |
| 8 | u16 | format version, 1 |
| 10 | u16 | header size, 512 |
| 12 | u16 | record size in bytes |
| 14 | u8 | kind: 1 = readings, 2 = time steps |
| 15 | u8 | channel count n, 1–14 |
| 16 | u32 | time step in ms (kind 2); 0 for kind 1 |
| 20 | u32 | part number k, from 1 |
| 24 | i64 | `start_unix_ms`: wall-clock time of the part's time 0; 0 = clock not set (then `info.json`'s `parts[].start_unix_ms` gives it, when known) |
| 32 | i64 | `start_boot_ms`: the controller's ms since boot at the part's time 0 |
| 40 | 8 bytes | recording id, for example `r12` |
| 48 | 64 bytes | name (cut at a character boundary; `info.json` has the whole name) |
| 112 | u8 | source: 0 manual, 1 charge, 2 run |
| 113 | 3 bytes | reserved, 0 |
| 116 | 64 bytes | source name (battery or program), or empty |
| 180 | 24 bytes | device id |
| 204 | 24 bytes | firmware version |
| 228 | 16 bytes | supply model, for example `RD6024` |
| 244 | 12 bytes | reserved, 0 |
| 256 | 14 × 16 bytes | channel table; entries after the n-th are 0. Each entry: name (11 bytes, e.g. `out1.v_set`), decimals (u8, the digits worth showing), unit (4 bytes, e.g. `V`, `°C`) |
| 480 | 28 bytes | reserved, 0 |
| 508 | u32 | CRC-32 (IEEE 802.3, as zlib's `crc32`) of bytes 0–507 |

A file whose header CRC fails is not read.

## `p<k>.rec`: records

Records follow the header back to back. All have the record size from the header. A last record
cut short by a power cut is ignored.

- **CRC:** every record ends its fixed fields with a CRC-16. The CRC is CRC-16/CCITT-FALSE
  (polynomial 0x1021, initial value 0xFFFF, no reflection, no final XOR) over all of the record's
  bytes except the two CRC bytes.
- **Bad records:** a record whose CRC fails is skipped and counted. In kind 2 its time step reads
  as a gap.

**Kind 1, readings** (time step "every reading"): one record per status read.

| Offset | Type | Field |
|---|---|---|
| 0 | u32 | `t_ms`: ms since the part's time 0 (`start_boot_ms`) |
| 4 | u16 | reserved, 0 |
| 6 | u16 | CRC-16 |
| 8 | n × f32 | one value per channel, in the channel table's order |

Record size: 8 + 4n. A part of this kind is at most 2^32 − 1 ms (49.7 days) long; the recorder
then starts the next part, with its time 0 at the first reading that did not fit.

**Kind 2, time steps:** one record per time step. Record i covers
[`i × step`, `(i + 1) × step`) ms after the part's time 0. So the position of a record gives its
time, and a gap still takes its place.

| Offset | Type | Field |
|---|---|---|
| 0 | u16 | number of status reads in the time step (at most 65,535); 0 = a gap (all values NaN) |
| 2 | u16 | CRC-16 |
| 4 | n × 3 × f32 | per channel: minimum, maximum, mean of the reads that had a value; NaN when none had one |

Record size: 4 + 12n.

After a power cut the last record may be the open step's provisional record, with the readings it
had.

## `marks.bin`

Records of 256 bytes, append-only. A whole event fits: the controller's event names are at most
31 bytes and their texts at most 159.

| Offset | Type | Field |
|---|---|---|
| 0 | u16 | part k |
| 2 | u8 | kind: 0 note (from the user), 1 event (from the controller) |
| 3 | u8 | level: 0 info, 1 warning, 2 alarm |
| 4 | u32 | ms since the part's time 0 |
| 8 | 32 bytes | event name (e.g. `charge_phase`), empty for a note |
| 40 | 214 bytes | text; a note is at most 214 bytes (the API refuses longer ones) |
| 254 | u16 | CRC-16, as above, over bytes 0–253 |

## The long history, `/data/hist/`

The long history is 94 files of fixed size, made once at the first start and filled with zeros. A
slot never written fails its CRC and reads as no data, not as damage.

| File | Size | What |
|---|---|---|
| `header.bin` | 512 B | the header (below) |
| `fine_00.bin` … `fine_36.bin` | 4,056 B each; `fine_36.bin` 3,744 B | the fine tier: 2,880 slots of 1 min |
| `coarse_00.bin` … `coarse_55.bin` | 4,056 B each; `coarse_55.bin` 1,560 B | the coarse tier: 4,320 slots of 10 min |

Together they hold 374,912 bytes. On the flash each takes at most one 4 KB block: 94 blocks,
385,024 B (the space the controller counts for it).

**Why one file per 78 slots:** LittleFS writes a changed file to new blocks: a write in the middle of
a file copies everything after it. A file of 78 records × 52 B = 4,056 B fits in one 4 KB block, so
the 10-minute update of a slot rewrites one block and nothing else. One fixed file of 375 KB would
have its rest copied at every update: thousands of block erases a day, and about 375 KB of free
space for each copy.

**Header** (`header.bin`): 512 bytes.

| Offset | Type | Field |
|---|---|---|
| 0 | 8 bytes | magic `RDCLHI\r\n` |
| 8 | u16 | version, 1 |
| 10 | u16 | header size, 512 |
| 12 | u16 | record size, 52 |
| 14 | u16 | reserved, 0 |
| 16 | u32 | fine tier: record count, 2,880 |
| 20 | u32 | fine tier: bucket in minutes, 1 |
| 24 | u32 | coarse tier: record count, 4,320 |
| 28 | u32 | coarse tier: bucket in minutes, 10 |
| 32 | u32 | slots per file, 78 |
| 36 | 472 bytes | reserved, 0 |
| 508 | u32 | CRC-32 of bytes 0–507 |

**Records:** a bucket that starts at Unix minute m is in slot `s = (m / bucket) % count` of its
tier. Slot s is in the tier's file number `s / 78` (two digits, from `00`), at byte
`(s % 78) × 52`; the last file of a tier holds the rest (fine 72 slots, coarse 30). A reader takes
the slot only when its `unix_minute` equals m and its CRC is good. Anything else is no data for that
time.

| Offset | Type | Field |
|---|---|---|
| 0 | u32 | `unix_minute`: the bucket's start, minutes since 1970-01-01 UTC |
| 4 | u16 | number of status reads in the bucket; 0 = no data |
| 6 | u16 | CRC-16, as above, over bytes 0–5 and 8–51 |
| 8 | 11 × f32 | `out1.v` min, max, mean; `out1.i` min, max, mean; `out1.p` mean, max; `out1.on` mean (the fraction of the bucket with the output on); `temp.int` mean; `temp.ext` mean |

## Changes to this format

- A new field goes into reserved bytes, and the version stays 1 when old readers can ignore it.
- Anything else raises the version.
- Readers refuse versions they do not know, with a sentence.
