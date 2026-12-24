// SCPI for the instrument interfaces (docs/spec/instruments.md "SCPI"): the parser, the command
// table, the error queue and the IEEE 488.2 status registers, for one client.
//
//   rdc::scpi::Session s(supply);        // supply: a RemoteSupply (the firmware, or a fake)
//   s.set_mode(RemoteMode::control);
//   s.feed(bytes, n);                    // as they arrive (raw socket), or a VXI-11 device_write
//   s.end_of_message();                  // VXI-11 only: the END flag ends a line too
//   s.process(now_ms);                   // runs complete lines; call it again while busy()
//   send(s.output(), s.output_len()); s.consume(s.output_len());
//
// Parsing (SCPI-99 / IEEE 488.2, as far as these commands need it):
//  - A line (program message) ends at '\n'; a '\r' before it is ignored. At most kMaxLine bytes;
//    a longer line is dropped with -363.
//  - Several commands on a line are separated by ';'. A header without a leading ':' after a ';'
//    is first tried below the path of the previous command ("SOUR:VOLT 5;CURR 1" sets
//    SOUR:CURR), then from the root ("VOLT:PROT 50;CURR 2" sets CURR): lenient, so scripts that
//    never learned the path rule work too. Common commands (*...) do not change the path. Every
//    line starts at the root. One resolver (resolve_header) does this for the parser and for the
//    urgent scans below, so both read a header the same way.
//  - Keywords in short or long form, any case; optional nodes may be left out; a numeric suffix 1
//    is accepted on every keyword ("OUTP1", "SOUR1:VOLT").
//  - Numbers with the suffixes V, MV, A, MA, W, MW (MA is milliampere here), and MIN, MAX, DEF.
//    Booleans: ON, OFF, or a number (rounded; not 0 = ON).
//  - The answers of all queries on a line come as one line, separated by ';', ended by '\n'.
//  - Answers go into the output as each query runs (no per-line buffer). A query runs only with
//    room for the longest answer (kMaxAnswer), its ';' and the line's '\n'; else the line waits
//    there until the caller consumes some (output_held()). So pipelined queries, also 40 on one
//    line, are all answered in order, never dropped with -410. Urgent commands run meanwhile.
//
// Missing or stale readings answer 9.91E+37 (SCPI's "not a number"), never 0 and never the last
// value. A query whose answer is not a number (OUTP:MODE?, SYST:DATE?, *IDN? before the supply
// answered) fails instead: no answer, -240 in the error queue.
//
// Writes go through the RemoteSupply's typed requests only (the guard decides). In read mode they
// are refused with -203, except *RST, OUTP OFF and SYST:STOP. Those three never wait: while a
// *OPC? or *WAI holds the input, they run at once (STOP once; output off and *RST again in their
// place, quietly the first time); also in received lines the caller keeps beyond the input
// (run_urgent_in). In any spelling the parser takes: "OUTP:STAT ON;*WAI;STAT OFF" switches off
// at once (the path OUTP stays across *WAI), "OUTP ON" or "OUTP 1" never runs early. *RST
// refuses with -221 while a charge or a run owns the output.
// SYST:DATE and SYST:TIME write the whole clock; the other half comes from this session's last
// clock write until the readings show it (remote.h, ClockMemo), else from the readings.
//
// Pure: no clock reads, no heap, no I/O. Not thread-safe.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "remote.h"

