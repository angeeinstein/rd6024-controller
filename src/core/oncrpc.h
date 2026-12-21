// ONC RPC for SCPI over VXI-11 (instruments.md "SCPI"): XDR, RPC call and reply messages, TCP
// record marking, the portmapper and the VXI-11 core channel.
//
// References: RFC 4506 (XDR), RFC 5531 (RPC version 2), RFC 1833 (portmapper version 2), and the
// VXI-11 specification (VXIbus Consortium, TCP/IP Instrument Protocol, rev. 1.0, 1995), whose
// RPCL definitions give the message layouts below. XDR: every item is a multiple of 4 bytes,
// big-endian; an `unsigned char`, `bool`, `long` and `unsigned short` are each one 4-byte word;
// opaque<> is a length word, the bytes, then zero padding to a multiple of 4.
//
// RPC call (RFC 5531 section 9), in this order:
//   xid, msg_type (0 = CALL), rpcvers (2), prog, vers, proc,
//   cred (flavor, opaque<400> body), verf (flavor, opaque<400> body), then the procedure's arguments.
// RPC reply:
//   xid, msg_type (1 = REPLY), reply_stat (0 = MSG_ACCEPTED, 1 = MSG_DENIED);
//   accepted: verf (flavor 0 AUTH_NONE, empty body), accept_stat (0 SUCCESS, 1 PROG_UNAVAIL,
//             2 PROG_MISMATCH + low and high version, 3 PROC_UNAVAIL, 4 GARBAGE_ARGS), results;
//   denied:   reject_stat (0 RPC_MISMATCH + low and high RPC version).
// TCP record marking (RFC 5531 section 11): every fragment starts with a 4-byte word, bit 31 set on
// the last fragment of a message, bits 0..30 the fragment's length.
//
// Portmapper (program 100000, version 2, TCP and UDP port 111): procedure 0 NULL, and 3 GETPORT,
// argument mapping {prog, vers, prot (6 TCP, 17 UDP), port}, result one word: the port, 0 when not
// registered. Only the VXI-11 core (TCP) and the portmapper itself are registered here.
//
// VXI-11 core channel (program 0x0607AF, version 1, TCP), the procedures served:
//   10 create_link   Create_LinkParms {long clientId; bool lockDevice; unsigned long lock_timeout;
//                    string device<>}
//                    -> Create_LinkResp {Device_ErrorCode error; Device_Link lid;
//                    unsigned short abortPort; unsigned long maxRecvSize}
//   11 device_write  Device_WriteParms {Device_Link lid; unsigned long io_timeout;
//                    unsigned long lock_timeout; Device_Flags flags; opaque data<>}
//                    -> Device_WriteResp {Device_ErrorCode error; unsigned long size}
//   12 device_read   Device_ReadParms {Device_Link lid; unsigned long requestSize;
//                    unsigned long io_timeout; unsigned long lock_timeout; Device_Flags flags;
//                    char termChar}
//                    -> Device_ReadResp {Device_ErrorCode error; long reason; opaque data<>}
//   13 device_readstb Device_GenericParms {Device_Link lid; Device_Flags flags;
//                    unsigned long lock_timeout; unsigned long io_timeout}
//                    -> Device_ReadStbResp {Device_ErrorCode error; unsigned char stb}
//   15 device_clear  Device_GenericParms -> Device_Error {Device_ErrorCode error}
//   23 destroy_link  Device_Link -> Device_Error
// Device_Flags: 1 waitlock, 8 end (the last write of a message), 0x80 termchrset (device_read stops
// at termChar). Device_ReadResp reason: 1 REQCNT (requestSize reached), 2 CHR (termChar), 4 END.
// Device_ErrorCode: 0 no error, 4 invalid link identifier, 5 parameter error, 8 operation not
// supported, 9 out of resources, 15 I/O timeout.
// The other procedures of the core program (14 device_trigger, 16 device_remote, 17 device_local,
// 18 device_lock, 19 device_unlock, 20 device_enable_srq, 22 device_docmd, 25 create_intr_chan,
// 26 destroy_intr_chan) answer Device_Error 8 (operation not supported). The abort channel is not
// offered: create_link answers abortPort 0, as the specification allows.
//
// Pure: no heap, no I/O, time passed in. Not thread-safe.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "scpi.h"

