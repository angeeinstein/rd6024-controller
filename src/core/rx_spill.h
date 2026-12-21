// Received bytes on their way into a client's protocol (docs/spec/instruments.md, "Clients").
//
// The firmware copies each received TCP segment out of the network stack at once (no receive
// buffer is held while a client waits) and hands the bytes to receive(). They go into the
// protocol as far as it takes them, in chunks, with the protocol run in between so that it makes
// room (a SCPI line executed, a VXI-11 call answered, a Modbus request answered): only what it
// really cannot take now (a *OPC? waits, a forwarded read is on its way) is kept here, up to
// `limit` bytes. More than that, and receive() says so: the client sent more than it can be
// answered, and the firmware closes it. So a segment larger than the limit is fine as long as the
// protocol can work through it (two VXI-11 device_writes of 512 bytes coalesced by TCP).
//
// Order: kept bytes always go into the protocol before newer ones.
//
// Pure: no heap, no I/O.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace rdc {

// The protocol of one connection, as RxSpill feeds it.
class ByteSink {
 public:
  virtual ~ByteSink() = default;
  // Takes what it can of `data`; returns how many bytes it took (0: none now).
  virtual size_t take(const uint8_t* data, size_t len) = 0;
  // Runs the protocol on what it holds, so it can take more. False: stop feeding (the connection
  // is closing).
  virtual bool run() = 0;
};

class RxSpill {
 public:
  static constexpr size_t kCapacity = 1024;

  // At most `limit` bytes are kept (at most kCapacity).
  explicit RxSpill(size_t limit = kCapacity) { set_limit(limit); }
  void set_limit(size_t limit) { limit_ = limit < kCapacity ? limit : kCapacity; }

  // Bytes that just arrived: what is kept goes into the sink first, then `data`, each as far as
  // the sink takes it, running it in between; the rest is kept. False when the rest does not fit
  // in the limit (nothing of it is kept then: the connection is to be closed).
  bool receive(const uint8_t* data, size_t len, ByteSink& sink);
  // What is kept, into the sink as far as it takes it (running it in between).
  void drain(ByteSink& sink);

  size_t size() const { return len_; }
  // The kept bytes, oldest first, to be scanned while they wait: a SCPI session runs SYST:STOP,
  // OUTP OFF and *RST in them at once and marks a STOP that ran (scpi.h, run_urgent_in, kStopRan).
  // Changed in place only; their number stays.
  uint8_t* data() { return buf_.data(); }
  void clear() { len_ = 0; }

 private:
  // Feeds data[0..len) into the sink with runs in between; returns how many bytes it took.
  // `stopped` is set when the sink asked to stop.
  static size_t push(const uint8_t* data, size_t len, ByteSink& sink, bool& stopped);

  std::array<uint8_t, kCapacity> buf_{};
  size_t len_ = 0;
  size_t limit_ = kCapacity;
};

}  // namespace rdc