namespace rdc {
namespace scpi {

constexpr size_t kMaxLine = 256;          // bytes per line, without the '\n'
constexpr size_t kInputMax = 512;         // bytes waiting to be executed
constexpr size_t kOutputMax = 1024;       // answer bytes waiting to be sent or read
constexpr size_t kErrorQueueSize = 16;    // the last one becomes -350 on overflow
constexpr size_t kErrorTextLen = 128;     // per entry: "<description>; <the controller's sentence>"
// The longest answer one query gives (SYST:ERR?: the code, the quotes and the entry's text).
constexpr size_t kMaxAnswer = kErrorTextLen + 16;
constexpr int64_t kOpcTimeoutMs = 10000;  // *OPC?, *WAI: wait at most this long for the writes
constexpr const char* kNotANumber = "9.91E+37";

// Error codes (SCPI-99 chapter 21) used here.
enum Code : int16_t {
  kNoError = 0,
  kSyntaxError = -102,
  kDataTypeError = -104,
  kParameterNotAllowed = -108,
  kMissingParameter = -109,
  kUndefinedHeader = -113,
  kInvalidSuffix = -131,
  kCommandProtected = -203,
  kSettingsConflict = -221,
  kDataOutOfRange = -222,
  kIllegalParameterValue = -224,
  kHardwareError = -240,
  kQueueOverflow = -350,
  kInputBufferOverrun = -363,
  kQueryInterrupted = -410,
};
// The standard description ("Data out of range").
const char* code_description(int16_t code);

// IEEE 488.2 Standard Event Status Register bits.
enum EsrBit : uint8_t {
  kEsrOpc = 0x01,  // operation complete (*OPC)
  kEsrQye = 0x04,  // query error (-400 .. -499)
  kEsrDde = 0x08,  // device-dependent error (-300 .. -399)
  kEsrExe = 0x10,  // execution error (-200 .. -299)
  kEsrCme = 0x20,  // command error (-100 .. -199)
  kEsrPon = 0x80,  // power on (set when the session starts)
};
// Status byte bits.
enum StbBit : uint8_t {
  kStbEav = 0x04,  // error queue not empty
  kStbMav = 0x10,  // message available (output waiting)
  kStbEsb = 0x20,  // ESR & ESE != 0
  kStbRqs = 0x40,  // (STB & SRE) != 0, the summary bit
};

// A SYST:STOP that an urgent scan ran early is marked in place: kStopRan replaces the first
// character of its command, so the text keeps its length (the caller's buffers and the waiting
// VXI-11 calls are written back byte for byte). In its turn the parser does not run it again and
// reports nothing, but sets the path it leaves, SYSTem, as if it ran: "*OPC?;SYST:STOP;ERR?" asks
// SYST:ERR? as it does without the wait. That path is exact: SYSTem:STOP has no optional node, so
// every spelling of it leaves one mnemonic that matches SYSTem, and a path is matched keyword by
// keyword (case, short or long form, suffix 1 alike).
constexpr char kStopRan = 0x01;
// So that no client can send that mark, every byte below 0x20 but '\t', '\r' and '\n' is refused
// where it arrives: refuse_control_bytes() turns it into kRefusedByte (ASCII SUB), and the command
// holding one fails with -102 in its turn and never runs early.
constexpr char kRefusedByte = 0x1A;
// VXI-11 (set_empty_answers): a line whose every query failed puts this one byte in the output, in
// its place among the answers, so each device_read gets the reply to its own request: the empty
// answer for the failed one, then the next line's. No client byte can be it (refused as above).
constexpr char kEmptyAnswer = 0x02;
void refuse_control_bytes(char* p, size_t n);

// The commands of the table (scpi.cpp, kCommands).
enum class CommandId : uint8_t {
  idn, rst, cls, ese, esr, sre, stb, opc, wai, tst, rcl,
  volt, curr, volt_prot, curr_prot, volt_trip, curr_trip, prot_clear, volt_lim, curr_lim,
  outp, outp_mode,
  meas_volt, meas_curr, meas_pow, meas_vin, meas_temp, meas_charge, meas_energy,
  err_next, err_count, version, beeper, brightness, date, time, stop, stop_state, stop_release,
};

// The path of the SCPI path rule: the mnemonics before the last one of the previous header ("SOUR"
// after "SOUR:VOLT 5", "" after "VOLT 5"), '\0'-terminated. Empty at the start of every line.
using Path = std::array<char, 64>;

// The command a header names, by the parser's rules (above): `header` is the header of one
// command as sent, without its parameters ("STAT", ":OUTP:STAT", "*RST", "SYST:ERR?"); `path` is
// the path before it and becomes the path after it (unchanged for a common command and for a
// header that names no command). False when it names none: a syntax error, an undefined header,
// or a form the command does not have ("SYST:STOP?"). The parser itself and the urgent scans use
// the same resolver.
bool resolve_header(const char* header, size_t len, Path& path, CommandId& id);

struct ErrorEntry {
  int16_t code = 0;
  std::array<char, kErrorTextLen> text{};  // without the quotes
};

class ErrorQueue {
 public:
  // Adds an error. When the queue is full, the newest entry is replaced by -350 (SCPI-99 21.8.2).
  void push(int16_t code, const char* detail);
  // The oldest error; {0, "No error"} when empty.
  ErrorEntry pop();
  size_t size() const { return count_; }
  void clear() { count_ = 0; }

 private:
  std::array<ErrorEntry, kErrorQueueSize> q_{};
  size_t head_ = 0;
  size_t count_ = 0;
};

class Session {
 public:
  explicit Session(RemoteSupply& supply);

