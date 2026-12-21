// Where LittleFS's blocks begin inside a file (docs/spec/recording.md "Writing"). Portable,
// host-tested (test_host/test_lfs_layout.cpp).
//
// LittleFS stores a file's data as a CTZ skip-list (littlefs lfs.c, lfs_ctz_index): block 0 holds
// block_size data bytes; block i > 0 starts with ctz(i) + 1 pointers of 4 bytes to earlier blocks,
// so it holds block_size - 4 (ctz(i) + 1) data bytes. With 4 KB blocks the data of block 1 begins
// at file offset 4,096, block 2 at 8,188, block 3 at 12,276, block 4 at 16,368: not at multiples
// of 4 KB.
//
// Why it matters: an append that leaves a file in the middle of a block makes LittleFS copy that
// partly written block into a fresh one at the next append (copy-on-write). Ending each write on a
// real block boundary avoids the copy, so a recording's writes erase each block once.
#pragma once

#include <cstdint>

namespace rdc {
namespace lfs {

// lfs_ctz_index: the block that holds file offset `off`, and in *off the offset inside that
// block (its pointers included). A port of littlefs's formula, with the block size as a
// parameter (at least 16 bytes).
uint64_t ctz_index(uint64_t* off, uint32_t block_size);

// The file offset where the data of block i begins: 0 for block 0, then
// block_size x i - 8 (i - 1) + 4 popcount(i - 1).
uint64_t block_start(uint64_t i, uint32_t block_size);

// The file offset of the first block start at or after `size`: `size` itself when a block begins
// there (0 included).
uint64_t next_block_start(uint64_t size, uint32_t block_size);

}  // namespace lfs
}  // namespace rdc