namespace rdc {
namespace rpc {

// --- XDR ------------------------------------------------------------------------------------

class XdrReader {
 public:
  XdrReader() = default;
  XdrReader(const uint8_t* data, size_t len) : p_(data), n_(len) {}
  bool u32(uint32_t& out);
  bool i32(int32_t& out);
  // opaque<max>: points into the message (no copy). False when longer than max or cut short.
  bool opaque(const uint8_t*& data, uint32_t& len, uint32_t max);
  bool ok() const { return ok_; }
  size_t remaining() const { return n_ - pos_; }

 private:
  const uint8_t* p_ = nullptr;
  size_t n_ = 0;
  size_t pos_ = 0;
  bool ok_ = true;
};

class XdrWriter {
 public:
  XdrWriter(uint8_t* buf, size_t cap) : b_(buf), cap_(cap) {}
  void u32(uint32_t v);
  void opaque(const uint8_t* data, uint32_t len);
  bool ok() const { return ok_; }
  size_t len() const { return len_; }

 private:
  uint8_t* b_;
  size_t cap_;
  size_t len_ = 0;
  bool ok_ = true;
};

// --- RPC messages ----------------------------------------------------------------------------

constexpr uint32_t kRpcVersion = 2;
constexpr uint32_t kPmapProg = 100000;
constexpr uint32_t kPmapVers = 2;
constexpr uint16_t kPmapPort = 111;
constexpr uint32_t kVxi11CoreProg = 0x0607AF;
constexpr uint32_t kVxi11CoreVers = 1;
constexpr uint32_t kProtoTcp = 6;
constexpr uint32_t kProtoUdp = 17;

enum AcceptStat : uint32_t {
  kSuccess = 0,
  kProgUnavail = 1,
  kProgMismatch = 2,
  kProcUnavail = 3,
  kGarbageArgs = 4,
};

struct CallHeader {
  uint32_t xid = 0;
  uint32_t prog = 0;
  uint32_t vers = 0;
  uint32_t proc = 0;
};

enum class CallParse : uint8_t {
  ok,            // `args` points at the procedure's arguments
  ignore,        // not a call (a reply, or too short to have an xid): no answer
  rpc_mismatch,  // RPC version not 2: answer MSG_DENIED / RPC_MISMATCH
  garbage,       // a call that cannot be read (credentials too long, cut short): GARBAGE_ARGS
};
CallParse parse_call(const uint8_t* msg, size_t len, CallHeader& h, XdrReader& args);

// Writes the start of an accepted reply (xid, REPLY, MSG_ACCEPTED, AUTH_NONE verifier, stat).
void accepted_reply(XdrWriter& w, uint32_t xid, uint32_t stat);
// An accepted reply with PROG_MISMATCH and the supported versions.
void prog_mismatch_reply(XdrWriter& w, uint32_t xid, uint32_t low, uint32_t high);
// MSG_DENIED / RPC_MISMATCH 2..2.
void rpc_mismatch_reply(XdrWriter& w, uint32_t xid);

// --- TCP record marking ----------------------------------------------------------------------

constexpr size_t kMaxRecord = 1024;  // the largest call accepted (a device_write of 512 bytes fits)
constexpr size_t kRecordMarkLen = 4;
// Calls received behind the one being taken are kept in the reader, up to this many bytes beside
// the largest call: while calls wait for room to answer (Vxi11Core::step), everything the client
// sent is here, where the urgent SCPI commands of its device_writes are found. More, and the
// caller closes the connection (it sends calls without reading the answers).
constexpr size_t kRecordKeep = 1024;
constexpr size_t kRecordBuf = kMaxRecord + 2 * kRecordMarkLen + kRecordKeep;

class RecordReader {
 public:
  enum class Result : uint8_t {
    none,     // no complete message yet
    message,  // message()/message_len() hold one (valid until the next call)
    bad,      // longer than kMaxRecord: close the connection
  };
  size_t feed(const uint8_t* data, size_t len);
  Result next();
  const uint8_t* message() const { return msg_.data(); }
  size_t message_len() const { return msg_len_; }
  void clear();

