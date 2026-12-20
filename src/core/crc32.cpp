#include "crc32.h"

namespace rdc {

uint32_t crc32(const void* data, size_t len, uint32_t crc) {
  const uint8_t* p = static_cast<const uint8_t*>(data);
  crc = ~crc;
  for (size_t k = 0; k < len; ++k) {
    crc ^= p[k];
    for (int b = 0; b < 8; ++b) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
  }
  return ~crc;
}

void crc32_hex(uint32_t crc, char* out, size_t size) {
  static const char kHex[] = "0123456789abcdef";
  if (out == nullptr || size == 0) return;
  size_t n = 0;
  for (int shift = 28; shift >= 0 && n + 1 < size; shift -= 4) out[n++] = kHex[(crc >> shift) & 0xFu];
  out[n] = '\0';
}

}  // namespace rdc
