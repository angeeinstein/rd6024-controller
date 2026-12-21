// The register view of Modbus TCP and the RTU bridge (docs/spec/instruments.md "Modbus TCP"): the
// supply's own register map, with the supply's own scaling, answered from the controller's copy
// where it has one, forwarded to the supply otherwise, and every write mapped to one typed request
// of RemoteSupply (the guard decides), never to a register write.
//
// One RegisterView per client connection (it keeps the halves of a clock or a preset written
// register by register). It works on PDUs: the function code and its data, without the MBAP
// header or the RTU address and CRC (modbus_tcp.h, rtu_frame.h).
//
//   Pdu out;
//   switch (view.handle(pdu, len, copy, mode, supply, now_ms, out)) {
//     case RegisterView::Step::reply:   send(out); break;
//     case RegisterView::Step::forward: read view.forward_start()/forward_count() from the supply,
//                                       then view.forwarded(regs, n, out) or
//                                       view.forward_failed(exception, out); send(out); break;
//   }
//
// Functions: 03 and 04 (the same map), 06, 16; anything else answers exception 0x01.
//
// Reads (at most 125 registers): when every register is in a group the controller reads (rd_models.h
// Group) the copy answers, provided every group it touches is current (remote.h, copy_fresh);
// otherwise exception 0x0B. A range with any other register is forwarded as one read.
//
// Writes: only these registers, each as its request:
//   8, 9      V set, I set (set_output)              18   output (set_output)
//   19        preset recall 1..9                      48..53 the clock, as a whole when 53 is written
//   66..72    the settings (settings_set)             82, 83 OVP, OCP of M0 (protection_set)
//   84..119   M1..M9 (preset_put), a preset as a whole when its fourth register (OCP) is written
// Any other register, and always 55..62 and 256, answers 0x02 and nothing is requested. A write
// of several registers is checked as a whole first and must stay within one request (one row
// above, one preset); a range that spans two requests answers 0x02, so a write is never applied
// in part. Registers before the completing one (48..52, a preset's first three) are kept for this
// connection for 10 s. A missing clock part comes from this connection's last clock write while
// the copy does not show it yet (remote.h, ClockMemo), else from the copy's clock advanced by the
// copy's age;
// a missing preset part from the copy, unless that preset was written and not read back yet; if
// there is none, the write answers 0x0B.
//
// Exceptions for refusals: read mode 0x01 (except register 18 = 0); a value out of the register's
// range or refused by a limit 0x03; a conflict (owner, Local, STOP latched) or a full write queue
// 0x06; the link not ok or a value the request needs not known 0x0B.
//
// Pure: no clock reads, no heap, no I/O. Not thread-safe.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "modbus_rtu.h"
#include "remote.h"

namespace rdc {
namespace modbus {

constexpr uint8_t kReadInput = 0x04;  // read input registers: the same map as 03 here

// Exception codes (Modbus application protocol 1.1b3, section 7).
constexpr uint8_t kExIllegalFunction = 0x01;
constexpr uint8_t kExIllegalAddress = 0x02;
constexpr uint8_t kExIllegalValue = 0x03;
constexpr uint8_t kExBusy = 0x06;          // server device busy
constexpr uint8_t kExTargetFailed = 0x0B;  // gateway target device failed to respond

// The largest PDU (function + data) of Modbus: 253 bytes.
constexpr size_t kMaxPdu = 253;
struct Pdu {
  std::array<uint8_t, kMaxPdu> bytes{};
  size_t len = 0;
};
// Received request bytes a deframer keeps beyond the frame being received (TCP and RTU): requests
// waiting behind a forwarded read (instruments.md, "Output off never waits").
constexpr size_t kRequestKeep = 1024;

// An exception answer to function `fn`.
void exception_pdu(uint8_t fn, uint8_t code, Pdu& out);

// True for a write of 0 to register 18 alone (output off, by function 6 or 16): the firmware runs
// it at once, also while an earlier request of the same client waits for a forwarded read.
bool is_output_off_request(const uint8_t* pdu, size_t len);

// What a register is written as. none: not writable.
enum class WriteKind : uint8_t { none, setpoints, recall, clock, settings, protection, preset };
struct WriteTarget {
  WriteKind kind = WriteKind::none;
  uint8_t preset = 0;  // 1..9 for WriteKind::preset
};
// Never anything but none for 55..62 and 256 (and every register not in the table above).
WriteTarget write_target(uint16_t reg);

class RegisterView {
 public:
  RegisterView() { reset(); }

  enum class Step : uint8_t {
    reply,    // `out` holds the answer
    forward,  // read forward_start()..+forward_count() from the supply, then forwarded()
  };

  Step handle(const uint8_t* pdu, size_t len, const RegisterCopy& copy, RemoteMode mode, RemoteSupply& supply,
              int64_t now_ms, Pdu& out);

  uint8_t forward_function() const { return fwd_fn_; }
  uint16_t forward_start() const { return fwd_start_; }
  uint16_t forward_count() const { return fwd_count_; }
  // The forwarded read's registers (count must be forward_count()).
  void forwarded(const uint16_t* regs, size_t count, Pdu& out);
  void forward_failed(uint8_t exception, Pdu& out);

  // Forgets the registers kept for a clock or preset (the connection closed).
  void reset();

  // Requests answered with an exception since this view was made.
  uint32_t exceptions() const { return exceptions_; }

  static constexpr int64_t kStageMaxAgeMs = 10000;

 private:
  Step fail(uint8_t fn, uint8_t code, Pdu& out);
  Step read(uint8_t fn, uint16_t start, uint16_t count, const RegisterCopy& copy, int64_t now_ms, Pdu& out);
  Step write(uint8_t fn, uint16_t start, const uint16_t* values, size_t count, const RegisterCopy& copy,
             RemoteMode mode, RemoteSupply& supply, int64_t now_ms, Pdu& out);
  // A staged register (48..53, 84..119) if kept and young enough.
  bool staged(uint16_t reg, int64_t now_ms, uint16_t& out) const;
  // A staged register, else the copy's if current.
  bool part(uint16_t reg, const RegisterCopy& copy, GroupId group, int64_t now_ms, uint16_t& out) const;

  uint8_t fwd_fn_ = 0;
  uint16_t fwd_start_ = 0;
  uint16_t fwd_count_ = 0;
  uint32_t exceptions_ = 0;

  // Kept parts: the clock 48..53 and the presets 84..119 (value and when it was written; -1 none).
  std::array<uint16_t, 6> clock_val_{};
  std::array<int64_t, 6> clock_ms_{};
  std::array<uint16_t, 36> preset_val_{};
  std::array<int64_t, 36> preset_ms_{};
  // The last clock this connection wrote, until the copy shows it (the parts not written).
  ClockMemo clock_memo_;
};

}  // namespace modbus
}  // namespace rdc
