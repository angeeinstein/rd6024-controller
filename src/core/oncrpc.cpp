#include "oncrpc.h"

#include <cstring>

namespace rdc {
namespace rpc {

namespace {

constexpr uint32_t kCall = 0;
constexpr uint32_t kReply = 1;
constexpr uint32_t kMsgAccepted = 0;
constexpr uint32_t kMsgDenied = 1;
constexpr uint32_t kRpcMismatch = 0;
constexpr uint32_t kAuthNone = 0;
constexpr uint32_t kMaxAuthBody = 400;

constexpr uint32_t kPmapProcNull = 0;
constexpr uint32_t kPmapProcGetport = 3;

// VXI-11 core procedures.
constexpr uint32_t kCreateLink = 10;
constexpr uint32_t kDeviceWrite = 11;
constexpr uint32_t kDeviceRead = 12;
constexpr uint32_t kDeviceReadStb = 13;
constexpr uint32_t kDeviceClear = 15;
constexpr uint32_t kDestroyLink = 23;

bool unsupported_core_proc(uint32_t proc) {
  switch (proc) {
    case 14:  // device_trigger
    case 16:  // device_remote
    case 17:  // device_local
    case 18:  // device_lock
    case 19:  // device_unlock
    case 20:  // device_enable_srq
    case 22:  // device_docmd
    case 25:  // create_intr_chan
    case 26:  // destroy_intr_chan
      return true;
    default:
      return false;
  }
}

uint32_t get32(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | p[3];
}

}  // namespace

// --- XDR ------------------------------------------------------------------------------------

bool XdrReader::u32(uint32_t& out) {
  if (!ok_ || n_ - pos_ < 4) {
    ok_ = false;
    return false;
  }
  out = get32(p_ + pos_);
  pos_ += 4;
  return true;
}

bool XdrReader::i32(int32_t& out) {
  uint32_t v;
  if (!u32(v)) return false;
  out = static_cast<int32_t>(v);
  return true;
}

bool XdrReader::opaque(const uint8_t*& data, uint32_t& len, uint32_t max) {
  uint32_t n;
  if (!u32(n)) return false;
  const size_t padded = (static_cast<size_t>(n) + 3u) & ~static_cast<size_t>(3u);
  if (n > max || n_ - pos_ < padded) {
    ok_ = false;
    return false;
  }
  data = p_ + pos_;
  len = n;
  pos_ += padded;
  return true;
}

void XdrWriter::u32(uint32_t v) {
  if (!ok_ || cap_ - len_ < 4) {
    ok_ = false;
    return;
  }
  b_[len_++] = static_cast<uint8_t>(v >> 24);
  b_[len_++] = static_cast<uint8_t>(v >> 16);
  b_[len_++] = static_cast<uint8_t>(v >> 8);
  b_[len_++] = static_cast<uint8_t>(v);
}

void XdrWriter::opaque(const uint8_t* data, uint32_t len) {
  u32(len);
  const size_t padded = (static_cast<size_t>(len) + 3u) & ~static_cast<size_t>(3u);
  if (!ok_ || cap_ - len_ < padded) {
    ok_ = false;
    return;
  }
  if (len > 0) std::memcpy(b_ + len_, data, len);
  for (size_t k = len; k < padded; ++k) b_[len_ + k] = 0;
  len_ += padded;
}

// --- RPC messages ----------------------------------------------------------------------------

CallParse parse_call(const uint8_t* msg, size_t len, CallHeader& h, XdrReader& args) {
  XdrReader r(msg, len);
  uint32_t type, rpcvers;
  if (!r.u32(h.xid) || !r.u32(type)) return CallParse::ignore;
  if (type != kCall) return CallParse::ignore;
  if (!r.u32(rpcvers)) return CallParse::garbage;
  if (rpcvers != kRpcVersion) return CallParse::rpc_mismatch;
  if (!r.u32(h.prog) || !r.u32(h.vers) || !r.u32(h.proc)) return CallParse::garbage;
  // Credentials and verifier: any flavor is accepted (the interfaces have no login).
  for (int k = 0; k < 2; ++k) {
    uint32_t flavor;
    const uint8_t* body;
    uint32_t body_len;
    if (!r.u32(flavor) || !r.opaque(body, body_len, kMaxAuthBody)) return CallParse::garbage;
  }
  args = r;
  return CallParse::ok;
}

void accepted_reply(XdrWriter& w, uint32_t xid, uint32_t stat) {
  w.u32(xid);
  w.u32(kReply);
  w.u32(kMsgAccepted);
  w.u32(kAuthNone);  // verifier: AUTH_NONE, empty body
  w.u32(0);
  w.u32(stat);
}

void prog_mismatch_reply(XdrWriter& w, uint32_t xid, uint32_t low, uint32_t high) {
  accepted_reply(w, xid, kProgMismatch);
  w.u32(low);
  w.u32(high);
}

void rpc_mismatch_reply(XdrWriter& w, uint32_t xid) {
  w.u32(xid);
  w.u32(kReply);
  w.u32(kMsgDenied);
  w.u32(kRpcMismatch);
  w.u32(kRpcVersion);
  w.u32(kRpcVersion);
}

// --- TCP record marking ----------------------------------------------------------------------

size_t RecordReader::feed(const uint8_t* data, size_t len) {
  const size_t room = raw_.size() - raw_len_;
  const size_t take = len < room ? len : room;
  if (take > 0) {
    std::memcpy(raw_.data() + raw_len_, data, take);
    raw_len_ += take;
  }
  return take;
}

RecordReader::Result RecordReader::next() {
  if (complete_) {
    complete_ = false;
    msg_len_ = 0;
  }
  for (;;) {
    if (raw_len_ < 4) return Result::none;
    const uint32_t mark = get32(raw_.data());
    const bool last = (mark & 0x80000000u) != 0;
    const size_t frag = mark & 0x7FFFFFFFu;
    if (msg_len_ + frag > msg_.size()) return Result::bad;
    if (raw_len_ < 4 + frag) return Result::none;
    if (frag > 0) std::memcpy(msg_.data() + msg_len_, raw_.data() + 4, frag);
    msg_len_ += frag;
    std::memmove(raw_.data(), raw_.data() + 4 + frag, raw_len_ - 4 - frag);
    raw_len_ -= 4 + frag;
    if (last) {
      complete_ = true;
      return Result::message;
    }
  }
}

bool RecordReader::message_end(size_t start, bool first, size_t& end) const {
  size_t total = (first && !complete_) ? msg_len_ : 0;
  size_t pos = start;
  for (;;) {
    if (raw_len_ - pos < kRecordMarkLen) return false;
    const uint32_t mark = get32(raw_.data() + pos);
    const size_t frag = mark & 0x7FFFFFFFu;
    if (total + frag > kMaxRecord || raw_len_ - pos - kRecordMarkLen < frag) return false;
    total += frag;
    pos += kRecordMarkLen + frag;
    if ((mark & 0x80000000u) != 0) {
      end = pos;
      return true;
    }
  }
}

bool RecordReader::locate(size_t k, size_t& start, size_t& end) const {
  start = 0;
  for (size_t idx = 0;; ++idx) {
    if (!message_end(start, idx == 0, end)) return false;
    if (idx == k) return true;
    start = end;
  }
}

size_t RecordReader::waiting() const {
  size_t n = 0;
  size_t start = 0, end = 0;
  while (message_end(start, n == 0, end)) {
    ++n;
    start = end;
  }
  return n;
}

bool RecordReader::peek(size_t k, uint8_t* buf, size_t cap, size_t& len) const {
  size_t start, end;
  if (!locate(k, start, end)) return false;
  len = 0;
  if (k == 0 && !complete_ && msg_len_ > 0) {
    if (msg_len_ > cap) return false;
    std::memcpy(buf, msg_.data(), msg_len_);
    len = msg_len_;
  }
  for (size_t pos = start; pos < end;) {
    const size_t frag = get32(raw_.data() + pos) & 0x7FFFFFFFu;
    if (frag > cap - len) return false;
    if (frag > 0) std::memcpy(buf + len, raw_.data() + pos + kRecordMarkLen, frag);
    len += frag;
    pos += kRecordMarkLen + frag;
  }
  return true;
}

void RecordReader::poke(size_t k, const uint8_t* buf, size_t len) {
  size_t start, end;
  if (!locate(k, start, end)) return;
  size_t off = 0;
  if (k == 0 && !complete_ && msg_len_ > 0) {
    const size_t n = msg_len_ < len ? msg_len_ : len;
    std::memcpy(msg_.data(), buf, n);
    off = n;
  }
  for (size_t pos = start; pos < end && off < len;) {
    const size_t frag = get32(raw_.data() + pos) & 0x7FFFFFFFu;
    const size_t n = frag < len - off ? frag : len - off;
    if (n > 0) std::memcpy(raw_.data() + pos + kRecordMarkLen, buf + off, n);
    off += n;
    pos += kRecordMarkLen + frag;
  }
}

void RecordReader::clear() {
  raw_len_ = 0;
  msg_len_ = 0;
  complete_ = false;
}

void record_mark(uint32_t len, uint8_t* out) {
  const uint32_t m = 0x80000000u | (len & 0x7FFFFFFFu);
  out[0] = static_cast<uint8_t>(m >> 24);
  out[1] = static_cast<uint8_t>(m >> 16);
  out[2] = static_cast<uint8_t>(m >> 8);
  out[3] = static_cast<uint8_t>(m);
}

// --- portmapper --------------------------------------------------------------------------------

size_t portmap_handle(const uint8_t* msg, size_t len, uint16_t core_port, uint8_t* out, size_t cap) {
  CallHeader h;
  XdrReader args;
  XdrWriter w(out, cap);
  switch (parse_call(msg, len, h, args)) {
    case CallParse::ignore: return 0;
    case CallParse::rpc_mismatch:
      rpc_mismatch_reply(w, h.xid);
      return w.ok() ? w.len() : 0;
    case CallParse::garbage:
      accepted_reply(w, h.xid, kGarbageArgs);
      return w.ok() ? w.len() : 0;
    case CallParse::ok: break;
  }
  if (h.prog != kPmapProg) {
    accepted_reply(w, h.xid, kProgUnavail);
  } else if (h.vers != kPmapVers) {
    prog_mismatch_reply(w, h.xid, kPmapVers, kPmapVers);
  } else if (h.proc == kPmapProcNull) {
    accepted_reply(w, h.xid, kSuccess);
  } else if (h.proc == kPmapProcGetport) {
    // mapping: prog, vers, prot, port (the port is ignored in a GETPORT).
    uint32_t prog, vers, prot, port;
    if (!args.u32(prog) || !args.u32(vers) || !args.u32(prot) || !args.u32(port)) {
      accepted_reply(w, h.xid, kGarbageArgs);
    } else {
      uint32_t answer = 0;
      if (prog == kVxi11CoreProg && vers == kVxi11CoreVers && prot == kProtoTcp) {
        answer = core_port;
      } else if (prog == kPmapProg && vers == kPmapVers && (prot == kProtoTcp || prot == kProtoUdp)) {
        answer = kPmapPort;
      }
      accepted_reply(w, h.xid, kSuccess);
      w.u32(answer);
    }
  } else {
    accepted_reply(w, h.xid, kProcUnavail);  // SET, UNSET, DUMP, CALLIT: not over the network
  }
  return w.ok() ? w.len() : 0;
}

// --- VXI-11 core channel -------------------------------------------------------------------------

void Vxi11Core::release() {
  if (lid_ != 0) {
    links_.in_use = false;
    lid_ = 0;
  }
  read_waiting_ = false;
}

size_t Vxi11Core::handle(const uint8_t* msg, size_t len, int64_t now_ms, uint8_t* out, size_t cap) {
  CallHeader h;
  XdrReader a;
  XdrWriter w(out, cap);
  switch (parse_call(msg, len, h, a)) {
    case CallParse::ignore: return 0;
    case CallParse::rpc_mismatch:
      rpc_mismatch_reply(w, h.xid);
      return w.ok() ? w.len() : 0;
    case CallParse::garbage:
      accepted_reply(w, h.xid, kGarbageArgs);
      return w.ok() ? w.len() : 0;
    case CallParse::ok: break;
  }
  if (h.prog != kVxi11CoreProg) {
    accepted_reply(w, h.xid, kProgUnavail);
    return w.ok() ? w.len() : 0;
  }
  if (h.vers != kVxi11CoreVers) {
    prog_mismatch_reply(w, h.xid, kVxi11CoreVers, kVxi11CoreVers);
    return w.ok() ? w.len() : 0;
  }
  // An answer of Device_Error only.
  auto device_error = [&](uint32_t err) {
    accepted_reply(w, h.xid, kSuccess);
    w.u32(err);
    return w.ok() ? w.len() : 0;
  };

  switch (h.proc) {
    case kCreateLink: {
      int32_t client_id;
      uint32_t lock_device, lock_timeout;
      const uint8_t* device;
      uint32_t device_len;
      if (!a.i32(client_id) || !a.u32(lock_device) || !a.u32(lock_timeout) || !a.opaque(device, device_len, 64)) {
        accepted_reply(w, h.xid, kGarbageArgs);
        return w.ok() ? w.len() : 0;
      }
      accepted_reply(w, h.xid, kSuccess);
      if (lid_ != 0 || links_.in_use) {
        // One link at a time (instruments.md).
        w.u32(kVxiOutOfResources);
        w.u32(0);  // lid
        w.u32(0);  // abortPort
        w.u32(0);  // maxRecvSize
      } else {
        links_.in_use = true;
        lid_ = links_.next_lid++;
        if (links_.next_lid == 0) links_.next_lid = 1;
        session_.reset();
        w.u32(kVxiNoError);
        w.u32(lid_);
        w.u32(0);  // abortPort: no abort channel
        w.u32(kVxiMaxRecvSize);
      }
      return w.ok() ? w.len() : 0;
    }
    case kDeviceWrite: {
      uint32_t lid, io_timeout, lock_timeout, flags;
      const uint8_t* data;
      uint32_t data_len;
      if (!a.u32(lid) || !a.u32(io_timeout) || !a.u32(lock_timeout) || !a.u32(flags) ||
          !a.opaque(data, data_len, kMaxRecord)) {
        accepted_reply(w, h.xid, kGarbageArgs);
        return w.ok() ? w.len() : 0;
      }
      accepted_reply(w, h.xid, kSuccess);
      if (lid_ == 0 || lid != lid_) {
        w.u32(kVxiInvalidLink);
        w.u32(0);
        return w.ok() ? w.len() : 0;
      }
      // As the client sent it (control bytes refused), unless urgent_ahead refused them already
      // and may have marked a STOP that ran (scpi.h, kStopRan).
      const char* text = reinterpret_cast<const char*>(data);
      const size_t taken = front_scanned_ ? session_.feed_checked(text, data_len) : session_.feed(text, data_len);
      if (taken == data_len && (flags & kVxiEnd) != 0) session_.end_of_message();
      session_.process(now_ms);
      w.u32(kVxiNoError);
      w.u32(static_cast<uint32_t>(taken));
      return w.ok() ? w.len() : 0;
    }
    case kDeviceRead: {
      uint32_t lid, request_size, io_timeout, lock_timeout, flags, term;
      if (!a.u32(lid) || !a.u32(request_size) || !a.u32(io_timeout) || !a.u32(lock_timeout) || !a.u32(flags) ||
          !a.u32(term)) {
        accepted_reply(w, h.xid, kGarbageArgs);
        return w.ok() ? w.len() : 0;
      }
      if (lid_ == 0 || lid != lid_ || read_waiting_) {
        // A second read while one waits: one at a time (it answers I/O timeout at once).
        accepted_reply(w, h.xid, kSuccess);
        w.u32(read_waiting_ && lid_ != 0 && lid == lid_ ? kVxiIoTimeout : kVxiInvalidLink);
        w.u32(0);  // reason
        w.opaque(nullptr, 0);
        return w.ok() ? w.len() : 0;
      }
      read_xid_ = h.xid;
      read_size_ = request_size == 0 ? 1 : (request_size > kVxiMaxReadSize ? kVxiMaxReadSize : request_size);
      read_flags_ = flags;
      read_term_ = static_cast<uint8_t>(term & 0xFF);
      const uint32_t t = io_timeout > kVxiMaxIoTimeoutMs ? kVxiMaxIoTimeoutMs : io_timeout;
      read_deadline_ms_ = now_ms + static_cast<int64_t>(t);
      read_waiting_ = true;
      session_.process(now_ms);
      return read_reply(read_xid_, now_ms, false, out, cap);
    }
    case kDeviceReadStb:
    case kDeviceClear: {
      uint32_t lid, flags, lock_timeout, io_timeout;  // Device_GenericParms, in this order
      if (!a.u32(lid) || !a.u32(flags) || !a.u32(lock_timeout) || !a.u32(io_timeout)) {
        accepted_reply(w, h.xid, kGarbageArgs);
        return w.ok() ? w.len() : 0;
      }
      accepted_reply(w, h.xid, kSuccess);
      if (lid_ == 0 || lid != lid_) {
        w.u32(kVxiInvalidLink);
        if (h.proc == kDeviceReadStb) w.u32(0);
        return w.ok() ? w.len() : 0;
      }
      w.u32(kVxiNoError);
      if (h.proc == kDeviceReadStb) {
        w.u32(session_.status_byte());
      } else {
        session_.device_clear();  // a read that waits stays; it answers at its timeout
      }
      return w.ok() ? w.len() : 0;
    }
    case kDestroyLink: {
      uint32_t lid;
      if (!a.u32(lid)) {
        accepted_reply(w, h.xid, kGarbageArgs);
        return w.ok() ? w.len() : 0;
      }
      if (lid_ == 0 || lid != lid_) return device_error(kVxiInvalidLink);
      release();
      return device_error(kVxiNoError);
    }
    default:
      if (unsupported_core_proc(h.proc)) return device_error(kVxiNotSupported);
      accepted_reply(w, h.xid, kProcUnavail);
      return w.ok() ? w.len() : 0;
  }
}

Vxi11Core::Next Vxi11Core::step(RecordReader& rec, size_t room, int64_t now_ms, uint8_t* out, size_t cap,
                                VxiAheadWork& work, size_t& len) {
  len = 0;
  if (room < kVxiMaxReplyLen + kRecordMarkLen) {
    return urgent_ahead(rec, work, now_ms) > 0 || read_waiting_ ? Next::held : Next::none;
  }
  if (read_waiting_) {
    len = poll(now_ms, out, cap);
    if (len > 0) return Next::reply;
  }
  switch (rec.next()) {
    case RecordReader::Result::bad: return Next::bad;
    case RecordReader::Result::none: return Next::none;
    case RecordReader::Result::message: break;
  }
  // The front call was scanned (its control bytes refused, maybe a STOP marked): it leaves the
  // waiting ones, and its data goes into the session as it is now.
  front_scanned_ = ahead_done_ > 0;
  if (front_scanned_) --ahead_done_;
  len = handle(rec.message(), rec.message_len(), now_ms, out, cap);
  front_scanned_ = false;
  return Next::reply;
}

bool Vxi11Core::write_data(const uint8_t* msg, size_t len, const uint8_t*& data, uint32_t& data_len,
                           uint32_t& flags) const {
  CallHeader h;
  XdrReader a;
  if (parse_call(msg, len, h, a) != CallParse::ok) return false;
  if (h.prog != kVxi11CoreProg || h.vers != kVxi11CoreVers || h.proc != kDeviceWrite) return false;
  uint32_t lid, io_timeout, lock_timeout;
  if (!a.u32(lid) || !a.u32(io_timeout) || !a.u32(lock_timeout) || !a.u32(flags) ||
      !a.opaque(data, data_len, kMaxRecord)) {
    return false;
  }
  return lid_ != 0 && lid == lid_;
}

size_t Vxi11Core::urgent_ahead(RecordReader& rec, VxiAheadWork& work, int64_t now_ms) {
  const size_t count = rec.waiting();
  if (count <= ahead_done_ || lid_ == 0) {
    if (count < ahead_done_) ahead_done_ = count;  // cannot happen: only step() takes calls
    return count;
  }
  // The data of the waiting device_writes as the session will get it, in order: each write's
  // data, and a '\n' where the END flag ends a line that its data did not end (end_of_message()).
  // It continues the input's last line. `from`: where the writes not scanned before start.
  char* text = work.text.data();
  const size_t cap = work.text.size();
  const bool open_at_start = session_.input_open_line();
  size_t text_len = 0;
  size_t from = 0;
  bool open = open_at_start;
  for (size_t k = 0; k < count; ++k) {
    if (k == ahead_done_) from = text_len;
    size_t mlen = 0;
    const uint8_t* data;
    uint32_t data_len, flags;
    if (!rec.peek(k, work.msg.data(), work.msg.size(), mlen) ||
        !write_data(work.msg.data(), mlen, data, data_len, flags)) {
      continue;
    }
    if (data_len + 1 > cap - text_len) break;  // cannot happen: the reader holds less
    std::memcpy(text + text_len, data, data_len);
    // A call seen for the first time: its control bytes refused (written back below), so a
    // client's 0x01 is never taken for the mark of a STOP that ran. Calls scanned before were
    // refused then and may carry such marks.
    if (k >= ahead_done_) scpi::refuse_control_bytes(text + text_len, data_len);
    text_len += data_len;
    if (data_len > 0) open = data[data_len - 1] != '\n';
    if ((flags & kVxiEnd) != 0 && open) {
      text[text_len++] = '\n';
      open = false;
    }
  }
  session_.run_urgent_ahead(text, text_len, from, now_ms);
  ahead_done_ = count;
  // The refused control bytes and the marks of the STOPs that ran (scpi.h, kStopRan) are in
  // `text`: the same in the waiting calls, so a STOP runs once. The same walk as above (neither
  // changes a length, a flag or a '\n').
  size_t pos = 0;
  open = open_at_start;
  for (size_t k = 0; k < count; ++k) {
    size_t mlen = 0;
    const uint8_t* data;
    uint32_t data_len, flags;
    if (!rec.peek(k, work.msg.data(), work.msg.size(), mlen) ||
        !write_data(work.msg.data(), mlen, data, data_len, flags)) {
      continue;
    }
    if (data_len + 1 > cap - pos) break;
    uint8_t* d = work.msg.data() + (data - work.msg.data());
    if (data_len > 0) open = d[data_len - 1] != '\n';
    if (std::memcmp(d, text + pos, data_len) != 0) {
      std::memcpy(d, text + pos, data_len);
      rec.poke(k, work.msg.data(), mlen);
    }
    pos += data_len;
    if ((flags & kVxiEnd) != 0 && open) {
      ++pos;
      open = false;
    }
  }
  return count;
}

size_t Vxi11Core::poll(int64_t now_ms, uint8_t* out, size_t cap) {
  if (!read_waiting_) return 0;
  return read_reply(read_xid_, now_ms, now_ms >= read_deadline_ms_, out, cap);
}

size_t Vxi11Core::read_reply(uint32_t xid, int64_t now_ms, bool timed_out, uint8_t* out, size_t cap) {
  (void)now_ms;
  XdrWriter w(out, cap);
  const size_t avail = session_.output_len();
  if (avail > 0 && session_.output()[0] == scpi::kEmptyAnswer) {
    // A line whose queries all failed: an empty answer (instruments.md), the error is in the queue.
    session_.consume(1);
    accepted_reply(w, xid, kSuccess);
    w.u32(kVxiNoError);
    w.u32(kVxiReasonEnd);
    w.opaque(nullptr, 0);
    read_waiting_ = false;
    return w.ok() ? w.len() : 0;
  }
  if (avail > 0) {
    // One answer line at a time: up to and with its '\n' (the message end, END), or requestSize
    // bytes (REQCNT), or the termChar (CHR) when the client asked for it. Never past an empty
    // answer's mark: that is the next read's.
    const char* o = session_.output();
    size_t n = 0;
    uint32_t reason = 0;
    while (n < avail && n < read_size_) {
      if (o[n] == scpi::kEmptyAnswer) {
        reason = kVxiReasonEnd;
        break;
      }
      const char c = o[n++];
      if ((read_flags_ & kVxiTermCharSet) != 0 && static_cast<uint8_t>(c) == read_term_) reason |= kVxiChr;
      if (c == '\n') reason |= kVxiReasonEnd;
      if (reason != 0) break;
    }
    if (reason == 0 && n == read_size_) reason = kVxiReqCnt;
    if (reason == 0 && n == avail && session_.output_line_open()) {
      // The answers of a line that is still running (a query on it waits for room, or a *OPC?
      // waits): wait for the rest, unless the output holds the line. Then these bytes go out
      // without END, so the line can go on; the client reads again until END.
      if (!session_.output_held()) {
        if (!timed_out) return 0;
        accepted_reply(w, xid, kSuccess);
        w.u32(kVxiIoTimeout);
        w.u32(0);
        w.opaque(nullptr, 0);
        read_waiting_ = false;
        return w.ok() ? w.len() : 0;
      }
    } else if (reason == 0) {
      reason = n == avail ? kVxiReasonEnd : kVxiReqCnt;
    }
    accepted_reply(w, xid, kSuccess);
    w.u32(kVxiNoError);
    w.u32(reason);
    w.opaque(reinterpret_cast<const uint8_t*>(o), static_cast<uint32_t>(n));
    if (!w.ok()) return 0;
    session_.consume(n);
    read_waiting_ = false;
    return w.len();
  }
  if (!timed_out) return 0;
  accepted_reply(w, xid, kSuccess);
  w.u32(kVxiIoTimeout);
  w.u32(0);
  w.opaque(nullptr, 0);
  read_waiting_ = false;
  return w.ok() ? w.len() : 0;
}

}  // namespace rpc
}  // namespace rdc