  void set_mode(RemoteMode m) { mode_ = m; }
  // VXI-11: a line whose every query failed answers kEmptyAnswer (one byte in the output) instead
  // of nothing. Off for the raw socket, where a failed query answers nothing. Kept by reset().
  void set_empty_answers(bool on) { empty_answers_ = on; }
  RemoteMode mode() const { return mode_; }

  // Adds received bytes, as the client sent them (control bytes refused: refuse_control_bytes()).
  // Returns how many were taken: fewer than len when the input is full (the caller keeps the rest
  // and stops reading, so TCP holds the client back).
  size_t feed(const char* data, size_t len);
  // The same for bytes that went through refuse_control_bytes() where they arrived and may carry
  // the urgent scans' kStopRan marks since: the raw socket's (refused before its RxSpill), and a
  // VXI-11 device_write that run_urgent_ahead scanned while it waited.
  size_t feed_checked(const char* data, size_t len);
  // VXI-11's END: the data so far is a complete line even without '\n'. When the input is full
  // and has no room for that '\n': with no '\n' in it at all it is one overlong line (dropped,
  // -363); otherwise its complete lines stay, and the '\n' is owed to its last line, added once
  // process() has run the lines before it and freed room. Until then that line counts as complete
  // (the urgent scans run SYST:STOP, OUTP OFF and *RST in it, by the usual rules) and feed() takes
  // nothing, so no later byte joins it.
  void end_of_message();
  // Runs every complete line, unless a *OPC? or *WAI waits; checks the waits and reports write
  // failures. Call it after feed() and every 100 ms or so.
  void process(int64_t now_ms);
  // True while a *OPC? or *WAI waits for the writes before it.
  bool busy() const { return wait_ != Wait::none; }
  // True while a query waits for room in the output (kMaxAnswer, its separator and the line's
  // '\n'): the line goes on once the caller consumes some (paused, nothing dropped). Commands
  // that are not queries never wait for this. Urgent commands run meanwhile as during a wait.
  bool output_held() const { return out_hold_; }
  // Something holds the input: a wait or the output.
  bool held() const { return busy() || out_hold_; }
  // The output ends in the answers of a line that is not finished yet (no '\n' after them): a
  // VXI-11 read that reaches them waits for the rest, or, while the output holds the line, takes
  // them as they are (without END) so the line can go on.
  bool output_line_open() const { return line_active_ && line_answered_; }
  // While a wait holds the input: SYST:STOP, OUTP OFF and *RST in `extra` run at once too. `extra`
  // is what was received after the input and is kept by the caller until the input has room (the
  // firmware's RxSpill): it continues the input's last line. The rules are the input's: complete
  // lines only (a line that starts in the input and ends in `extra` counts as one), none longer
  // than kMaxLine (dropped with -363 when its turn comes, so nothing of it runs early either);
  // STOP runs once and is marked in the text (kStopRan, in `extra` or in the input, wherever its
  // first character is); output off and *RST run again in their place. `extra` must have been
  // through refuse_control_bytes(). How far `extra` was
  // scanned is remembered until the wait ends; bytes fed from it (kept bytes go in before new
  // ones) make it scan again from its start. Call it after process() while busy(), with the
  // caller's buffer as it stands (not while it is being fed).
  void run_urgent_in(char* extra, size_t len, int64_t now_ms);
  // SYST:STOP, OUTP OFF and *RST in text that waits before it is even fed, whether or not a wait
  // holds the input (VXI-11: the data of device_writes received while calls wait for room to
  // answer, Vxi11Core::step). `ahead` continues the input's last line, with the rules of
  // run_urgent_in: complete lines only, none longer than kMaxLine; STOP runs once and is marked
  // (kStopRan, in `ahead` or in the input); `ahead` must have been through refuse_control_bytes()
  // (Vxi11Core does that for each call the first time it scans it); output off and *RST
  // run quietly now and again in their place. Only lines whose '\n' is at `from` or later run
  // (the caller scanned the text before `from` already).
  void run_urgent_ahead(char* ahead, size_t len, size_t from, int64_t now_ms);
  // The input ends in the middle of a line (VXI-11's END then adds a '\n', end_of_message()). Not
  // when an END is owed to that line already: it is complete, the next bytes start a new one.
  bool input_open_line() const { return in_len_ > 0 && in_[in_len_ - 1] != '\n' && !end_pending_; }
  // Bytes in the input that are not executed yet.
  size_t input_len() const { return in_len_; }

  const char* output() const { return out_.data(); }
  size_t output_len() const { return out_len_; }
  void consume(size_t n);

