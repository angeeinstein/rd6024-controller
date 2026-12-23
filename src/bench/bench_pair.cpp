#include "bench_pair.h"

#include "bench_rules.h"
#include "benchlink/Pair.h"
#include "events.h"  // copy_text

namespace rdc::bench {

namespace {

constexpr size_t kTextMax = 300;
constexpr size_t kSecretMin = 8;  // a code; anything shorter is a typing mistake, not a secret

// The hub's own sentence is shown as it is, but never with a secret in it, whatever the hub sent.
std::string shown(std::string text, const std::string& link_or_code, const std::string& key) {
  // "https://hub/device/connect/pair#<secret>", "benchlink://pair?hub=...&t=<secret>", or the code
  size_t at = link_or_code.find('#');
  if (at == std::string::npos) at = link_or_code.find("t=") == std::string::npos ? at : link_or_code.find("t=") + 1;
  std::string secret = at == std::string::npos ? link_or_code : link_or_code.substr(at + 1);
  secret = secret.substr(0, secret.find('&'));
  if ((secret.size() >= kSecretMin && text.find(secret) != std::string::npos) || (!key.empty() && text.find(key) != std::string::npos)) {
    return "Benchlink refused it. Make a new link or code in the Benchlink dashboard.";
  }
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
    out.text = shown(r.error, q.link_or_code, r.key);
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
