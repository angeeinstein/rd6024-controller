#include "netmask.h"

namespace rdc {

namespace {

uint32_t mask_of(uint8_t prefix) {
  return prefix == 0 ? 0u : (prefix >= 32 ? 0xFFFFFFFFu : ~((1u << (32 - prefix)) - 1u));
}

// A decimal number 0..max without a sign or leading zeros; advances p.
bool parse_dec(const char*& p, uint32_t max, uint32_t& out) {
  if (*p < '0' || *p > '9') return false;
  if (*p == '0' && p[1] >= '0' && p[1] <= '9') return false;  // leading zero
  uint32_t v = 0;
  int digits = 0;
  while (*p >= '0' && *p <= '9') {
    v = v * 10 + static_cast<uint32_t>(*p - '0');
    if (++digits > 3 || v > max) return false;
    ++p;
  }
  out = v;
  return true;
}

void put(char*& w, char* end, char c) {
  if (w + 1 < end) *w++ = c;
}

void put_dec(char*& w, char* end, uint32_t v) {
  char tmp[11];
  int n = 0;
  do {
    tmp[n++] = static_cast<char>('0' + v % 10);
    v /= 10;
  } while (v > 0);
  while (n > 0) put(w, end, tmp[--n]);
}

}  // namespace

NetParse parse_net_entry(const char* text, NetEntry& out) {
  if (text == nullptr) return NetParse::invalid;
  const char* p = text;
  uint32_t addr = 0;
  for (int k = 0; k < 4; ++k) {
    uint32_t octet;
    if (!parse_dec(p, 255, octet)) return NetParse::invalid;
    addr = (addr << 8) | octet;
    if (k < 3) {
      if (*p != '.') return NetParse::invalid;
      ++p;
    }
  }
  uint32_t prefix = 32;
  if (*p == '/') {
    ++p;
    if (!parse_dec(p, 32, prefix)) return NetParse::invalid;
  }
  if (*p != '\0') return NetParse::invalid;
  out.prefix = static_cast<uint8_t>(prefix);
  out.addr = addr;
  if ((addr & ~mask_of(out.prefix)) != 0) return NetParse::host_bits;
  return NetParse::ok;
}

const char* format_ipv4(uint32_t addr, char* buf, size_t size) {
  if (buf == nullptr || size == 0) return buf;
  char* w = buf;
  char* end = buf + size;
  for (int k = 3; k >= 0; --k) {
    put_dec(w, end, (addr >> (8 * k)) & 0xFFu);
    if (k > 0) put(w, end, '.');
  }
  *w = '\0';
  return buf;
}

const char* format_net_entry(const NetEntry& e, char* buf, size_t size) {
  if (buf == nullptr || size == 0) return buf;
  format_ipv4(e.addr, buf, size);
  if (e.prefix < 32) {
    size_t len = 0;
    while (buf[len] != '\0') ++len;
    char* w = buf + len;
    char* end = buf + size;
    put(w, end, '/');
    put_dec(w, end, e.prefix);
    *w = '\0';
  }
  return buf;
}

const char* net_entry_sentence(const char* text, NetParse r, const NetEntry& e, char* buf, size_t size) {
  if (buf == nullptr || size == 0) return buf;
  char* w = buf;
  char* end = buf + size;
  auto puts = [&](const char* t) {
    while (t != nullptr && *t != '\0') put(w, end, *t++);
  };
  if (r == NetParse::host_bits) {
    char a[20], n[24], h[20];
    NetEntry net = e;
    net.addr = e.addr & mask_of(e.prefix);
    format_ipv4(e.addr, a, sizeof(a));
    format_net_entry(net, n, sizeof(n));
    format_ipv4(e.addr, h, sizeof(h));
    puts(a);
    put(w, end, '/');
    put_dec(w, end, e.prefix);
    puts(" is not the start of its network: write ");
    puts(n);
    puts(" for the network or ");
    puts(h);
    puts(" for this one address.");
  } else {
    puts("\"");
    // At most 40 characters of what was sent.
    for (size_t k = 0; text != nullptr && text[k] != '\0' && k < 40; ++k) put(w, end, text[k]);
    puts("\" is not an IPv4 address or network (such as 192.168.1.20 or 192.168.1.0/24).");
  }
  *w = '\0';
  return buf;
}

bool net_entry_matches(const NetEntry& e, uint32_t addr) {
  return (addr & mask_of(e.prefix)) == e.addr;
}

bool AllowList::contains(const NetEntry& e) const {
  for (size_t k = 0; k < count_; ++k) {
    if (entries_[k].addr == e.addr && entries_[k].prefix == e.prefix) return true;
  }
  return false;
}

bool AllowList::add(const NetEntry& e) {
  if (contains(e)) return false;
  if (count_ >= entries_.size()) return false;
  entries_[count_++] = e;
  return true;
}

bool AllowList::allows(uint32_t addr) const {
  if (count_ == 0) return true;
  for (size_t k = 0; k < count_; ++k) {
    if (net_entry_matches(entries_[k], addr)) return true;
  }
  return false;
}

}  // namespace rdc
