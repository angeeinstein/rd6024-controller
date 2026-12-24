#include "scpi.h"

#include <cmath>
#include <cstring>

#include "charge_link.h"  // kProbeMinC, kProbeMaxC
#include "text_buf.h"

namespace rdc {
namespace scpi {

namespace {

// ------------------------------------------------------------------------------------------
// Characters and small helpers
// ------------------------------------------------------------------------------------------

char upper(char c) { return (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c; }
bool is_alpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool is_digit(char c) { return c >= '0' && c <= '9'; }
bool is_space(char c) { return c == ' ' || c == '\t' || c == '\r'; }

struct Span {
  const char* p = nullptr;
  size_t n = 0;
};

Span trim(const char* p, size_t n) {
  while (n > 0 && is_space(*p)) {
    ++p;
    --n;
  }
  while (n > 0 && is_space(p[n - 1])) --n;
  return {p, n};
}

bool equal_ci(const char* a, size_t an, const char* b, size_t bn) {
  if (an != bn) return false;
  for (size_t k = 0; k < an; ++k) {
    if (upper(a[k]) != upper(b[k])) return false;
  }
  return true;
}

// A keyword of the table ("VOLTage": short form VOLT, long form VOLTAGE) against what the client
// sent, in any case; a numeric suffix 1 is accepted ("OUTP1").
bool keyword_matches(const char* kw, size_t kw_len, const char* m, size_t m_len) {
  size_t digits = 0;
  while (digits < m_len && is_digit(m[m_len - 1 - digits])) ++digits;
  if (digits > 0) {
    // Only the suffix "1": there is one output.
    if (digits != 1 || m[m_len - 1] != '1') return false;
    m_len -= 1;
  }
  if (m_len == 0) return false;
  if (equal_ci(kw, kw_len, m, m_len)) return true;
  char short_form[16];
  size_t s = 0;
  for (size_t k = 0; k < kw_len && s < sizeof(short_form); ++k) {
    if (kw[k] >= 'A' && kw[k] <= 'Z') short_form[s++] = kw[k];
  }
  return equal_ci(short_form, s, m, m_len);
}

// A pattern of the command table: "[SOURce:]VOLTage[:LEVel]" -> nodes, each optional or not.
struct Node {
  const char* name;
  size_t len;
  bool optional;
};
constexpr size_t kMaxNodes = 8;

size_t parse_pattern(const char* p, Node* nodes) {
  size_t n = 0;
  bool optional = false;
  while (*p != '\0') {
    if (*p == '[') {
      optional = true;
      ++p;
    } else if (*p == ']') {
      optional = false;
      ++p;
    } else if (*p == ':') {
      ++p;
    } else {
      const char* s = p;
      while (is_alpha(*p)) ++p;
      if (p == s) {
        ++p;  // not in the table; skip
        continue;
      }
      if (n < kMaxNodes) nodes[n++] = {s, static_cast<size_t>(p - s), optional};
    }
  }
  return n;
}

constexpr size_t kMaxMnemonics = 10;

bool match_nodes(const Node* nodes, size_t nn, size_t i, const Span* m, size_t mn, size_t j) {
  if (i == nn) return j == mn;
  if (j < mn && keyword_matches(nodes[i].name, nodes[i].len, m[j].p, m[j].n) &&
      match_nodes(nodes, nn, i + 1, m, mn, j + 1)) {
    return true;
  }
  return nodes[i].optional && match_nodes(nodes, nn, i + 1, m, mn, j);
}

// ------------------------------------------------------------------------------------------
// Numbers
// ------------------------------------------------------------------------------------------

// A value rounded to `decimals` (0..6) with exactly that many decimals; missing -> 9.91E+37.
void format_fixed(const std::optional<float>& v, int decimals, char* out, size_t size) {
  if (!v || !std::isfinite(*v)) {
    TextBuf(out, size).s(kNotANumber);
    return;
  }
  long long scale = 1;
  for (int d = 0; d < decimals; ++d) scale *= 10;
  const double x = static_cast<double>(*v) * static_cast<double>(scale);
  if (!(x > -9e15 && x < 9e15)) {
    TextBuf(out, size).s(kNotANumber);
    return;
  }
  long long r = std::llround(x);
  const bool neg = r < 0;
  if (neg) r = -r;
  TextBuf t(out, size);
  if (neg) t.s("-");
  t.i(r / scale);
  if (decimals > 0) {
    t.s(".");
    const long long frac = r % scale;
    for (long long d = scale / 10; d > 0; d /= 10) {
      const char digit[2] = {static_cast<char>('0' + (frac / d) % 10), '\0'};
      t.s(digit);
    }
  }
}

enum class NumKind : uint8_t { value, min, max, def };
struct Num {
  NumKind kind = NumKind::value;
  double v = 0;
};

// Parses a numeric parameter. `unit` is 'V', 'A', 'W' or 0 (no unit allowed). Returns 0 or the
// error code.
int16_t parse_number(Span s, char unit, Num& out) {
  if (s.n == 0) return kMissingParameter;
  if (equal_ci(s.p, s.n, "MIN", 3) || equal_ci(s.p, s.n, "MINIMUM", 7)) {
    out.kind = NumKind::min;
    return 0;
  }
  if (equal_ci(s.p, s.n, "MAX", 3) || equal_ci(s.p, s.n, "MAXIMUM", 7)) {
    out.kind = NumKind::max;
    return 0;
  }
  if (equal_ci(s.p, s.n, "DEF", 3) || equal_ci(s.p, s.n, "DEFAULT", 7)) {
    out.kind = NumKind::def;
    return 0;
  }
  size_t k = 0;
  bool neg = false;
  if (k < s.n && (s.p[k] == '+' || s.p[k] == '-')) {
    neg = s.p[k] == '-';
    ++k;
  }
  double mant = 0;
  int digits = 0;
  int frac_digits = 0;
  while (k < s.n && is_digit(s.p[k])) {
    mant = mant * 10 + (s.p[k] - '0');
    ++digits;
    ++k;
  }
  if (k < s.n && s.p[k] == '.') {
    ++k;
    while (k < s.n && is_digit(s.p[k])) {
      mant = mant * 10 + (s.p[k] - '0');
      ++digits;
      ++frac_digits;
      ++k;
    }
  }
  if (digits == 0) return kDataTypeError;
  int exp = 0;
  if (k < s.n && (s.p[k] == 'e' || s.p[k] == 'E') && k + 1 < s.n &&
      (is_digit(s.p[k + 1]) || ((s.p[k + 1] == '+' || s.p[k + 1] == '-') && k + 2 < s.n && is_digit(s.p[k + 2])))) {
    ++k;
    bool eneg = false;
    if (s.p[k] == '+' || s.p[k] == '-') {
      eneg = s.p[k] == '-';
      ++k;
    }
    int e = 0;
    while (k < s.n && is_digit(s.p[k])) {
      if (e < 1000) e = e * 10 + (s.p[k] - '0');
      ++k;
    }
    exp = eneg ? -e : e;
  }
  double value = mant * std::pow(10.0, static_cast<double>(exp - frac_digits));
  if (neg) value = -value;
  while (k < s.n && is_space(s.p[k])) ++k;
  if (k < s.n) {
    // A suffix: letters only.
    const size_t start = k;
    while (k < s.n && is_alpha(s.p[k])) ++k;
    if (k != s.n || k == start) return kSyntaxError;
    const char* suf = s.p + start;
    const size_t sn = k - start;
    double mult = 1;
    char u = 0;
    if (sn == 1) {
      u = upper(suf[0]);
    } else if (sn == 2 && upper(suf[0]) == 'M') {
      u = upper(suf[1]);
      mult = 1e-3;
    }
    if (u != 'V' && u != 'A' && u != 'W') return kInvalidSuffix;
    if (unit == 0 || u != unit) return kInvalidSuffix;
    value *= mult;
  }
  if (!std::isfinite(value)) return kDataOutOfRange;
  out.kind = NumKind::value;
  out.v = value;
  return 0;
}

// ON, OFF, or a number (rounded, not 0 = on). Returns 0 or the error code.
int16_t parse_bool(Span s, bool& out) {
  if (s.n == 0) return kMissingParameter;
  if (equal_ci(s.p, s.n, "ON", 2)) {
    out = true;
    return 0;
  }
  if (equal_ci(s.p, s.n, "OFF", 3)) {
    out = false;
    return 0;
  }
  Num n;
  const int16_t e = parse_number(s, 0, n);
  if (e == kInvalidSuffix || e == kSyntaxError) return e;
  if (e != 0 || n.kind != NumKind::value) return kDataTypeError;
  out = std::llround(n.v) != 0;
  return 0;
}

// A whole number (rounded) without a unit; MIN/MAX map to lo/hi. Returns 0 or the error code.
int16_t parse_int(Span s, long lo, long hi, long& out) {
  Num n;
  const int16_t e = parse_number(s, 0, n);
  if (e != 0) return e;
  if (n.kind == NumKind::min) {
    out = lo;
    return 0;
  }
  if (n.kind == NumKind::max) {
    out = hi;
    return 0;
  }
  if (n.kind == NumKind::def) return kIllegalParameterValue;
  if (!(n.v > -1e9 && n.v < 1e9)) return kDataOutOfRange;
  out = static_cast<long>(std::lround(n.v));
  if (out < lo || out > hi) return kDataOutOfRange;
  return 0;
}

int days_in_month(int y, int m) {
  static const int kDays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) return 29;
  return kDays[m - 1];
}

// ------------------------------------------------------------------------------------------
// The command table
// ------------------------------------------------------------------------------------------

using Id = CommandId;

constexpr uint8_t kSet = 1;
constexpr uint8_t kQuery = 2;

struct Command {
  const char* pattern;  // "*IDN" for common commands, else the SCPI tree path
  uint8_t forms;        // kSet, kQuery
  Id id;
};

constexpr Command kCommands[] = {
    {"*IDN", kQuery, Id::idn},
    {"*RST", kSet, Id::rst},
    {"*CLS", kSet, Id::cls},
    {"*ESE", kSet | kQuery, Id::ese},
    {"*ESR", kQuery, Id::esr},
    {"*SRE", kSet | kQuery, Id::sre},
    {"*STB", kQuery, Id::stb},
    {"*OPC", kSet | kQuery, Id::opc},
    {"*WAI", kSet, Id::wai},
    {"*TST", kQuery, Id::tst},
    {"*RCL", kSet, Id::rcl},
    {"[SOURce:]VOLTage[:LEVel][:IMMediate][:AMPLitude]", kSet | kQuery, Id::volt},
    {"[SOURce:]CURRent[:LEVel][:IMMediate][:AMPLitude]", kSet | kQuery, Id::curr},
    {"[SOURce:]VOLTage:PROTection[:LEVel]", kSet | kQuery, Id::volt_prot},
    {"[SOURce:]CURRent:PROTection[:LEVel]", kSet | kQuery, Id::curr_prot},
    {"[SOURce:]VOLTage:PROTection:TRIPped", kQuery, Id::volt_trip},
    {"[SOURce:]CURRent:PROTection:TRIPped", kQuery, Id::curr_trip},
    {"OUTPut:PROTection:CLEar", kSet, Id::prot_clear},
    {"[SOURce:]VOLTage:LIMit", kSet | kQuery, Id::volt_lim},
    {"[SOURce:]CURRent:LIMit", kSet | kQuery, Id::curr_lim},
    {"OUTPut[:STATe]", kSet | kQuery, Id::outp},
    {"OUTPut:MODE", kQuery, Id::outp_mode},
    {"MEASure[:SCALar]:VOLTage[:DC]", kQuery, Id::meas_volt},
    {"MEASure[:SCALar]:CURRent[:DC]", kQuery, Id::meas_curr},
    {"MEASure[:SCALar]:POWer[:DC]", kQuery, Id::meas_pow},
    {"MEASure[:SCALar]:VOLTage:INPut", kQuery, Id::meas_vin},
    {"MEASure[:SCALar]:TEMPerature[:THERmistor][:DC]", kQuery, Id::meas_temp},
    {"MEASure[:SCALar]:CHARge", kQuery, Id::meas_charge},
    {"MEASure[:SCALar]:ENERgy", kQuery, Id::meas_energy},
    {"SYSTem:ERRor[:NEXT]", kQuery, Id::err_next},
    {"SYSTem:ERRor:COUNt", kQuery, Id::err_count},
    {"SYSTem:VERSion", kQuery, Id::version},
    {"SYSTem:BEEPer[:STATe]", kSet | kQuery, Id::beeper},
    {"DISPlay:BRIGhtness", kSet | kQuery, Id::brightness},
    {"SYSTem:DATE", kSet | kQuery, Id::date},
    {"SYSTem:TIME", kSet | kQuery, Id::time},
    {"SYSTem:STOP", kSet, Id::stop},
    {"SYSTem:STOP:STATe", kQuery, Id::stop_state},
    {"SYSTem:STOP:RELease", kSet, Id::stop_release},
};

// Splits "A:B:C" into mnemonics. False on an empty mnemonic ("A::B", "A:") or too many.
bool split_mnemonics(const char* p, size_t n, Span* out, size_t& count) {
  count = 0;
  size_t start = 0;
  for (size_t k = 0; k <= n; ++k) {
    if (k == n || p[k] == ':') {
      if (k == start || count >= kMaxMnemonics) return false;
      out[count++] = {p + start, k - start};
      start = k + 1;
    }
  }
  return true;
}

// The command whose pattern matches. *form_ok tells whether it has the asked form (set or query).
const Command* find_command(const Span* m, size_t mn, bool query, bool& form_ok) {
  const Command* found = nullptr;
  form_ok = false;
  for (const Command& c : kCommands) {
    if (c.pattern[0] == '*') continue;
    Node nodes[kMaxNodes];
    const size_t nn = parse_pattern(c.pattern, nodes);
    if (!match_nodes(nodes, nn, 0, m, mn, 0)) continue;
    if ((c.forms & (query ? kQuery : kSet)) != 0) {
      form_ok = true;
      return &c;
    }
    found = &c;
  }
  return found;
}

// ------------------------------------------------------------------------------------------
// One command of a line: the parser's reading, shared by exec_unit and the urgent scans
// ------------------------------------------------------------------------------------------

// Where the command starting at buf[pos] ends: the next ';' outside quotes, or len.
size_t unit_end(const char* buf, size_t pos, size_t len) {
  size_t end = pos;
  char quote = 0;
  while (end < len) {
    const char c = buf[end];
    if (quote != 0) {
      if (c == quote) quote = 0;
    } else if (c == '"' || c == '\'') {
      quote = c;
    } else if (c == ';') {
      break;
    }
    ++end;
  }
  return end;
}

constexpr size_t kMaxParams = 6;

// One command, parsed. cmd null: `err` says why, or 0 for an empty command (nothing to do).
struct Unit {
  const Command* cmd = nullptr;
  bool ran = false;  // a SYST:STOP an urgent scan ran early (kStopRan): only its path counts
  bool query = false;
  Span params[kMaxParams];
  size_t np = 0;
  int16_t err = 0;
  const char* detail = nullptr;
};

// The command a header (without its '?') names, by the path rule: a header without a leading ':'
// is tried below `path` first, then from the root (lenient: scripts that never learned the rule
// work too). `next` is the path after it: everything before its last mnemonic; `path` as it is for
// a common command, for a header that names none, and when the new path would not fit.
const Command* resolve(Span header, bool query, const Path& path, Path& next, int16_t& err, const char*& detail) {
  next = path;
  if (header.p[0] == '*') {
    for (const Command& c : kCommands) {
      if (c.pattern[0] != '*') continue;
      if (equal_ci(c.pattern, std::strlen(c.pattern), header.p, header.n)) {
        if ((c.forms & (query ? kQuery : kSet)) != 0) return &c;
        break;
      }
    }
    err = kUndefinedHeader;
    return nullptr;
  }
  bool absolute = false;
  Span h2 = header;
  if (h2.p[0] == ':') {
    absolute = true;
    ++h2.p;
    --h2.n;
  }
  Span m[kMaxMnemonics];
  size_t mn = 0;
  bool form_ok = false;
  char combined[128];
  size_t used_len = 0;
  const char* used = nullptr;
  const Command* cmd = nullptr;
  // Below the current path first, then from the root.
  const size_t path_len = std::strlen(path.data());
  if (!absolute && path_len > 0 && path_len + 1 + h2.n < sizeof(combined)) {
    std::memcpy(combined, path.data(), path_len);
    combined[path_len] = ':';
    std::memcpy(combined + path_len + 1, h2.p, h2.n);
    const size_t cl = path_len + 1 + h2.n;
    if (split_mnemonics(combined, cl, m, mn)) {
      const Command* c = find_command(m, mn, query, form_ok);
      if (c != nullptr && form_ok) {
        cmd = c;
        used = combined;
        used_len = cl;
      }
    }
  }
  if (cmd == nullptr) {
    if (!split_mnemonics(h2.p, h2.n, m, mn)) {
      err = kSyntaxError;
      detail = "An empty keyword in the command.";
      return nullptr;
    }
    const Command* c = find_command(m, mn, query, form_ok);
    if (c == nullptr || !form_ok) {
      err = kUndefinedHeader;
      return nullptr;
    }
    cmd = c;
    used = h2.p;
    used_len = h2.n;
  }
  // The new path: everything before the last mnemonic.
  size_t last = used_len;
  while (last > 0 && used[last - 1] != ':') --last;
  const size_t pl = last > 0 ? last - 1 : 0;
  if (pl < next.size()) {
    std::memcpy(next.data(), used, pl);
    next[pl] = '\0';
  }
  return cmd;
}

// One command (the text between two ';') as the parser reads it: the header checked and resolved
// against `path`, which then follows it; the parameters split at ','. Errors in the order the
// parser reports them: the header's characters, the parameters, then the header's meaning.
void parse_unit(const char* text, size_t len, Path& path, Unit& u) {
  u = Unit();
  const Span unit = trim(text, len);
  if (unit.n == 0) return;
  if (unit.p[0] == kStopRan) {
    // Marked by urgent_units (a client cannot send the mark: refuse_control_bytes()). The path
    // that every spelling of SYSTem:STOP leaves (scpi.h, kStopRan).
    for (const Command& c : kCommands) {
      if (c.id == Id::stop) u.cmd = &c;
    }
    u.ran = true;
    Path next{};
    std::memcpy(next.data(), "SYST", 4);
    path = next;
    return;
  }
  size_t h = 0;
  while (h < unit.n && !is_space(unit.p[h])) ++h;
  Span header{unit.p, h};
  const Span params_text = trim(unit.p + h, unit.n - h);
  // Known before any error, so a query that fails still counts as one (VXI-11's empty answer).
  if (header.n > 0 && header.p[header.n - 1] == '?') {
    u.query = true;
    --header.n;
  }
  for (size_t k = 0; k < unit.n; ++k) {
    const char c = unit.p[k];
    if (static_cast<unsigned char>(c) < 0x20 && c != '\t' && c != '\r') {
      u.err = kSyntaxError;
      u.detail = "A control character in the command.";
      return;
    }
  }
  if (header.n == 0) {
    u.err = kSyntaxError;
    return;
  }
  for (size_t k = 0; k < header.n; ++k) {
    const char c = header.p[k];
    if (!(is_alpha(c) || is_digit(c) || c == ':' || (c == '*' && k == 0))) {
      u.err = kSyntaxError;
      u.detail = "Unexpected character in the command.";
      return;
    }
  }
  if (params_text.n > 0) {
    size_t s = 0;
    for (size_t k = 0; k <= params_text.n; ++k) {
      if (k == params_text.n || params_text.p[k] == ',') {
        const Span p = trim(params_text.p + s, k - s);
        if (p.n == 0) {
          u.err = kSyntaxError;
          u.detail = "An empty parameter.";
          return;
        }
        if (u.np >= kMaxParams) {
          u.err = kParameterNotAllowed;
          return;
        }
        u.params[u.np++] = p;
        s = k + 1;
      }
    }
  }
  Path next;
  u.cmd = resolve(header, u.query, path, next, u.err, u.detail);
  if (u.cmd != nullptr) path = next;
}

const char* outcome_sentence(RemoteOutcome o) {
  switch (o) {
    case RemoteOutcome::conflict: return "The controller refused it now.";
    case RemoteOutcome::refused: return "The value was refused.";
    case RemoteOutcome::link: return "The supply is not answering right now.";
    case RemoteOutcome::busy: return "The supply is busy. Try again in a moment.";
    case RemoteOutcome::ok: break;
  }
  return "";
}

int16_t outcome_code(RemoteOutcome o) {
  switch (o) {
    case RemoteOutcome::conflict:
    case RemoteOutcome::busy: return kSettingsConflict;
    case RemoteOutcome::refused: return kDataOutOfRange;
    case RemoteOutcome::link: return kHardwareError;
    case RemoteOutcome::ok: break;
  }
  return kNoError;
}

}  // namespace

void refuse_control_bytes(char* p, size_t n) {
  for (size_t k = 0; k < n; ++k) {
    if (static_cast<unsigned char>(p[k]) < 0x20 && p[k] != '\t' && p[k] != '\r' && p[k] != '\n') {
      p[k] = kRefusedByte;
    }
  }
}

bool resolve_header(const char* header, size_t len, Path& path, CommandId& id) {
  Unit u;
  parse_unit(header, len, path, u);
  if (u.cmd == nullptr) return false;
  id = u.cmd->id;
  return true;
}

// ------------------------------------------------------------------------------------------
// Error queue
// ------------------------------------------------------------------------------------------

const char* code_description(int16_t code) {
  switch (code) {
    case kNoError: return "No error";
    case kSyntaxError: return "Syntax error";
    case kDataTypeError: return "Data type error";
    case kParameterNotAllowed: return "Parameter not allowed";
    case kMissingParameter: return "Missing parameter";
    case kUndefinedHeader: return "Undefined header";
    case kInvalidSuffix: return "Invalid suffix";
    case kCommandProtected: return "Command protected";
    case kSettingsConflict: return "Settings conflict";
    case kDataOutOfRange: return "Data out of range";
    case kIllegalParameterValue: return "Illegal parameter value";
    case kHardwareError: return "Hardware error";
    case kQueueOverflow: return "Queue overflow";
    case kInputBufferOverrun: return "Input buffer overrun";
    case kQueryInterrupted: return "Query INTERRUPTED";
    default: return "Error";
  }
}

void ErrorQueue::push(int16_t code, const char* detail) {
  ErrorEntry e;
  e.code = code;
  TextBuf t(e.text.data(), e.text.size());
  t.s(code_description(code));
  if (detail != nullptr && detail[0] != '\0') t.s("; ").s(detail);
  // The text goes between double quotes in SYST:ERR?: no double quote inside.
  for (char& c : e.text) {
    if (c == '"') c = '\'';
  }
  if (count_ >= q_.size()) {
    ErrorEntry& last = q_[(head_ + count_ - 1) % q_.size()];
    last = ErrorEntry();
    last.code = kQueueOverflow;
    TextBuf(last.text.data(), last.text.size()).s(code_description(kQueueOverflow));
    return;
  }
  q_[(head_ + count_) % q_.size()] = e;
  ++count_;
}

ErrorEntry ErrorQueue::pop() {
  ErrorEntry e;
  if (count_ == 0) {
    TextBuf(e.text.data(), e.text.size()).s(code_description(kNoError));
    return e;
  }
  e = q_[head_];
  head_ = (head_ + 1) % q_.size();
  --count_;
  return e;
}

// ------------------------------------------------------------------------------------------
// Session
// ------------------------------------------------------------------------------------------

Session::Session(RemoteSupply& supply) : supply_(supply) { failures_seen_ = supply_.write_failures(); }

size_t Session::feed(const char* data, size_t len) { return take(data, len, true); }

size_t Session::feed_checked(const char* data, size_t len) { return take(data, len, false); }

size_t Session::take(const char* data, size_t len, bool refuse) {
  if (end_pending_) {
    // The owed END comes first: nothing joins the line it ended. process() adds it as soon as it
    // frees room, so the input is full here and nothing is taken (the caller keeps the bytes).
    if (in_len_ == in_.size()) return 0;
    in_[in_len_++] = '\n';
    end_pending_ = false;
  }
  const size_t room = in_.size() - in_len_;
  const size_t take = len < room ? len : room;
  if (take > 0) {
    std::memcpy(in_.data() + in_len_, data, take);
    if (refuse) refuse_control_bytes(in_.data() + in_len_, take);
    in_len_ += take;
    // Bytes from the front of run_urgent_in's `extra` moved into the input (the caller feeds kept
    // bytes first): its positions shifted, so it is scanned again from its start. Scanning a line
    // twice is harmless (STOP is marked once it ran; output off and *RST are idempotent). While a
    // wait holds a full input this does not happen; it is the safe answer if it ever does.
    urgent_extra_pos_ = 0;
  }
  return take;
}

void Session::end_of_message() {
  if (end_pending_) return;  // the line has its END already
  if (in_len_ > 0 && in_[in_len_ - 1] != '\n') {
    if (in_len_ < in_.size()) {
      in_[in_len_++] = '\n';
    } else if (std::memchr(in_.data(), '\n', in_len_) == nullptr) {
      // No room for the end, and the input is all one line: an overlong one (reported once: it
      // was already if this is the rest of one being dropped).
      in_len_ = 0;
      if (!discarding_) error(kInputBufferOverrun, "The command was longer than 256 bytes.");
      discarding_ = false;
    } else {
      // Complete lines, then the start of the last one: they stay. The '\n' is owed to the last
      // line and added once the lines before it have run (process()); its length is checked then,
      // as for any line (over kMaxLine: -363, and the urgent scans leave it out meanwhile).
      end_pending_ = true;
    }
  } else if (in_len_ == 0 && discarding_) {
    discarding_ = false;  // the overlong line ends here
  }
}

void Session::consume(size_t n) {
  if (n >= out_len_) {
    out_len_ = 0;
    return;
  }
  std::memmove(out_.data(), out_.data() + n, out_len_ - n);
  out_len_ -= n;
}

uint8_t Session::status_byte() const {
  uint8_t stb = 0;
  if (errq_.size() > 0) stb |= kStbEav;
  if (out_len_ > 0) stb |= kStbMav;
  if ((esr_ & ese_) != 0) stb |= kStbEsb;
  if ((stb & sre_ & static_cast<uint8_t>(~kStbRqs)) != 0) stb |= kStbRqs;
  return stb;
}

void Session::device_clear() {
  in_len_ = 0;
  discarding_ = false;
  end_pending_ = false;
  out_len_ = 0;
  line_active_ = false;
  wait_ = Wait::none;
  out_hold_ = false;
  opc_armed_ = false;
  urgent_line_done_ = false;
  urgent_in_pos_ = 0;
  urgent_extra_pos_ = 0;
}

void Session::reset() {
  device_clear();
  path_[0] = '\0';
  last_command_.reset();
  line_answered_ = false;
  line_had_query_ = false;
  esr_ = kEsrPon;
  ese_ = 0;
  sre_ = 0;
  errq_.clear();
  failures_seen_ = supply_.write_failures();
  unsettled_write_ = false;
  clock_memo_.forget();
}

void Session::error(int16_t code, const char* detail) {
  if (quiet_) return;  // an urgent command run early: its error is reported when it runs in order
  errq_.push(code, detail);
  ++errors_total_;
  if (code <= -100 && code > -200) {
    esr_ |= kEsrCme;
  } else if (code <= -200 && code > -300) {
    esr_ |= kEsrExe;
  } else if (code <= -300 && code > -400) {
    esr_ |= kEsrDde;
  } else if (code <= -400 && code > -500) {
    esr_ |= kEsrQye;
  }
}

void Session::answer(const char* text) {
  const size_t n = std::strlen(text);
  const size_t sep = line_answered_ ? 1 : 0;
  if (out_len_ + sep + n + 1 > out_.size()) {
    // Not with the room run_line keeps (kMaxAnswer); a guard.
    error(kQueryInterrupted, "The answer did not fit.");
    return;
  }
  if (sep) out_[out_len_++] = ';';
  std::memcpy(out_.data() + out_len_, text, n);
  out_len_ += n;
  line_answered_ = true;
}

void Session::finish_line() {
  if (line_answered_) {
    if (out_len_ < out_.size()) {
      out_[out_len_++] = '\n';
    } else {
      error(kQueryInterrupted, "The earlier answers were not read.");
    }
  } else if (line_had_query_ && empty_answers_) {
    // Every query failed: the empty answer, in order (kEmptyAnswer). The room was kept for it.
    if (out_len_ < out_.size()) {
      out_[out_len_++] = kEmptyAnswer;
    } else {
      error(kQueryInterrupted, "The earlier answers were not read.");
    }
  }
  line_active_ = false;
}

void Session::check_failures() {
  const uint32_t f = supply_.write_failures();
  if (f != failures_seen_) {
    failures_seen_ = f;
    if (unsettled_write_) {
      error(kHardwareError, "A write to the supply failed after it was accepted (see the events).");
    }
  }
  if (unsettled_write_ && supply_.settled_since(write_mark_)) unsettled_write_ = false;
}

void Session::wrote(const RemoteResult& r) {
  if (r.ok()) {
    unsettled_write_ = true;
    write_mark_ = supply_.settled_mark();
    return;
  }
  error(outcome_code(r.outcome), r.text[0] != '\0' ? r.text.data() : outcome_sentence(r.outcome));
}

namespace {

enum class Urgent : uint8_t { none, stop, output_off, rst };

// STOP, output off and *RST must not wait behind *OPC? or *WAI: what a parsed command is. Output
// off only with one parameter the parser reads as off; "OUTP ON", "OUTP 1" or a bad parameter
// waits for its turn.
Urgent urgent_kind(const Unit& u) {
  if (u.cmd == nullptr || u.ran || u.query) return Urgent::none;
  switch (u.cmd->id) {
    case Id::stop: return Urgent::stop;
    case Id::rst: return Urgent::rst;
    case Id::outp: {
      bool on = true;
      return u.np == 1 && parse_bool(u.params[0], on) == 0 && !on ? Urgent::output_off : Urgent::none;
    }
    default: return Urgent::none;
  }
}

}  // namespace

void Session::urgent_units(char* buf, size_t len, Path path, int64_t now_ms) {
  size_t pos = 0;
  while (pos < len) {
    const size_t end = unit_end(buf, pos, len);
    // As run_line takes it, with the path the parser will have then: it follows every command.
    const Path before = path;
    Unit unit;
    parse_unit(buf + pos, end - pos, path, unit);
    const Urgent u = urgent_kind(unit);
    if (u != Urgent::none) {
      const Path saved = path_;
      const Wait w = wait_;
      path_ = before;
      wait_ = Wait::none;
      if (u == Urgent::stop) {
        exec_unit(buf + pos, end - pos, now_ms);
        // Done: marked, so it does not run a second time but keeps its place in the path (scpi.h,
        // kStopRan). Its first character: the unit is not empty, it named SYST:STOP.
        size_t k = pos;
        while (k < end && is_space(buf[k])) ++k;
        if (k < end) buf[k] = kStopRan;
      } else {
        // Output off and *RST run now, quietly, and once more in their place (both are idempotent),
        // so the final state is the one of the commands in order; their errors are reported then.
        quiet_ = true;
        exec_unit(buf + pos, end - pos, now_ms);
        quiet_ = false;
      }
      wait_ = w;
      path_ = saved;
    }
    pos = end + 1;
  }
}

void Session::urgent_lines(char* buf, size_t len, bool skip_first, int64_t now_ms) {
  size_t pos = 0;
  while (pos < len) {
    size_t nl = pos;
    while (nl < len && buf[nl] != '\n') ++nl;
    // As process() takes lines: one longer than kMaxLine ('\r' counted) is dropped with -363.
    // Each line starts at the root, as in process().
    if (!skip_first && nl - pos <= kMaxLine) urgent_units(buf + pos, nl - pos, Path{}, now_ms);
    skip_first = false;
    pos = nl + 1;
  }
}

void Session::run_urgent(int64_t now_ms) {
  if (!urgent_line_done_ && line_active_ && line_pos_ < line_len_) {
    // The rest of the waiting line: the commands before the wait ran and set the path.
    urgent_units(line_.data() + line_pos_, line_len_ - line_pos_, path_, now_ms);
  }
  if (line_active_) urgent_line_done_ = true;  // (none while the output holds the next line)
  // Complete lines received meanwhile (the input is not consumed while a wait holds it). With an
  // END owed, the last line is complete too (urgent_lines takes a last line without '\n').
  size_t last_nl = in_len_;
  while (!end_pending_ && last_nl > urgent_in_pos_ && in_[last_nl - 1] != '\n') --last_nl;
  if (last_nl > urgent_in_pos_) {
    // While an overlong line is being dropped, the input starts with its rest.
    urgent_lines(in_.data() + urgent_in_pos_, last_nl - urgent_in_pos_, discarding_ && urgent_in_pos_ == 0, now_ms);
    urgent_in_pos_ = last_nl;
  }
}

void Session::run_urgent_in(char* extra, size_t len, int64_t now_ms) {
  if (!held()) return;
  run_urgent(now_ms);  // the input first: it came before
  if (urgent_extra_pos_ > len) urgent_extra_pos_ = 0;  // not the bytes scanned before: all again
  size_t pos = urgent_extra_pos_;
  if (pos == 0) {
    // The first line of `extra` continues the input's last one (from after its last '\n'; with an
    // END owed to that one, `extra` starts a line of its own: urgent_joined).
    size_t nl = 0;
    while (nl < len && extra[nl] != '\n') ++nl;
    if (nl == len) return;  // not complete yet
    urgent_joined(extra, nl, now_ms);
    pos = nl + 1;
  }
  size_t last_nl = len;
  while (last_nl > pos && extra[last_nl - 1] != '\n') --last_nl;
  if (last_nl > pos) urgent_lines(extra + pos, last_nl - pos, false, now_ms);
  urgent_extra_pos_ = last_nl > pos ? last_nl : pos;
}

void Session::urgent_joined(char* extra, size_t nl, int64_t now_ms) {
  size_t tail = in_len_;
  while (!end_pending_ && tail > 0 && in_[tail - 1] != '\n') --tail;  // END owed: no part in the input
  const size_t head = in_len_ - tail;
  const bool dropped = discarding_ && tail == 0;  // the rest of an overlong line
  if (dropped || head + nl > kMaxLine) return;
  if (head == 0) {
    urgent_units(extra, nl, Path{}, now_ms);
    return;
  }
  // One line in two buffers: scanned as one, and written back (a STOP's mark goes where its first
  // character is).
  std::array<char, kMaxLine> joined;
  std::memcpy(joined.data(), in_.data() + tail, head);
  std::memcpy(joined.data() + head, extra, nl);
  urgent_units(joined.data(), head + nl, Path{}, now_ms);
  std::memcpy(in_.data() + tail, joined.data(), head);
  std::memcpy(extra, joined.data() + head, nl);
}

void Session::run_urgent_ahead(char* ahead, size_t len, size_t from, int64_t now_ms) {
  size_t nl = 0;
  while (nl < len && ahead[nl] != '\n') ++nl;
  if (nl == len) return;  // no complete line yet
  if (nl >= from) urgent_joined(ahead, nl, now_ms);
  size_t pos = nl + 1;
  while (pos < len) {
    size_t end = pos;
    while (end < len && ahead[end] != '\n') ++end;
    if (end == len) break;  // the last line is not complete yet
    // As process() takes lines: one longer than kMaxLine is dropped with -363, nothing of it runs.
    if (end >= from && end - pos <= kMaxLine) urgent_units(ahead + pos, end - pos, Path{}, now_ms);
    pos = end + 1;
  }
}

void Session::process(int64_t now_ms) {
  check_failures();
  if (opc_armed_ && supply_.settled_since(opc_mark_)) {
    opc_armed_ = false;
    esr_ |= kEsrOpc;
  }
  if (wait_ != Wait::none) {
    const bool settled = supply_.settled_since(wait_mark_);
    if (!settled && now_ms < wait_deadline_ms_) {
      run_urgent(now_ms);
      return;
    }
    if (!settled) {
      error(kHardwareError, "Not every write was confirmed by the supply within 10 s.");
    }
    if (wait_ == Wait::opc_query) answer("1");
    wait_ = Wait::none;
    urgent_line_done_ = false;
    urgent_in_pos_ = 0;
    urgent_extra_pos_ = 0;
  }
  for (;;) {
    if (line_active_) {
      run_line(now_ms);
      if (wait_ != Wait::none || out_hold_) {
        run_urgent(now_ms);
        return;
      }
      continue;
    }
    // The next complete line from the input.
    size_t nl = 0;
    while (nl < in_len_ && in_[nl] != '\n') ++nl;
    if (nl == in_len_) {
      // No complete line. One that can no longer fit is dropped up to its end.
      if (in_len_ > kMaxLine) {
        in_len_ = 0;
        if (!discarding_) error(kInputBufferOverrun, "The command was longer than 256 bytes.");
        discarding_ = true;
      }
      return;
    }
    const size_t take = nl + 1;
    if (discarding_) {
      discarding_ = false;  // the rest of the overlong line
    } else if (nl > kMaxLine) {
      error(kInputBufferOverrun, "The command was longer than 256 bytes.");
    } else {
      size_t n = nl;
      while (n > 0 && in_[n - 1] == '\r') --n;
      std::memcpy(line_.data(), in_.data(), n);
      line_[n] = '\0';
      line_len_ = n;
      line_pos_ = 0;
      line_active_ = true;
      path_[0] = '\0';
      line_answered_ = false;
      line_had_query_ = false;
      urgent_line_done_ = false;  // a hold or wait in this line scans its rest anew
    }
    std::memmove(in_.data(), in_.data() + take, in_len_ - take);
    in_len_ -= take;
    // What the urgent scans saw of the input moves with it (scanned lines are not scanned again).
    urgent_in_pos_ = urgent_in_pos_ > take ? urgent_in_pos_ - take : 0;
    if (end_pending_) {
      // Room now for the END owed to the last line: that line is complete and runs in its turn.
      in_[in_len_++] = '\n';
      end_pending_ = false;
    }
  }
}

void Session::run_line(int64_t now_ms) {
  out_hold_ = false;
  while (line_pos_ < line_len_) {
    const size_t end = unit_end(line_.data(), line_pos_, line_len_);
    const size_t start = line_pos_;
    // A query writes its answer straight into the output, so a line's answers go out as they are
    // made (40 "*IDN?" on one line are all answered). Room for the longest answer, its separator
    // and the line's '\n' first; else the line waits here until the caller consumes some.
    if (std::memchr(line_.data() + start, '?', end - start) != nullptr &&
        out_.size() - out_len_ < kMaxAnswer + 2) {
      out_hold_ = true;
      return;
    }
    line_pos_ = end < line_len_ ? end + 1 : line_len_;
    exec_unit(line_.data() + start, end - start, now_ms);
    if (wait_ != Wait::none) return;
  }
  if ((line_answered_ || (line_had_query_ && empty_answers_)) && out_len_ >= out_.size()) {
    out_hold_ = true;  // the line's '\n' or empty answer (kept room makes this rare)
    return;
  }
  finish_line();
}

void Session::exec_unit(const char* text, size_t len, int64_t now_ms) {
  Unit u;
  parse_unit(text, len, path_, u);  // the path follows it
  if (u.cmd == nullptr) {
    if (u.err == 0) return;  // an empty command
    // A query the parser refused is still a query: over VXI-11 it gets its empty answer, in order.
    if (u.query) line_had_query_ = true;
    last_command_.reset();
    error(u.err, u.detail);
    return;
  }
  last_command_ = u.cmd->id;
  if (u.ran) return;  // a SYST:STOP that ran early: the path is set, nothing more
  const Command* cmd = u.cmd;
  const bool query = u.query;
  const Span* params = u.params;
  const size_t np = u.np;
  if (query) line_had_query_ = true;

  // Parameter count checks: per command below; a shared helper for the common cases.
  auto no_params = [&]() {
    if (np > 0) {
      error(kParameterNotAllowed);
      return false;
    }
    return true;
  };
  auto one_param = [&]() {
    if (np == 0) {
      error(kMissingParameter);
      return false;
    }
    if (np > 1) {
      error(kParameterNotAllowed);
      return false;
    }
    return true;
  };
  // Write permission: everything changing the supply needs control mode; output off and STOP
  // are allowed in read mode too.
  auto may_write = [&](bool off_or_stop) {
    if (mode_ == RemoteMode::control || (mode_ == RemoteMode::read && off_or_stop)) return true;
    error(kCommandProtected, "This interface is read only (Settings, Interfaces).");
    return false;
  };

  RemoteReadings rd;
  auto load = [&]() { supply_.readings(rd, now_ms); };
  char buf[96];

  // A V or A setpoint, OVP or OCP from a parameter: value, MIN, MAX, DEF.
  auto setpoint_value = [&](Span p, char want_unit, float min_v, const std::optional<float>& max_v, float def_v,
                            float& out) {
    Num n;
    const int16_t e = parse_number(p, want_unit, n);
    if (e != 0) {
      error(e);
      return false;
    }
    switch (n.kind) {
      case NumKind::min: out = min_v; return true;
      case NumKind::def: out = def_v; return true;
      case NumKind::max:
        if (!max_v) {
          error(kHardwareError, "The limits are not known yet: the supply has not answered.");
          return false;
        }
        out = *max_v;
        return true;
      case NumKind::value: break;
    }
    if (n.v < 0) {
      error(kDataOutOfRange, "The value must be 0 or more.");
      return false;
    }
    if (n.v > 1e6) {
      error(kDataOutOfRange, "The value is far above the supply's range.");
      return false;
    }
    out = static_cast<float>(n.v);
    return true;
  };
  // "VOLT?", "VOLT? MIN" ...: the reading or the bound.
  auto query_bound = [&](const std::optional<float>& value, const std::optional<float>& min_v,
                         const std::optional<float>& max_v, const std::optional<float>& def_v, int decimals) {
    if (np > 1) {
      error(kParameterNotAllowed);
      return;
    }
    std::optional<float> v = value;
    if (np == 1) {
      Num n;
      const int16_t e = parse_number(params[0], 0, n);
      if (e != 0 || n.kind == NumKind::value) {
        error(e != 0 ? e : static_cast<int16_t>(kIllegalParameterValue), "Use MIN, MAX or DEF.");
        return;
      }
      v = n.kind == NumKind::min ? min_v : n.kind == NumKind::max ? max_v : def_v;
    }
    format_fixed(v, decimals, buf, sizeof(buf));
    answer(buf);
  };
  auto answer_bool = [&](const std::optional<bool>& b) { answer(!b ? kNotANumber : (*b ? "1" : "0")); };
  auto answer_int = [&](long v) {
    TextBuf(buf, sizeof(buf)).i(v);
    answer(buf);
  };
  auto settings_write = [&](size_t index, uint16_t value) {
    SettingsRequest s;
    s.value[index] = value;
    wrote(supply_.settings_set(s));
  };

  switch (cmd->id) {
    // --- IEEE 488.2 common commands -----------------------------------------------------------
    case Id::idn: {
      if (!no_params()) return;
      load();
      char serial[16] = "unknown";
      char fw[12] = "unknown";
      if (rd.st.serial) TextBuf(serial, sizeof(serial)).i(static_cast<long long>(*rd.st.serial));
      if (rd.st.firmware_raw) format_firmware(*rd.st.firmware_raw, fw, sizeof(fw));
      char idn[96];
      TextBuf(idn, sizeof(idn))
          .s("RIDEN,")
          .s(rd.model != nullptr ? rd.model->name : "unknown")
          .s(",")
          .s(serial)
          .s(",")
          .s(fw)
          .s("/")
          .s(rd.controller_version);
      answer(idn);
      return;
    }
    case Id::rst: {
      if (!no_params() || !may_write(true)) return;
      load();
      if (rd.engine_owns) {
        // VISA drivers send *RST when they connect: it must not end a charge or a run. OUTP OFF and
        // SYST:STOP are the deliberate ways to do that.
        error(kSettingsConflict, "A charge or a run controls the output; *RST changes nothing now. Use OUTP OFF or SYST:STOP to end it.");
        return;
      }
      opc_armed_ = false;
      Setpoints off;
      off.on = false;
      wrote(supply_.set_output(off));
      return;
    }
    case Id::cls:
      if (!no_params()) return;
      errq_.clear();
      esr_ = 0;
      opc_armed_ = false;
      return;
    case Id::ese:
    case Id::sre: {
      uint8_t& reg = cmd->id == Id::ese ? ese_ : sre_;
      if (query) {
        if (!no_params()) return;
        answer_int(reg);
        return;
      }
      if (!one_param()) return;
      long v;
      const int16_t e = parse_int(params[0], 0, 255, v);
      if (e != 0) {
        error(e, "The value is 0 to 255.");
        return;
      }
      reg = static_cast<uint8_t>(v);
      if (cmd->id == Id::sre) reg &= static_cast<uint8_t>(~kStbRqs);
      return;
    }
    case Id::esr:
      if (!no_params()) return;
      answer_int(esr_);
      esr_ = 0;
      return;
    case Id::stb:
      if (!no_params()) return;
      answer_int(status_byte());
      return;
    case Id::opc:
      if (!no_params()) return;
      if (!query) {
        opc_armed_ = true;
        opc_mark_ = supply_.settled_mark();
        if (supply_.settled_since(opc_mark_)) {
          opc_armed_ = false;
          esr_ |= kEsrOpc;
        }
        return;
      }
      wait_mark_ = supply_.settled_mark();
      if (supply_.settled_since(wait_mark_)) {
        answer("1");
        return;
      }
      wait_ = Wait::opc_query;
      wait_deadline_ms_ = now_ms + kOpcTimeoutMs;
      return;
    case Id::wai:
      if (!no_params()) return;
      wait_mark_ = supply_.settled_mark();
      if (!supply_.settled_since(wait_mark_)) {
        wait_ = Wait::wai;
        wait_deadline_ms_ = now_ms + kOpcTimeoutMs;
      }
      return;
    case Id::tst:
      if (!no_params()) return;
      answer("0");
      return;
    case Id::rcl: {
      if (!one_param()) return;
      long n;
      const int16_t e = parse_int(params[0], 1, 9, n);
      if (e != 0) {
        error(e, "Presets are numbered 1 to 9.");
        return;
      }
      if (!may_write(false)) return;
      wrote(supply_.preset_recall(static_cast<int>(n)));
      return;
    }

    // --- source -------------------------------------------------------------------------------
    case Id::volt:
    case Id::volt_lim:
    case Id::curr:
    case Id::curr_lim: {
      const bool volt = cmd->id == Id::volt || cmd->id == Id::volt_lim;
      load();
      const std::optional<float> max_v = volt ? rd.v_max : rd.i_max;
      if (query) {
        query_bound(volt ? rd.st.v_set : rd.st.i_set, 0.0f, max_v, 0.0f, volt ? 3 : 4);
        return;
      }
      if (!one_param()) return;
      float v;
      if (!setpoint_value(params[0], volt ? 'V' : 'A', 0.0f, max_v, 0.0f, v)) return;
      if (!may_write(false)) return;
      Setpoints sp;
      (volt ? sp.v_set : sp.i_set) = v;
      wrote(supply_.set_output(sp));
      return;
    }
    case Id::volt_prot:
    case Id::curr_prot: {
      const bool volt = cmd->id == Id::volt_prot;
      load();
      std::optional<float> current;
      if (rd.st.presets[0]) current = volt ? rd.st.presets[0]->ovp : rd.st.presets[0]->ocp;
      const std::optional<float> max_v = volt ? rd.ovp_max : rd.ocp_max;
      // MIN is the setpoint itself (OVP and OCP cannot be below it); DEF the model's ceiling.
      const std::optional<float> min_v = volt ? rd.st.v_set : rd.st.i_set;
      if (query) {
        query_bound(current, min_v, max_v, max_v, volt ? 3 : 4);
        return;
      }
      if (!one_param()) return;
      if (!max_v || !min_v) {
        // MIN/MAX/DEF need them; a plain value is checked by the service.
        Num n;
        if (parse_number(params[0], volt ? 'V' : 'A', n) == 0 && n.kind != NumKind::value) {
          error(kHardwareError, "The setpoints and limits are not known yet: the supply has not answered.");
          return;
        }
      }
      float v;
      if (!setpoint_value(params[0], volt ? 'V' : 'A', min_v.value_or(0.0f), max_v, max_v.value_or(0.0f), v)) return;
      if (!may_write(false)) return;
      std::optional<float> ovp, ocp;
      (volt ? ovp : ocp) = v;
      wrote(supply_.protection_set(ovp, ocp));
      return;
    }
    case Id::volt_trip:
    case Id::curr_trip: {
      if (!no_params()) return;
      load();
      std::optional<bool> tripped;
      if (rd.st.protection) {
        tripped = *rd.st.protection == (cmd->id == Id::volt_trip ? Protection::ovp : Protection::ocp);
      }
      answer_bool(tripped);
      return;
    }
    case Id::prot_clear:
      if (!no_params() || !may_write(false)) return;
      wrote(supply_.protection_clear());
      return;
    case Id::outp: {
      if (query) {
        if (!no_params()) return;
        load();
        answer_bool(rd.st.output);
        return;
      }
      if (!one_param()) return;
      bool on;
      const int16_t e = parse_bool(params[0], on);
      if (e != 0) {
        error(e, "Use ON, OFF, 1 or 0.");
        return;
      }
      if (!may_write(!on)) return;
      Setpoints sp;
      sp.on = on;
      wrote(supply_.set_output(sp));
      return;
    }
    case Id::outp_mode:
      if (!no_params()) return;
      load();
      if (!rd.st.mode) {
        error(kHardwareError, "The output mode is not known right now.");
        return;
      }
      answer(mode_name(*rd.st.mode));
      return;

    // --- measurements -------------------------------------------------------------------------
    case Id::meas_volt:
    case Id::meas_curr:
    case Id::meas_pow:
    case Id::meas_vin:
    case Id::meas_charge:
    case Id::meas_energy: {
      if (!no_params()) return;
      load();
      std::optional<float> v;
      int decimals = 3;
      switch (cmd->id) {
        case Id::meas_volt: v = rd.st.v_out; break;
        case Id::meas_curr:
          v = rd.st.i_out;
          decimals = 4;
          break;
        case Id::meas_pow: v = rd.st.p_out; break;
        case Id::meas_vin: v = rd.st.v_in; decimals = 2; break;
        case Id::meas_charge: v = rd.st.ah; break;
        default: v = rd.st.wh; break;
      }
      format_fixed(v, decimals, buf, sizeof(buf));
      answer(buf);
      return;
    }
    case Id::meas_temp: {
      if (np > 1) {
        error(kParameterNotAllowed);
        return;
      }
      bool probe = false;
      if (np == 1) {
        const Span p = params[0];
        if (equal_ci(p.p, p.n, "PROB", 4) || equal_ci(p.p, p.n, "PROBE", 5)) {
          probe = true;
        } else if (!(equal_ci(p.p, p.n, "SYST", 4) || equal_ci(p.p, p.n, "SYSTEM", 6))) {
          error(kIllegalParameterValue, "Use SYSTem or PROBe.");
          return;
        }
      }
      load();
      std::optional<float> t = probe ? rd.st.temp_ext_c : rd.st.temp_int_c;
      // The probe reads outside -40..125 °C when none is plugged in: missing, not a value.
      if (probe && t && (*t < kProbeMinC || *t > kProbeMaxC)) t.reset();
      format_fixed(t, 1, buf, sizeof(buf));
      answer(buf);
      return;
    }

    // --- system -------------------------------------------------------------------------------
    case Id::err_next: {
      if (!no_params()) return;
      const ErrorEntry e = errq_.pop();
      char line[kErrorTextLen + 16];
      TextBuf(line, sizeof(line)).i(e.code).s(",\"").s(e.text.data()).s("\"");
      answer(line);
      return;
    }
    case Id::err_count:
      if (!no_params()) return;
      answer_int(static_cast<long>(errq_.size()));
      return;
    case Id::version:
      if (!no_params()) return;
      answer("1999.0");
      return;
    case Id::beeper: {
      if (query) {
        if (!no_params()) return;
        load();
        std::optional<bool> b;
        if (rd.st.settings) b = rd.st.settings->buzzer != 0;
        answer_bool(b);
        return;
      }
      if (!one_param()) return;
      bool on;
      const int16_t e = parse_bool(params[0], on);
      if (e != 0) {
        error(e, "Use ON, OFF, 1 or 0.");
        return;
      }
      if (!may_write(false)) return;
      settings_write(3, on ? 1 : 0);
      return;
    }
    case Id::brightness: {
      if (query) {
        if (!no_params()) return;
        load();
        if (!rd.st.settings) {
          answer(kNotANumber);
          return;
        }
        answer_int(rd.st.settings->backlight);
        return;
      }
      if (!one_param()) return;
      long v;
      const int16_t e = parse_int(params[0], 0, 5, v);
      if (e != 0) {
        error(e, "The brightness is 0 to 5.");
        return;
      }
      if (!may_write(false)) return;
      settings_write(6, static_cast<uint16_t>(v));
      return;
    }
    case Id::date:
    case Id::time: {
      const bool is_date = cmd->id == Id::date;
      load();
      if (query) {
        if (!no_params()) return;
        if (!rd.st.clock) {
          error(kHardwareError, "The supply's clock is not known right now.");
          return;
        }
        const ClockValue& c = *rd.st.clock;
        TextBuf t(buf, sizeof(buf));
        if (is_date) {
          t.i(c.year).s(",").i(c.month).s(",").i(c.day);
        } else {
          t.i(c.hour).s(",").i(c.minute).s(",").i(c.second);
        }
        answer(buf);
        return;
      }
      if (np < 3) {
        error(kMissingParameter);
        return;
      }
      if (np > 3) {
        error(kParameterNotAllowed);
        return;
      }
      long a, b, c;
      int16_t e;
      if (is_date) {
        if ((e = parse_int(params[0], 2000, 2099, a)) != 0 || (e = parse_int(params[1], 1, 12, b)) != 0 ||
            (e = parse_int(params[2], 1, 31, c)) != 0) {
          error(e, "The date is year (2000..2099), month, day.");
          return;
        }
        if (c > days_in_month(static_cast<int>(a), static_cast<int>(b))) {
          error(kDataOutOfRange, "That month has fewer days.");
          return;
        }
      } else {
        if ((e = parse_int(params[0], 0, 23, a)) != 0 || (e = parse_int(params[1], 0, 59, b)) != 0 ||
            (e = parse_int(params[2], 0, 59, c)) != 0) {
          error(e, "The time is hour (0..23), minute, second.");
          return;
        }
      }
      if (!may_write(false)) return;
      // The clock is written as a whole: the other half as the supply's clock stands now. That is
      // this session's last clock write while the readings do not show it yet (a DATE and a TIME
      // on one line must not take the old date back), else the clock as read, advanced by its age
      // (remote.h, ClockMemo).
      const std::optional<ClockValue> base = clock_memo_.now(rd.st.clock, rd.clock_age_ms, now_ms);
      if (!base) {
        error(kHardwareError, "The supply's clock is not known right now, so the rest of it cannot be kept.");
        return;
      }
      ClockValue cv = *base;
      if (is_date) {
        cv.year = static_cast<uint16_t>(a);
        cv.month = static_cast<uint16_t>(b);
        cv.day = static_cast<uint16_t>(c);
      } else {
        cv.hour = static_cast<uint16_t>(a);
        cv.minute = static_cast<uint16_t>(b);
        cv.second = static_cast<uint16_t>(c);
      }
      const RemoteResult r = supply_.clock_set(cv);
      if (r.ok()) clock_memo_.wrote(cv, now_ms);
      wrote(r);
      return;
    }
    case Id::stop:
      // STOP first, whatever else is wrong with the command; then the error.
      if (mode_ == RemoteMode::off) {
        may_write(true);
        return;
      }
      supply_.stop();
      if (np > 0) error(kParameterNotAllowed, "SYSTem:STOP takes no parameter (STOP was given).");
      return;
    case Id::stop_state:
      if (!no_params()) return;
      load();
      answer(rd.stop_latched ? "1" : "0");
      return;
    case Id::stop_release:
      if (!no_params() || !may_write(false)) return;
      wrote(supply_.stop_release());
      return;
  }
}

}  // namespace scpi
}  // namespace rdc