  // The complete messages that wait in the reader (received, not yet taken by next()), without
  // taking them: how many there are; the k-th of them (0: the one next() returns next),
  // reassembled into buf (false: there is no such message, or it does not fit cap); and writing
  // buf[0..len) back into it, len being its length (control bytes refused and a STOP marked by an
  // urgent scan).
  size_t waiting() const;
  bool peek(size_t k, uint8_t* buf, size_t cap, size_t& len) const;
  void poke(size_t k, const uint8_t* buf, size_t len);

 private:
  // Where the waiting message that starts at raw_[start] ends (after its last fragment); false
  // when it is not complete. `first`: the message next() has started (fragments in msg_).
  bool message_end(size_t start, bool first, size_t& end) const;
  // The raw_ offset where the k-th waiting message starts and ends; false when it is not there.
  bool locate(size_t k, size_t& start, size_t& end) const;

  std::array<uint8_t, kRecordBuf> raw_{};
  size_t raw_len_ = 0;
  std::array<uint8_t, kMaxRecord> msg_{};
  size_t msg_len_ = 0;
  bool complete_ = false;
};

// The 4-byte record mark for a whole message of `len` bytes, into out[0..3].
void record_mark(uint32_t len, uint8_t* out);

// --- portmapper --------------------------------------------------------------------------------

// Answers one portmapper call (a UDP datagram, or one TCP record without its mark). `core_port` is
// the VXI-11 core channel's TCP port. Returns the reply's length in out, 0 for no reply.
size_t portmap_handle(const uint8_t* msg, size_t len, uint16_t core_port, uint8_t* out, size_t cap);
// The longest portmapper reply: PROG_MISMATCH, the accepted-reply header (6 words) and the low and
// high version. A TCP caller takes a call only with room for this and its record mark.
constexpr size_t kPmapMaxReply = 8 * 4;

// --- VXI-11 core channel -------------------------------------------------------------------------

constexpr uint32_t kVxiMaxRecvSize = 512;   // create_link's maxRecvSize: data per device_write
constexpr uint32_t kVxiMaxReadSize = 1024;  // device_read answers at most this many bytes
// The longest reply a core-channel call can get: a device_read of kVxiMaxReadSize bytes, after the
// accepted-reply header (xid, REPLY, MSG_ACCEPTED, verifier flavor and length, accept_stat: 6
// words) and Device_ReadResp's error, reason and data length (3 words). Every other reply is at
// most 10 words (create_link). Its record mark comes on top (kRecordMarkLen).
constexpr size_t kVxiMaxReplyLen = 9 * 4 + kVxiMaxReadSize;
constexpr size_t kVxiMaxReply = kVxiMaxReadSize + 64;  // a reply buffer that holds any reply
static_assert(kVxiMaxReplyLen <= kVxiMaxReply, "a reply buffer must hold the longest reply");
constexpr uint32_t kVxiMaxIoTimeoutMs = 60000;

enum VxiError : uint32_t {
  kVxiNoError = 0,
  kVxiInvalidLink = 4,
  kVxiParameterError = 5,
  kVxiNotSupported = 8,
  kVxiOutOfResources = 9,
  kVxiIoTimeout = 15,
};

enum VxiFlag : uint32_t { kVxiWaitLock = 1, kVxiEnd = 8, kVxiTermCharSet = 0x80 };
enum VxiReason : uint32_t { kVxiReqCnt = 1, kVxiChr = 2, kVxiReasonEnd = 4 };

// Which links exist, shared by every core-channel connection: one link at a time.
struct VxiLinks {
  bool in_use = false;
  uint32_t next_lid = 1;
};

// Work space for Vxi11Core::step's scan of the calls that wait (one per task: the caller's).
struct VxiAheadWork {
  std::array<uint8_t, kMaxRecord> msg{};                 // one waiting call, reassembled
  std::array<char, kMaxRecord + kRecordBuf> text{};      // the data of the waiting device_writes
};

// One core-channel TCP connection.
class Vxi11Core {
 public:
  enum class Next : uint8_t {
    reply,  // a call was taken (or the waiting read answered): `len` bytes of reply (0: none)
    none,   // no complete call waits
    held,   // calls (or the waiting read's answer) wait for room (see step)
    bad,    // a message longer than kMaxRecord: close the connection
  };
  // The connection's calls in order, paced by the room the caller has for replies (`room`: free
  // bytes in its output buffer). A call is taken, or the waiting device_read answered, only with
  // room for the longest reply and its record mark (kVxiMaxReplyLen + kRecordMarkLen), so a
  // client that sends many calls at once gets them answered as it reads (instruments.md) and is
  // not mistaken for one that never reads. While calls are held, SYST:STOP, OUTP OFF and *RST in
  // the device_writes waiting in `rec` (all of what the client sent: kRecordKeep) run at once
  // (Session::run_urgent_ahead): STOP never waits for the client to read. The calls themselves
  // still run in order once there is room (STOP is marked where it ran; output off and *RST
  // run again in their place). Call it until it returns none or held, sending each reply.
  Next step(RecordReader& rec, size_t room, int64_t now_ms, uint8_t* out, size_t cap, VxiAheadWork& work,
            size_t& len);

