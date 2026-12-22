// Builds a plain English sentence in a fixed buffer: text, numbers (format_number, no float
// printf) and durations, cut off at the end of the buffer (at a UTF-8 character boundary).
// Used by the charger and the profile validation.
#pragma once

#include <cstddef>
#include <cstdint>

#include "guard.h"  // format_number

namespace rdc {

class TextBuf {
 public:
  TextBuf(char* buf, size_t size) : buf_(buf), size_(size) {
    if (size_ > 0) buf_[0] = '\0';
  }

  TextBuf& s(const char* text) {
    if (text == nullptr) return *this;
    while (*text && len_ + 1 < size_) buf_[len_++] = *text++;
    if (*text) cut_utf8();
    terminate();
    return *this;
  }

  // A number with up to 3 decimals, trailing zeros dropped ("12.0", "0.05").
  TextBuf& n(float value) {
    if (len_ + 1 < size_) len_ += format_number(value, buf_ + len_, size_ - len_);
    terminate();
    return *this;
  }

  // A number rounded to `decimals` (0..3) and printed with exactly that many ("16.80").
  TextBuf& f(float value, int decimals) {
    if (decimals < 0) decimals = 0;
    if (decimals > 3) decimals = 3;
    long long scale = 1;
    for (int d = 0; d < decimals; ++d) scale *= 10;
    const double x = static_cast<double>(value) * static_cast<double>(scale);
    if (!(x > -9e15 && x < 9e15)) return n(value);  // not finite or huge: as format_number
    long long r = static_cast<long long>(x < 0 ? x - 0.5 : x + 0.5);
    if (r < 0) {
      s("-");
      r = -r;
    }
    i(r / scale);
    if (decimals > 0) {
      s(".");
      long long frac = r % scale;
      for (long long d = scale / 10; d > 0; d /= 10) {
        const char digit[2] = {static_cast<char>('0' + (frac / d) % 10), '\0'};
        s(digit);
      }
    }
    return *this;
  }

  TextBuf& i(long long value) {
    char tmp[24];
    size_t k = 0;
    bool neg = value < 0;
    unsigned long long v = neg ? static_cast<unsigned long long>(-(value + 1)) + 1u
                               : static_cast<unsigned long long>(value);
    do {
      tmp[k++] = static_cast<char>('0' + v % 10);
      v /= 10;
    } while (v && k < sizeof tmp);
    if (neg && len_ + 1 < size_) buf_[len_++] = '-';
    while (k > 0 && len_ + 1 < size_) buf_[len_++] = tmp[--k];
    terminate();
    return *this;
  }

  // A duration: "0.5 s", "45 s", "12 min", "2 h 05 min". Below 10 s with tenths, so a 0.5 s hold
  // does not read as "1 s".
  TextBuf& dur_ms(int64_t ms) {
    if (ms < 0) ms = 0;
    if (ms < 9950 && (ms + 50) / 100 % 10 != 0) {
      const long long tenths = static_cast<long long>((ms + 50) / 100);
      return i(tenths / 10).s(".").i(tenths % 10).s(" s");
    }
    if (ms > 1000000000000000LL) ms = 1000000000000000LL;  // 31700 years: no overflow below
    const long long sec = static_cast<long long>((ms + 500) / 1000);
    if (sec < 120) return i(sec).s(" s");
    const long long min = (sec + 30) / 60;
    if (min < 120) return i(min).s(" min");
    i(min / 60).s(" h ");
    if (min % 60 < 10) s("0");
    return i(min % 60).s(" min");
  }

  size_t length() const { return len_; }
  const char* c_str() const { return buf_; }

 private:
  void terminate() {
    if (size_ > 0) buf_[len_ < size_ ? len_ : size_ - 1] = '\0';
  }
  // Do not leave half a UTF-8 character at the end.
  void cut_utf8() {
    while (len_ > 0 && (static_cast<unsigned char>(buf_[len_ - 1]) & 0xC0) == 0x80) --len_;
    if (len_ > 0 && (static_cast<unsigned char>(buf_[len_ - 1]) & 0x80)) --len_;
  }

  char* buf_;
  size_t size_;
  size_t len_ = 0;
};

}  // namespace rdc
