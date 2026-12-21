#include "lfs_layout.h"

namespace rdc {
namespace lfs {

namespace {

uint64_t popc(uint64_t a) {
  uint64_t n = 0;
  for (; a != 0; a &= a - 1) ++n;
  return n;
}

uint64_t ctz(uint64_t a) {  // a > 0
  uint64_t n = 0;
  for (; (a & 1) == 0; a >>= 1) ++n;
  return n;
}

}  // namespace

uint64_t ctz_index(uint64_t* off, uint32_t block_size) {
  const uint64_t size = *off;
  const uint64_t b = static_cast<uint64_t>(block_size) - 2 * 4;
  uint64_t i = size / b;
  if (i == 0) return 0;
  i = (size - 4 * (popc(i - 1) + 2)) / b;
  *off = size - b * i - 4 * popc(i);
  return i;
}

uint64_t block_start(uint64_t i, uint32_t block_size) {
  if (i == 0) return 0;
  return static_cast<uint64_t>(block_size) * i - 8 * (i - 1) + 4 * popc(i - 1);
}

uint64_t next_block_start(uint64_t size, uint32_t block_size) {
  if (size == 0) return 0;
  uint64_t off = size;
  const uint64_t i = ctz_index(&off, block_size);
  // Block i's data begins after its pointers (none in block 0).
  const uint64_t data_begin = i == 0 ? 0 : 4 * (ctz(i) + 1);
  if (off == data_begin) return size;
  return size + (static_cast<uint64_t>(block_size) - off);
}

}  // namespace lfs
}  // namespace rdc