  // *STB? as it would answer now (MAV from the output).
  uint8_t status_byte() const;
  // VXI-11 device_clear: drops the input, the output and a wait; the status registers stay.
  void device_clear();
  // A new client (a new VXI-11 link): everything as after construction, the mode stays.
  void reset();

  // The command the last command executed named (also one run early by an urgent scan); none when
  // its header named none. For the tests: the parser and resolve_header agree.
  std::optional<CommandId> last_command() const { return last_command_; }

  // Errors since the session started (for the API's "errors").
  uint32_t errors_total() const { return errors_total_; }
  const ErrorQueue& errors() const { return errq_; }

 private:
  enum class Wait : uint8_t { none, opc_query, wai };

  size_t take(const char* data, size_t len, bool refuse);
  void run_line(int64_t now_ms);
  // While a wait holds the input: runs SYST:STOP, OUTP OFF and *RST of the waiting line and of
  // the complete lines received since, at once (instruments.md: they never wait).
  void run_urgent(int64_t now_ms);
  // The urgent commands of the complete lines in buf[0..len) (it ends with '\n'); a line longer
  // than kMaxLine is left out, and so is the first one when `skip_first` (the rest of a dropped
  // overlong line).
  void urgent_lines(char* buf, size_t len, bool skip_first, int64_t now_ms);
  // The urgent commands of one line's commands in buf[0..len) (no '\n'), with the path the
  // parser would have before the first of them: the session's at the wait point for the rest of
  // the waiting line, the root for a line of its own. The path follows each command, as in the
  // parser; an urgent one runs with the path it would have in its turn.
  void urgent_units(char* buf, size_t len, Path path, int64_t now_ms);
  // The urgent commands of the line that starts after the input's last '\n' and ends in
  // extra[0..nl) (nl: the position of extra's first '\n'); with an END owed to the input's last
  // line, extra[0..nl) is a line of its own.
  void urgent_joined(char* extra, size_t nl, int64_t now_ms);
  void exec_unit(const char* text, size_t len, int64_t now_ms);
  void error(int16_t code, const char* detail = nullptr);
  void answer(const char* text);
  void finish_line();
  void check_failures();
  void wrote(const RemoteResult& r);

  RemoteSupply& supply_;
  RemoteMode mode_ = RemoteMode::off;

  std::array<char, kInputMax> in_{};
  size_t in_len_ = 0;
  bool discarding_ = false;  // a line longer than kMaxLine: drop until its '\n'
  // END came while the input was full: the input's last line is complete, its '\n' is added as
  // soon as there is room (end_of_message()). Only while the input is full and holds a '\n'.
  bool end_pending_ = false;

  // The line being executed (kept while a wait holds it).
  std::array<char, kMaxLine + 1> line_{};
  size_t line_len_ = 0;
  size_t line_pos_ = 0;
  bool line_active_ = false;
  // The current path: the mnemonics before the last one of the previous header.
  Path path_{};
  std::optional<CommandId> last_command_;
  // The line has put an answer in the output (its answers go there as they are made).
  bool line_answered_ = false;
  bool line_had_query_ = false;
  bool empty_answers_ = false;

  std::array<char, kOutputMax> out_{};
  size_t out_len_ = 0;

  Wait wait_ = Wait::none;
  int64_t wait_deadline_ms_ = 0;
  uint32_t wait_mark_ = 0;  // RemoteSupply::settled_mark() when the wait began
  bool out_hold_ = false;  // the next line waits for room in the output (output_held())
  bool urgent_line_done_ = false;  // the waiting line's rest was scanned
  size_t urgent_in_pos_ = 0;       // the input up to here was scanned
  size_t urgent_extra_pos_ = 0;    // run_urgent_in's `extra` up to here was scanned
  bool quiet_ = false;
  bool opc_armed_ = false;  // *OPC: set ESR bit 0 once the writes before it are settled
  uint32_t opc_mark_ = 0;

  uint8_t esr_ = kEsrPon;
  uint8_t ese_ = 0;
  uint8_t sre_ = 0;
  ErrorQueue errq_;
  uint32_t errors_total_ = 0;

  uint32_t failures_seen_ = 0;
  bool unsettled_write_ = false;  // this session wrote, and the writes are not settled yet
  uint32_t write_mark_ = 0;       // settled_mark() after its last write
  ClockMemo clock_memo_;          // the last SYST:DATE or SYST:TIME, until the readings show it
};

}  // namespace scpi
}  // namespace rdc
