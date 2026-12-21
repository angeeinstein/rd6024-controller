// The allowed-clients list of the instrument interfaces (instruments.md "Rules for all three"):
// up to 8 IPv4 addresses ("10.0.0.5") or networks in CIDR form ("192.168.1.0/24"). An empty list
// allows every client.
//
// Addresses are host-order uint32 (192.168.1.20 = 0xC0A80114). Pure: no heap, no I/O.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace rdc {

constexpr size_t kAllowMax = 8;

struct NetEntry {
  uint32_t addr = 0;   // the network (no host bits set)
  uint8_t prefix = 32; // 0..32
};

enum class NetParse : uint8_t {
  ok,
  invalid,    // not an IPv4 address or network (IPv6, spaces, leading zeros, a prefix above 32)
  host_bits,  // a network with host bits set ("192.168.1.7/24"): refused, never cleared silently,
              // because clearing them would widen access to the whole network
};
// Parses "a.b.c.d" (= /32) or "a.b.c.d/n" (n = 0..32). Surrounding spaces are not allowed.
// Leading zeros ("010.0.0.1") are refused: they are octal in some tools.
// On host_bits, `out` holds the address and prefix as written (for the sentence).
NetParse parse_net_entry(const char* text, NetEntry& out);
// The sentence for a refused entry (the 422 of PUT /api/interfaces): for host_bits
// "192.168.1.7/24 is not the start of its network: write 192.168.1.0/24 for the network or
// 192.168.1.7 for this one address."; for invalid "\"<text>\" is not an IPv4 address or network
// (such as 192.168.1.20 or 192.168.1.0/24)." `e` is what parse_net_entry left. Returns `buf`.
const char* net_entry_sentence(const char* text, NetParse r, const NetEntry& e, char* buf, size_t size);
// "192.168.1.0/24", or "10.0.0.5" for a /32 (also when it was written "10.0.0.5/32"). `size` at
// least 19. Returns `buf`.
const char* format_net_entry(const NetEntry& e, char* buf, size_t size);
// "192.168.1.20" (`size` at least 16). Returns `buf`.
const char* format_ipv4(uint32_t addr, char* buf, size_t size);

bool net_entry_matches(const NetEntry& e, uint32_t addr);

class AllowList {
 public:
  void clear() { count_ = 0; }
  // False when the list is full or the entry is already in it (a duplicate is not added twice).
  // contains(): the same network and prefix is in the list.
  bool contains(const NetEntry& e) const;
  bool add(const NetEntry& e);
  size_t size() const { return count_; }
  const NetEntry& at(size_t k) const { return entries_[k]; }
  // True when the list is empty or one entry matches.
  bool allows(uint32_t addr) const;

 private:
  std::array<NetEntry, kAllowMax> entries_{};
  size_t count_ = 0;
};

}  // namespace rdc
