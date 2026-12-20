// CRC-32 (IEEE 802.3, the one of zlib, PNG and Ethernet: reflected polynomial 0xEDB88320, initial
// value and final XOR 0xFFFFFFFF). The firmware uses it as a saved program's "revision": the CRC of
// the stored file's bytes, so a start can refuse a program changed since its check.
//
// Pure: no heap, no I/O.
#pragma once

#include <cstddef>
#include <cstdint>

namespace rdc {

// The CRC of data[0..len). To continue over several pieces, pass the previous result as `crc`.
uint32_t crc32(const void* data, size_t len, uint32_t crc = 0);

// As 8 lowercase hex digits ("cbf43926") into out (at least 9 bytes).
void crc32_hex(uint32_t crc, char* out, size_t size);

}  // namespace rdc