  // The session answers a line whose queries all failed with scpi::kEmptyAnswer (each read gets
  // its own reply); a caller that also uses it for the raw socket sets that back for it.
  Vxi11Core(scpi::Session& session, VxiLinks& links) : session_(session), links_(links) {
    session_.set_empty_answers(true);
  }
  ~Vxi11Core() { release(); }
  Vxi11Core(const Vxi11Core&) = delete;
  Vxi11Core& operator=(const Vxi11Core&) = delete;

  // Handles one call message (a whole record, without its mark). Returns the reply's length in out
  // (without a mark), or 0 when there is no reply now: a device_read waits for its answer
  // (waiting() is then true; call poll()) or the message was not a call. Calls keep being handled
  // while a read waits (RPC replies carry their xid), so a device_write with SYST:STOP is not held
  // behind a read waiting for *OPC?; a second device_read then answers I/O timeout at once.
  size_t handle(const uint8_t* msg, size_t len, int64_t now_ms, uint8_t* out, size_t cap);
  // The waiting device_read's reply once the answer is there (or the query failed, or its
  // io_timeout ran out); 0 while it still waits.
  size_t poll(int64_t now_ms, uint8_t* out, size_t cap);
  bool waiting() const { return read_waiting_; }
  bool has_link() const { return lid_ != 0; }
  // Gives the link up (the connection closes).
  void release();

 private:
  size_t read_reply(uint32_t xid, int64_t now_ms, bool timed_out, uint8_t* out, size_t cap);
  // The urgent SCPI commands of the device_writes for this link that wait in `rec`. Returns how
  // many complete calls wait.
  size_t urgent_ahead(RecordReader& rec, VxiAheadWork& work, int64_t now_ms);
  // The data and flags of a device_write for this link in msg (false: another call).
  bool write_data(const uint8_t* msg, size_t len, const uint8_t*& data, uint32_t& data_len, uint32_t& flags) const;

  scpi::Session& session_;
  VxiLinks& links_;
  uint32_t lid_ = 0;  // 0: no link
  bool read_waiting_ = false;
  uint32_t read_xid_ = 0;
  uint32_t read_size_ = 0;
  uint32_t read_flags_ = 0;
  uint8_t read_term_ = 0;
  int64_t read_deadline_ms_ = 0;
  size_t ahead_done_ = 0;  // waiting calls whose urgent commands already ran (from the front)
  bool front_scanned_ = false;  // step() is handling a call urgent_ahead scanned
};

}  // namespace rpc
}  // namespace rdc
