// SHA-256 (FIPS 180-4) and HMAC-SHA256 (RFC 2104), small and portable, for the webhook signature
// (docs/spec/mqtt-notify.md). The firmware may use mbedtls instead: both give the same bytes, which
// the host tests check against the FIPS 180-4 examples and the RFC 4231 test cases.
//
// Pure: no heap, no I/O. Not constant-time with respect to the data length, which is public here
// (the body); the key is processed the same way for every key of up to 64 bytes.
#pragma once

#include <cstddef>
#include <cstdint>

namespace rdc {

constexpr size_t kSha256Size = 32;   // bytes of a digest
constexpr size_t kSha256Block = 64;  // bytes of a block

class Sha256 {
 public:
  Sha256() { reset(); }
  void reset();
  void update(const void* data, size_t len);
  // The digest into out (32 bytes). The object must be reset() before it is used again.
  void finish(uint8_t out[kSha256Size]);

 private:
  void block(const uint8_t* p);

  uint32_t h_[8];
  uint8_t buf_[kSha256Block];
  size_t buf_len_ = 0;
  uint64_t total_ = 0;  // bytes
};

void sha256(const void* data, size_t len, uint8_t out[kSha256Size]);

// HMAC-SHA256, incremental: init(key), update(...)..., finish(out).
class HmacSha256 {
 public:
  void init(const void* key, size_t key_len);
  void update(const void* data, size_t len) { inner_.update(data, len); }
  void finish(uint8_t out[kSha256Size]);

 private:
  Sha256 inner_;
  uint8_t opad_key_[kSha256Block] = {};
};

void hmac_sha256(const void* key, size_t key_len, const void* data, size_t len,
                 uint8_t out[kSha256Size]);

// Lowercase hex of `len` bytes into out (2 * len + 1 bytes, terminated). Returns false (and
// writes nothing but an empty string) when out is too small.
bool to_hex(const uint8_t* data, size_t len, char* out, size_t size);

}  // namespace rdc
