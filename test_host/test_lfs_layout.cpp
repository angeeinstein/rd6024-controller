// LittleFS's block boundaries in a file (lfs_layout.h), against values worked out by hand from the
// CTZ layout: block 0 holds 4,096 data bytes, block i > 0 holds 4,096 - 4 (ctz(i) + 1).
//
//   block i:      1      2      3      4      5      6      7      8      9
//   holds:     4,092  4,088  4,092  4,084  4,092  4,088  4,092  4,080  4,092
//   begins at: 4,096  8,188 12,276 16,368 20,452 24,544 28,632 32,724 36,804
#include "lfs_layout.h"
#include "testing.h"

using namespace rdc::lfs;

namespace {
constexpr uint32_t kB = 4096;
const uint64_t kStarts[] = {0, 4096, 8188, 12276, 16368, 20452, 24544, 28632, 32724, 36804};
}  // namespace

TEST(block_starts_by_hand) {
  for (uint64_t i = 0; i < 10; ++i) CHECK_EQ(block_start(i, kB), kStarts[i]);
  // Block 16 has ctz 4: 5 pointers. Blocks 1..15 hold 15 x 4,096 - 4 x (15 + 11) = 61,336 bytes
  // (the ctz of 1..15 sum to 11), so block 16 begins at 4,096 + 61,336 = 65,432.
  CHECK_EQ(block_start(16, kB), 65432u);
}

TEST(ctz_index_matches_littlefs) {
  uint64_t off = 4095;  // the last byte of block 0
  CHECK_EQ(ctz_index(&off, kB), 0u);
  CHECK_EQ(off, 4095u);
  off = 4096;  // the first data byte of block 1, after its one pointer
  CHECK_EQ(ctz_index(&off, kB), 1u);
  CHECK_EQ(off, 4u);
  off = 8187;  // the last byte of block 1
  CHECK_EQ(ctz_index(&off, kB), 1u);
  CHECK_EQ(off, 4095u);
  off = 8188;  // block 2 has two pointers
  CHECK_EQ(ctz_index(&off, kB), 2u);
  CHECK_EQ(off, 8u);
  off = 16368;  // block 4: three pointers
  CHECK_EQ(ctz_index(&off, kB), 4u);
  CHECK_EQ(off, 12u);
  off = 65432;  // block 16: five pointers
  CHECK_EQ(ctz_index(&off, kB), 16u);
  CHECK_EQ(off, 20u);
}

TEST(next_block_start_at_and_after) {
  CHECK_EQ(next_block_start(0, kB), 0u);
  CHECK_EQ(next_block_start(1, kB), 4096u);
  CHECK_EQ(next_block_start(512, kB), 4096u);  // a part file's header
  CHECK_EQ(next_block_start(4096, kB), 4096u);
  CHECK_EQ(next_block_start(4097, kB), 8188u);
  CHECK_EQ(next_block_start(8192, kB), 12276u);  // a 4 KB multiple is inside block 2
  CHECK_EQ(next_block_start(12276, kB), 12276u);
  CHECK_EQ(next_block_start(12277, kB), 16368u);
  CHECK_EQ(next_block_start(16384, kB), 20452u);
  CHECK_EQ(next_block_start(32724, kB), 32724u);
  // Every boundary up to 4,000 blocks (16 MB) against the running sum of what the blocks hold.
  uint64_t start = 0;
  for (uint64_t i = 0; i < 4000; ++i) {
    CHECK_EQ(block_start(i, kB), start);
    CHECK_EQ(next_block_start(start, kB), start);
    if (i > 0) CHECK_EQ(next_block_start(start - 1, kB), start);
    uint64_t holds = kB;  // block 0
    if (i > 0) {
      uint64_t c = 0;
      for (uint64_t a = i; (a & 1) == 0; a >>= 1) ++c;
      holds = kB - 4 * (c + 1);
    }
    start += holds;
  }
}

TEST(other_block_sizes) {
  CHECK_EQ(block_start(1, 512), 512u);
  CHECK_EQ(block_start(2, 512), 1020u);
  CHECK_EQ(next_block_start(600, 512), 1020u);
}
