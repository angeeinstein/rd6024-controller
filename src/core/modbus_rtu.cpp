#include "modbus_rtu.h"

namespace rdc {
namespace modbus {

const char* result_name(Result r) {
  switch (r) {
    case Result::ok: return "ok";
    case Result::timeout: return "timeout";
    case Result::crc: return "crc";
    case Result::exception: return "exception";
    case Result::frame: return "frame";
    case Result::refused: return "refused";
  }
  return "unknown";
}

const char* exception_name(uint8_t code) {
  switch (code) {
    case 1: return "illegal function";
    case 2: return "illegal data address";
    case 3: return "illegal data value";
    case 4: return "device failure";
    default: return "unknown";
  }
}

uint16_t crc16(const uint8_t* data, size_t len) {
  uint16_t crc = 0xFFFF;
  for (size_t n = 0; n < len; ++n) {
    crc ^= data[n];
    for (int bit = 0; bit < 8; ++bit) {
      crc = (crc & 1u) ? static_cast<uint16_t>((crc >> 1) ^ 0xA001u) : static_cast<uint16_t>(crc >> 1);
    }
  }
  return crc;
}

bool crc_ok(const uint8_t* frame, size_t len) {
  if (len < 4) return false;
  const uint16_t expected = crc16(frame, len - 2);
  const uint16_t got = static_cast<uint16_t>(frame[len - 2] | (frame[len - 1] << 8));
  return expected == got;
}

void Frame::push(uint8_t b) {
  if (len < bytes.size()) bytes[len++] = b;
}

void Frame::push_u16(uint16_t v) {
  push(static_cast<uint8_t>(v >> 8));
  push(static_cast<uint8_t>(v & 0xFF));
}

void Frame::append_crc() {
  const uint16_t crc = crc16(bytes.data(), len);
  push(static_cast<uint8_t>(crc & 0xFF));  // low byte first: the one place Modbus is little-endian
  push(static_cast<uint8_t>(crc >> 8));
}

Frame build_read(uint8_t address, uint16_t start, uint16_t count) {
  Frame f;
  if (count == 0 || count > kMaxReadCount) return f;
  f.push(address);
  f.push(kReadHolding);
  f.push_u16(start);
  f.push_u16(count);
  f.append_crc();
  return f;
}

Frame build_write_single(uint8_t address, uint16_t reg, uint16_t value) {
  Frame f;
  f.push(address);
  f.push(kWriteSingle);
  f.push_u16(reg);
  f.push_u16(value);
  f.append_crc();
  return f;
}

Frame build_write_multiple(uint8_t address, uint16_t start, const uint16_t* values, size_t count) {
  Frame f;
  if (count == 0 || count > kMaxWriteCount || values == nullptr) return f;
  f.push(address);
  f.push(kWriteMultiple);
  f.push_u16(start);
  f.push_u16(static_cast<uint16_t>(count));
  f.push(static_cast<uint8_t>(2 * count));
  for (size_t k = 0; k < count; ++k) f.push_u16(values[k]);
  f.append_crc();
  return f;
}

size_t request_length(const uint8_t* buf, size_t len) {
  if (len < 2) return 0;
  size_t n = 8;
  if (buf[1] == kWriteMultiple) {
    if (len < 7) return 0;
    n = 9 + static_cast<size_t>(buf[6]);
  }
  return len >= n ? n : 0;
}

// ------------------------------------------------------------------------------------------
// ResponseParser
// ------------------------------------------------------------------------------------------

bool ResponseParser::begin(const uint8_t* request, size_t len) {
  len_ = 0;
  expected_ = 0;
  done_ = false;
  result_ = Result::timeout;
  exception_code_ = 0;
  register_count_ = 0;
  count_ = 0;
  if (request == nullptr || len < 8) {
    finish(Result::frame);
    return false;
  }
  for (size_t k = 0; k < request_head_.size(); ++k) request_head_[k] = request[k];
  address_ = request[0];
  function_ = request[1];
  if (function_ == kReadHolding || function_ == kWriteMultiple) {
    count_ = get_u16(&request[4]);
  } else if (function_ != kWriteSingle) {
    finish(Result::frame);
    return false;
  }
  return true;
}

void ResponseParser::finish(Result r) {
  done_ = true;
  result_ = r;
}

size_t ResponseParser::bytes_wanted() const {
  if (done_) return 0;
  if (expected_ != 0) return expected_ - len_;
  if (len_ < 2) return 2 - len_;
  return 1;  // a read answer: the byte count comes next
}

bool ResponseParser::feed(uint8_t byte) {
  if (done_) return true;
  buf_[len_++] = byte;
  if (len_ == 2) {
    const uint8_t fn = buf_[1];
    if (fn & 0x80) {
      expected_ = 5;  // address, function | 0x80, exception code, CRC
    } else if (fn == kWriteSingle || fn == kWriteMultiple) {
      expected_ = 8;  // echo of address, function, register/start, value/count, CRC
    } else if (fn != kReadHolding) {
      finish(Result::frame);  // a function we never ask for: not an answer to us
      return true;
    }
  } else if (len_ == 3 && expected_ == 0) {
    const size_t byte_count = buf_[2];
    if (byte_count > 2 * kMaxReadCount) {
      finish(Result::frame);  // cannot be a valid read answer, and would not fit the buffer
      return true;
    }
    expected_ = 3 + byte_count + 2;
  }
  check_complete();
  return done_;
}

size_t ResponseParser::feed(const uint8_t* data, size_t len) {
  size_t used = 0;
  while (used < len && !done_) feed(data[used++]);
  return used;
}

void ResponseParser::check_complete() {
  if (expected_ == 0 || len_ < expected_) return;
  if (!crc_ok(buf_.data(), len_)) {
    finish(Result::crc);
    return;
  }
  const uint8_t fn = buf_[1];
  if (buf_[0] != address_ || (fn & 0x7F) != function_) {
    finish(Result::frame);  // an answer from another device or to another request
    return;
  }
  if (fn & 0x80) {
    exception_code_ = buf_[2];
    finish(Result::exception);
    return;
  }
  if (fn == kReadHolding) {
    if (buf_[2] != 2 * count_) {
      finish(Result::frame);
      return;
    }
    register_count_ = count_;
    finish(Result::ok);
    return;
  }
  if (fn == kWriteSingle) {
    // The device echoes the request: address, function, register, value.
    for (size_t k = 0; k < 6; ++k) {
      if (buf_[k] != request_head_[k]) {
        finish(Result::frame);
        return;
      }
    }
    finish(Result::ok);
    return;
  }
  // Write multiple: the answer repeats start and count.
  if (get_u16(&buf_[2]) != get_u16(&request_head_[2]) || get_u16(&buf_[4]) != count_) {
    finish(Result::frame);
    return;
  }
  finish(Result::ok);
}

}  // namespace modbus
}  // namespace rdc
