// SHA-256 (FIPS 180-4 examples) and HMAC-SHA256 (RFC 4231 test cases).
#include <cstring>
#include <string>

#include "sha256.h"
#include "testing.h"

using namespace rdc;

namespace {

std::string hex_of(const uint8_t* d, size_t n) {
  char buf[2 * 64 + 1];
  to_hex(d, n, buf, sizeof buf);
  return buf;
}

std::string sha(const std::string& s) {
  uint8_t out[kSha256Size];
  sha256(s.data(), s.size(), out);
  return hex_of(out, sizeof out);
}

std::string hmac(const std::string& key, const std::string& data, size_t bytes = kSha256Size) {
  uint8_t out[kSha256Size];
  hmac_sha256(key.data(), key.size(), data.data(), data.size(), out);
  return hex_of(out, bytes);
}

}  // namespace

TEST(sha256_fips_180_4_examples) {
  CHECK_EQ(sha("abc"), std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
  CHECK_EQ(sha(""), std::string("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
  CHECK_EQ(sha("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
           std::string("248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"));
  CHECK_EQ(sha("abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu"),
           std::string("cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1"));
}

TEST(sha256_one_million_a_in_pieces) {
  Sha256 s;
  const std::string piece(1000, 'a');
  for (int k = 0; k < 1000; ++k) s.update(piece.data(), piece.size());
  uint8_t out[kSha256Size];
  s.finish(out);
  CHECK_EQ(hex_of(out, sizeof out),
           std::string("cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));
}

TEST(sha256_pieces_of_any_size_give_the_same_digest) {
  // Every length around the padding edges (55, 56, 63, 64, 119, 120), fed byte by byte and in
  // pieces of 7, must equal the one-shot digest.
  std::string data;
  for (int n = 0; n < 200; ++n) data.push_back(static_cast<char>(n * 37 + 11));
  for (size_t len = 0; len <= data.size(); ++len) {
    uint8_t one[kSha256Size], a[kSha256Size], b[kSha256Size];
    sha256(data.data(), len, one);
    Sha256 s1;
    for (size_t k = 0; k < len; ++k) s1.update(data.data() + k, 1);
    s1.finish(a);
    Sha256 s2;
    for (size_t k = 0; k < len; k += 7) s2.update(data.data() + k, len - k < 7 ? len - k : 7);
    s2.finish(b);
    CHECK(std::memcmp(one, a, kSha256Size) == 0);
    CHECK(std::memcmp(one, b, kSha256Size) == 0);
  }
}

TEST(hmac_sha256_rfc_4231) {
  // Test case 1
  CHECK_EQ(hmac(std::string(20, '\x0b'), "Hi There"),
           std::string("b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7"));
  // 2: a key shorter than the output
  CHECK_EQ(hmac("Jefe", "what do ya want for nothing?"),
           std::string("5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"));
  // 3
  CHECK_EQ(hmac(std::string(20, '\xaa'), std::string(50, '\xdd')),
           std::string("773ea91e36800e46854db8ebd09181a72959098b3ef8c122d9635514ced565fe"));
  // 4
  std::string key4;
  for (int k = 1; k <= 25; ++k) key4.push_back(static_cast<char>(k));
  CHECK_EQ(hmac(key4, std::string(50, '\xcd')),
           std::string("82558a389a443c0ea4cc819899f2083a85f0faa3e578f8077a2e3ff46729665b"));
  // 5: truncated to 128 bits
  CHECK_EQ(hmac(std::string(20, '\x0c'), "Test With Truncation", 16),
           std::string("a3b6167473100ee06e0c796c2955552b"));
  // 6 and 7: a key longer than a block is hashed first
  CHECK_EQ(hmac(std::string(131, '\xaa'), "Test Using Larger Than Block-Size Key - Hash Key First"),
           std::string("60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54"));
  CHECK_EQ(hmac(std::string(131, '\xaa'),
                "This is a test using a larger than block-size key and a larger than block-size "
                "data. The key needs to be hashed before being used by the HMAC algorithm."),
           std::string("9b09ffa71b942fcb27635fbcd5b0e944bfdc63644f0713938a7f51535c3a35e2"));
}

TEST(hmac_incremental_equals_one_shot) {
  HmacSha256 h;
  h.init("Jefe", 4);
  h.update("what do ya ", 11);
  h.update("want for nothing?", 17);
  uint8_t out[kSha256Size];
  h.finish(out);
  CHECK_EQ(hex_of(out, sizeof out),
           std::string("5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"));
}

TEST(to_hex_refuses_a_short_buffer) {
  const uint8_t d[2] = {0xAB, 0x01};
  char out[5];
  CHECK(to_hex(d, 2, out, sizeof out));
  CHECK_EQ(out, "ab01");
  char small[4];
  CHECK(!to_hex(d, 2, small, sizeof small));
  CHECK_EQ(small, "");
}
