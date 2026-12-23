#include "bench_pair.h"

#include <algorithm>
#include <cctype>

#include "bench_rules.h"
#include "benchlink/Pair.h"
#include "events.h"  // copy_text

namespace rdc::bench {

namespace {

constexpr size_t kTextMax = 300;
constexpr size_t kSecretLen = 22;

// The one-time secret of a link: 22 characters after '#' or "t=" (Benchlink's docs/PROTOCOL.md 2.1).
std::string link_secret(const std::string& link) {
  size_t from = std::string::npos;
  for (const char* mark : {"#", "?t=", "&t="}) from = std::min(from, link.find(mark));
  if (from == std::string::npos) return "";
  std::string run;
  for (size_t k = from + 1; k <= link.size(); ++k) {
    const char c = k < link.size() ? link[k] : ' ';
    if (std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '-' || c == '_') {
      run += c;
    } else {
      if (run.size() == kSecretLen) return run;
      run.clear();
    }
  }
  return "";
}

// "%2D" -> "-", as the library reads a benchlink:// link before it sends the secret.
std::string percent_decoded(const std::string& s) {
  auto hex = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
  std::string out;
  for (size_t k = 0; k < s.size(); ++k) {
    if (s[k] == '%' && k + 2 < s.size() && hex(s[k + 1]) >= 0 && hex(s[k + 2]) >= 0) {
      out += static_cast<char>(hex(s[k + 1]) * 16 + hex(s[k + 2]));
      k += 2;
    } else {
      out += s[k];
    }
  }
  return out;
}

// The hub's own sentence is shown as it is, but never with a secret in it, whatever the hub sent.
std::string shown(const std::string& text, const std::string& link_or_code) {
  char code[kPairCodeLen + 1];
  bool leaks = false;
  if (parse_pair_code(link_or_code.c_str(), code, nullptr, 0)) {
    std::string bare;  // also "1234 5678"
    for (char c : text)
      if (c != ' ' && c != '-') bare += c;
    leaks = bare.find(code) != std::string::npos;
  } else {
    for (const std::string& secret : {link_secret(link_or_code), link_secret(percent_decoded(link_or_code))})
      leaks = leaks || (!secret.empty() && text.find(secret) != std::string::npos);
  }
  if (leaks) return "Benchlink refused it. Make a new link or code in the Benchlink dashboard.";
  char cut[kTextMax + 1];
  copy_text(cut, sizeof(cut), text.c_str());
  return cut;
}

std::string host_of(const std::string& hub) {
  const size_t at = hub.find("://");
  const std::string rest = at == std::string::npos ? hub : hub.substr(at + 3);
  return rest.substr(0, rest.find('/'));
}

}  // namespace

PairOutcome pair_and_store(benchlink::Platform& net, const PairRequest& q, const PairSave& save) {
  using Status = benchlink::PairResult::Status;
  PairOutcome out;
  benchlink::PairResult r = benchlink::pair(net, q.link_or_code, q.name, q.label, q.address);
  if (!r.ok()) {
    out.again = r.status == Status::NotReachable || r.status == Status::BadInput;
    out.text = shown(r.error, q.link_or_code);
    return out;
  }
  static const char* const kUsedUp = " The link or code is used up now: delete the new device in the Benchlink dashboard and make a new link or code.";
  char hub[kHubMax + 1];
  if (!normalize_hub(r.hubUrl.c_str(), hub, sizeof(hub), nullptr, 0) || !check_device_id(r.deviceId.c_str(), nullptr, 0) ||
      !check_key(r.key.c_str(), nullptr, 0)) {
    out.text = std::string("Benchlink's answer cannot be used by this firmware.") + kUsedUp;
    return out;
  }
  if (!save(hub, r.deviceId, r.key)) {
    out.text = std::string("Pairing worked, but the connection could not be saved in the controller, so nothing was changed here.") + kUsedUp;
    return out;
  }
  out.ok = true;
  out.text = "Paired with " + host_of(hub) + " as " + r.deviceId + ".";
  return out;
}

}  // namespace rdc::bench
