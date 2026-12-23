// Pairing with Benchlink (docs/spec/benchlink.md): a link or a code of 8 digits from its dashboard,
// which works once, gives the controller its device ID and key. The library asks the hub for them
// (benchlink/Pair.h); here are the checks around it, storing them, and the sentence for the person.
//
// Portable: the firmware calls it from a task of its own (app/benchlink_service.cpp), the PC test from
// test_bench/. The link, the code and the key are in no text that comes out of here.
#pragma once

#include <functional>
#include <string>

#include <Benchlink.h>

namespace rdc::bench {

struct PairRequest {
  std::string link_or_code;
  std::string address;  // only used with a code
  std::string name;     // "RD6024": Benchlink makes the device ID from it
  std::string label;    // shown there with it
};

struct PairOutcome {
  bool ok = false;
  bool again = false;   // the same link or code still works
  std::string text;     // what happened, for the page
};

// Stores the connection: all three or none. False when it could not.
using PairSave = std::function<bool(const std::string& hub, const std::string& device, const std::string& key)>;

// Blocks for up to about 15 s, longer when the name server does not answer. `net` must not be the
// platform of a running device: its stream is used. Without success nothing was stored.
PairOutcome pair_and_store(benchlink::Platform& net, const PairRequest& request, const PairSave& save);

}  // namespace rdc::bench
