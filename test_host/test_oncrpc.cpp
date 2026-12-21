// ONC RPC, the portmapper and the VXI-11 core channel (oncrpc.h), against the layouts of RFC 5531,
// RFC 1833 and the VXI-11 specification, with a SCPI session on a fake supply behind the link.
#include <string>
#include <vector>

#include "fake_remote.h"
#include "oncrpc.h"
#include "rx_spill.h"
#include "testing.h"

using namespace rdc;
using namespace rdc::rpc;

namespace {

// A call message: header with AUTH_UNIX credentials (as PyVISA sends) and an AUTH_NONE verifier,
// then the argument words and optionally one opaque<>.
std::vector<uint8_t> call(uint32_t xid, uint32_t prog, uint32_t vers, uint32_t proc,
                          const std::vector<uint32_t>& words, const std::vector<uint8_t>& tail = {},
                          bool with_tail = false) {
  std::vector<uint8_t> buf(2048);
  XdrWriter w(buf.data(), buf.size());
  w.u32(xid);
  w.u32(0);  // CALL
  w.u32(2);  // RPC version
  w.u32(prog);
  w.u32(vers);
  w.u32(proc);
  const uint8_t cred[] = {0, 0, 0, 1, 0, 0, 0, 4, 'h', 'o', 's', 't', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
  w.u32(1);  // AUTH_UNIX
  w.opaque(cred, sizeof(cred));
  w.u32(0);  // verifier AUTH_NONE
  w.u32(0);
  for (uint32_t x : words) w.u32(x);
  if (with_tail) w.opaque(tail.data(), static_cast<uint32_t>(tail.size()));
  buf.resize(w.len());
  return buf;
}

struct Reply {
  uint32_t xid = 0, type = 0, stat = 0, accept = 0;
  XdrReader rest;
};

bool parse_reply(const uint8_t* p, size_t n, Reply& r) {
  if (n == 0) return false;
  XdrReader x(p, n);
  uint32_t vflavor;
  const uint8_t* vbody;
  uint32_t vlen;
  if (!x.u32(r.xid) || !x.u32(r.type) || !x.u32(r.stat)) return false;
  if (r.stat != 0) {
    r.rest = x;
    return true;
  }
  if (!x.u32(vflavor) || !x.opaque(vbody, vlen, 400) || !x.u32(r.accept)) return false;
  r.rest = x;
  return true;
}

std::vector<uint8_t> bytes(const char* s) { return std::vector<uint8_t>(s, s + std::strlen(s)); }

struct Link {
  FakeRemote supply;
  scpi::Session session{supply};
  VxiLinks links;
  Vxi11Core core{session, links};
  uint8_t out[kVxiMaxReply];
  int64_t now = 1000;
  uint32_t lid = 0;

  Link() {
    supply.live();
    session.set_mode(RemoteMode::control);
  }
  size_t send(const std::vector<uint8_t>& msg) { return core.handle(msg.data(), msg.size(), now, out, sizeof(out)); }
  bool create() {
    const size_t n = send(call(1, kVxi11CoreProg, 1, 10, {7, 0, 0}, bytes("inst0"), true));
    Reply r;
    if (!parse_reply(out, n, r) || r.accept != 0) return false;
    uint32_t err = 99, abort_port = 99, max_recv = 0;
    r.rest.u32(err);
    r.rest.u32(lid);
    r.rest.u32(abort_port);
    r.rest.u32(max_recv);
    CHECK_EQ(abort_port, 0u);
    CHECK_EQ(max_recv, kVxiMaxRecvSize);
    return err == 0;
  }
  uint32_t write(const char* text, uint32_t flags = kVxiEnd) {
    const size_t n = send(call(2, kVxi11CoreProg, 1, 11, {lid, 1000, 0, flags}, bytes(text), true));
    Reply r;
    CHECK(parse_reply(out, n, r));
    uint32_t err = 99, size = 0;
    r.rest.u32(err);
    r.rest.u32(size);
    CHECK_EQ(err, 0u);
    return size;
  }
  // A device_read reply: the data, the error and the reason.
  std::string read_reply(size_t n, uint32_t* err, uint32_t* reason) {
    Reply r;
    if (!parse_reply(out, n, r)) return "<none>";
    const uint8_t* data = nullptr;
    uint32_t len = 0;
    r.rest.u32(*err);
    r.rest.u32(*reason);
    r.rest.opaque(data, len, 4096);
    return std::string(reinterpret_cast<const char*>(data), len);
  }
  size_t read(uint32_t size = 1024, uint32_t timeout_ms = 2000, uint32_t flags = 0, uint32_t term = 0) {
    return send(call(3, kVxi11CoreProg, 1, 12, {lid, size, timeout_ms, 0, flags, term}));
  }
};

}  // namespace

TEST(portmapper_getport_points_to_the_core_channel) {
  uint8_t out[128];
  const auto msg = call(0x55, kPmapProg, 2, 3, {kVxi11CoreProg, 1, kProtoTcp, 0});
  const size_t n = portmap_handle(msg.data(), msg.size(), 9009, out, sizeof(out));
  Reply r;
  REQUIRE(parse_reply(out, n, r));
  CHECK_EQ(r.xid, 0x55u);
  CHECK_EQ(r.type, 1u);
  CHECK_EQ(r.stat, 0u);
  CHECK_EQ(r.accept, 0u);
  uint32_t port = 0;
  CHECK(r.rest.u32(port));
  CHECK_EQ(port, 9009u);
  CHECK_EQ(r.rest.remaining(), 0u);
  // UDP for the core: not registered (0); the portmapper itself: 111.
  const auto udp = call(1, kPmapProg, 2, 3, {kVxi11CoreProg, 1, kProtoUdp, 0});
  REQUIRE(parse_reply(out, portmap_handle(udp.data(), udp.size(), 9009, out, sizeof(out)), r));
  r.rest.u32(port);
  CHECK_EQ(port, 0u);
  const auto self = call(1, kPmapProg, 2, 3, {kPmapProg, 2, kProtoUdp, 0});
  REQUIRE(parse_reply(out, portmap_handle(self.data(), self.size(), 9009, out, sizeof(out)), r));
  r.rest.u32(port);
  CHECK_EQ(port, 111u);
}

TEST(portmapper_null_mismatch_and_errors) {
  uint8_t out[128];
  Reply r;
  const auto null = call(9, kPmapProg, 2, 0, {});
  REQUIRE(parse_reply(out, portmap_handle(null.data(), null.size(), 9009, out, sizeof(out)), r));
  CHECK_EQ(r.accept, 0u);
  CHECK_EQ(r.rest.remaining(), 0u);
  const auto v3 = call(9, kPmapProg, 3, 3, {});
  REQUIRE(parse_reply(out, portmap_handle(v3.data(), v3.size(), 9009, out, sizeof(out)), r));
  CHECK_EQ(r.accept, static_cast<uint32_t>(kProgMismatch));
  uint32_t lo = 0, hi = 0;
  r.rest.u32(lo);
  r.rest.u32(hi);
  CHECK_EQ(lo, 2u);
  CHECK_EQ(hi, 2u);
  const auto set = call(9, kPmapProg, 2, 1, {1, 1, 6, 80});
  REQUIRE(parse_reply(out, portmap_handle(set.data(), set.size(), 9009, out, sizeof(out)), r));
  CHECK_EQ(r.accept, static_cast<uint32_t>(kProcUnavail));
  const auto other = call(9, 100003, 3, 0, {});
  REQUIRE(parse_reply(out, portmap_handle(other.data(), other.size(), 9009, out, sizeof(out)), r));
  CHECK_EQ(r.accept, static_cast<uint32_t>(kProgUnavail));
  const auto short_args = call(9, kPmapProg, 2, 3, {kVxi11CoreProg});
  REQUIRE(parse_reply(out, portmap_handle(short_args.data(), short_args.size(), 9009, out, sizeof(out)), r));
  CHECK_EQ(r.accept, static_cast<uint32_t>(kGarbageArgs));
  // RPC version 3: MSG_DENIED, RPC_MISMATCH 2..2.
  std::vector<uint8_t> bad = null;
  bad[11] = 3;
  REQUIRE(parse_reply(out, portmap_handle(bad.data(), bad.size(), 9009, out, sizeof(out)), r));
  CHECK_EQ(r.stat, 1u);
  uint32_t reject = 9;
  r.rest.u32(reject);
  CHECK_EQ(reject, 0u);
  // A reply (not a call) gets no answer.
  std::vector<uint8_t> reply = null;
  reply[7] = 1;
  CHECK_EQ(portmap_handle(reply.data(), reply.size(), 9009, out, sizeof(out)), 0u);
}

TEST(record_marking_joins_fragments) {
  RecordReader rr;
  const uint8_t a[] = {0x00, 0x00, 0x00, 0x03, 'a', 'b', 'c', 0x80, 0x00, 0x00, 0x02, 'd'};
  const uint8_t b[] = {'e', 0x80, 0, 0, 1, 'x'};
  rr.feed(a, sizeof(a));
  CHECK(rr.next() == RecordReader::Result::none);
  rr.feed(b, sizeof(b));
  REQUIRE(rr.next() == RecordReader::Result::message);
  CHECK_EQ(std::string(reinterpret_cast<const char*>(rr.message()), rr.message_len()), std::string("abcde"));
  REQUIRE(rr.next() == RecordReader::Result::message);
  CHECK_EQ(std::string(reinterpret_cast<const char*>(rr.message()), rr.message_len()), std::string("x"));
  CHECK(rr.next() == RecordReader::Result::none);
  RecordReader big;
  const uint8_t huge[] = {0x80, 0x00, 0x10, 0x00};
  big.feed(huge, sizeof(huge));
  CHECK(big.next() == RecordReader::Result::bad);
  uint8_t m[4];
  record_mark(28, m);
  CHECK_EQ(m[0], 0x80);
  CHECK_EQ(m[3], 28);
}

TEST(vxi11_write_then_read_a_query) {
  Link l;
  REQUIRE(l.create());
  CHECK(l.core.has_link());
  CHECK_EQ(l.write("*IDN?\n"), 6u);
  uint32_t err = 99, reason = 0;
  const std::string d = l.read_reply(l.read(), &err, &reason);
  CHECK_EQ(err, 0u);
  CHECK_EQ(reason, static_cast<uint32_t>(kVxiReasonEnd));
  CHECK_EQ(d, std::string("RIDEN,RD6024,12345,1.36/0.1.0\n"));
}

TEST(vxi11_end_flag_ends_a_message_without_newline_and_writes_join) {
  Link l;
  REQUIRE(l.create());
  l.write("MEAS:", 0);  // no END: more follows
  l.write("VOLT?");
  uint32_t err = 99, reason = 0;
  CHECK_EQ(l.read_reply(l.read(), &err, &reason), std::string("11.980\n"));
}

TEST(vxi11_read_by_request_size_and_term_char) {
  Link l;
  REQUIRE(l.create());
  l.write("MEAS:VOLT?;CURR?");
  uint32_t err = 99, reason = 0;
  CHECK_EQ(l.read_reply(l.read(4), &err, &reason), std::string("11.9"));
  CHECK_EQ(reason, static_cast<uint32_t>(kVxiReqCnt));
  CHECK_EQ(l.read_reply(l.read(1024, 1000, kVxiTermCharSet, ';'), &err, &reason), std::string("80;"));
  CHECK_EQ(reason, static_cast<uint32_t>(kVxiChr));
  CHECK_EQ(l.read_reply(l.read(), &err, &reason), std::string("0.7500\n"));
  CHECK_EQ(reason, static_cast<uint32_t>(kVxiReasonEnd));
}

TEST(vxi11_failed_query_answers_empty_and_no_query_times_out) {
  Link l;
  REQUIRE(l.create());
  l.supply.rd.st.mode.reset();
  l.write("OUTP:MODE?");
  uint32_t err = 99, reason = 0;
  CHECK_EQ(l.read_reply(l.read(), &err, &reason), std::string(""));
  CHECK_EQ(err, 0u);
  CHECK_EQ(reason, static_cast<uint32_t>(kVxiReasonEnd));
  l.write("VOLT 5");  // no query: a read waits for its timeout
  CHECK_EQ(l.read(1024, 500), 0u);
  CHECK(l.core.waiting());
  l.now += 499;
  CHECK_EQ(l.core.poll(l.now, l.out, sizeof(l.out)), 0u);
  l.now += 1;
  const size_t n = l.core.poll(l.now, l.out, sizeof(l.out));
  CHECK_EQ(l.read_reply(n, &err, &reason), std::string(""));
  CHECK_EQ(err, static_cast<uint32_t>(kVxiIoTimeout));
  CHECK(!l.core.waiting());
}

TEST(vxi11_read_waits_for_opc) {
  Link l;
  REQUIRE(l.create());
  l.supply.settled = false;
  l.write("VOLT 5;*OPC?");
  CHECK_EQ(l.read(), 0u);
  CHECK(l.core.waiting());
  l.supply.settled = true;
  l.session.process(l.now);
  uint32_t err = 99, reason = 0;
  CHECK_EQ(l.read_reply(l.core.poll(l.now, l.out, sizeof(l.out)), &err, &reason), std::string("1\n"));
}

TEST(vxi11_readstb_clear_destroy_and_one_link_at_a_time) {
  Link l;
  REQUIRE(l.create());
  l.write("NOPE");
  size_t n = l.send(call(4, kVxi11CoreProg, 1, 13, {l.lid, 0, 0, 1000}));
  Reply r;
  REQUIRE(parse_reply(l.out, n, r));
  uint32_t err = 99, stb = 0;
  r.rest.u32(err);
  r.rest.u32(stb);
  CHECK_EQ(err, 0u);
  CHECK((stb & scpi::kStbEav) != 0);
  // A second link (another connection) while this one exists: out of resources.
  scpi::Session s2(l.supply);
  Vxi11Core other(s2, l.links);
  uint8_t out2[256];
  const auto cl = call(5, kVxi11CoreProg, 1, 10, {8, 0, 0}, bytes("inst0"), true);
  n = other.handle(cl.data(), cl.size(), l.now, out2, sizeof(out2));
  REQUIRE(parse_reply(out2, n, r));
  r.rest.u32(err);
  CHECK_EQ(err, static_cast<uint32_t>(kVxiOutOfResources));
  // device_clear, then destroy_link frees the slot.
  n = l.send(call(6, kVxi11CoreProg, 1, 15, {l.lid, 0, 0, 1000}));
  REQUIRE(parse_reply(l.out, n, r));
  r.rest.u32(err);
  CHECK_EQ(err, 0u);
  n = l.send(call(7, kVxi11CoreProg, 1, 23, {l.lid + 1}));
  REQUIRE(parse_reply(l.out, n, r));
  r.rest.u32(err);
  CHECK_EQ(err, static_cast<uint32_t>(kVxiInvalidLink));
  n = l.send(call(7, kVxi11CoreProg, 1, 23, {l.lid}));
  REQUIRE(parse_reply(l.out, n, r));
  r.rest.u32(err);
  CHECK_EQ(err, 0u);
  CHECK(!l.links.in_use);
  n = other.handle(cl.data(), cl.size(), l.now, out2, sizeof(out2));
  REQUIRE(parse_reply(out2, n, r));
  r.rest.u32(err);
  CHECK_EQ(err, 0u);
  CHECK(other.has_link());
}

TEST(vxi11_unsupported_procedures_and_wrong_link) {
  Link l;
  REQUIRE(l.create());
  Reply r;
  uint32_t err = 99;
  size_t n = l.send(call(8, kVxi11CoreProg, 1, 18, {l.lid, 0, 0}));  // device_lock
  REQUIRE(parse_reply(l.out, n, r));
  CHECK_EQ(r.accept, 0u);
  r.rest.u32(err);
  CHECK_EQ(err, static_cast<uint32_t>(kVxiNotSupported));
  n = l.send(call(8, kVxi11CoreProg, 1, 99, {}));
  REQUIRE(parse_reply(l.out, n, r));
  CHECK_EQ(r.accept, static_cast<uint32_t>(kProcUnavail));
  n = l.send(call(8, kVxi11CoreProg, 2, 10, {}));
  REQUIRE(parse_reply(l.out, n, r));
  CHECK_EQ(r.accept, static_cast<uint32_t>(kProgMismatch));
  n = l.send(call(8, kVxi11CoreProg, 1, 11, {l.lid + 5, 0, 0, kVxiEnd}, bytes("OUTP ON"), true));
  REQUIRE(parse_reply(l.out, n, r));
  r.rest.u32(err);
  CHECK_EQ(err, static_cast<uint32_t>(kVxiInvalidLink));
  CHECK(l.supply.calls.empty());
}

TEST(vxi11_link_released_when_the_connection_goes) {
  FakeRemote supply;
  scpi::Session s(supply);
  VxiLinks links;
  {
    Vxi11Core c(s, links);
    uint8_t out[256];
    const auto cl = call(1, kVxi11CoreProg, 1, 10, {1, 0, 0}, bytes("inst0"), true);
    c.handle(cl.data(), cl.size(), 0, out, sizeof(out));
    CHECK(links.in_use);
  }
  CHECK(!links.in_use);
}

TEST(vxi11_garbage_never_crashes) {
  Link l;
  REQUIRE(l.create());
  uint32_t seed = 7;
  std::vector<uint8_t> msg;
  for (int k = 0; k < 5000; ++k) {
    msg = call(static_cast<uint32_t>(k), kVxi11CoreProg, 1, 10 + seed % 17, {l.lid, seed, seed >> 3});
    seed = seed * 1103515245u + 12345u;
    msg.resize(msg.size() - (seed % 12));
    for (size_t b = 24; b < msg.size(); b += 7) msg[b] ^= static_cast<uint8_t>(seed >> 8);
    l.send(msg);
    l.core.poll(l.now, l.out, sizeof(l.out));
  }
  CHECK(!l.supply.wrote_never_write());
}

TEST(vxi11_stop_is_not_held_behind_a_waiting_read) {
  Link l;
  REQUIRE(l.create());
  l.supply.settled = false;
  l.write("VOLT 5;*OPC?");
  CHECK_EQ(l.read(), 0u);
  REQUIRE(l.core.waiting());
  // The client sends STOP on the same channel while the read waits: handled at once.
  CHECK_EQ(l.write("SYST:STOP"), 9u);
  REQUIRE(l.supply.calls.size() == 2u);
  CHECK(l.supply.calls[1].kind == FakeRemote::Kind::stop);
  CHECK(l.core.waiting());
  // A second read while one waits answers I/O timeout at once.
  uint32_t err = 0, reason = 0;
  l.read_reply(l.read(), &err, &reason);
  CHECK_EQ(err, static_cast<uint32_t>(kVxiIoTimeout));
  l.supply.settled = true;
  l.session.process(l.now);
  CHECK_EQ(l.read_reply(l.core.poll(l.now, l.out, sizeof(l.out)), &err, &reason), std::string("1\n"));
}

namespace {

// The VXI-11 connection as the firmware feeds it (instruments.cpp): record marking, then the core.
struct VxiSink : ByteSink {
  Link& l;
  RecordReader rec;
  std::vector<uint32_t> written;  // the sizes device_write answered
  explicit VxiSink(Link& link) : l(link) {}
  size_t take(const uint8_t* data, size_t len) override { return rec.feed(data, len); }
  bool run() override {
    for (;;) {
      const auto r = rec.next();
      if (r != RecordReader::Result::message) return r != RecordReader::Result::bad;
      const size_t n = l.core.handle(rec.message(), rec.message_len(), l.now, l.out, sizeof(l.out));
      Reply rp;
      if (parse_reply(l.out, n, rp)) {
        uint32_t err = 99, size = 0;
        rp.rest.u32(err);
        rp.rest.u32(size);
        CHECK_EQ(err, 0u);
        written.push_back(size);
      }
    }
  }
};

void add_record(std::vector<uint8_t>& stream, const std::vector<uint8_t>& msg) {
  uint8_t mark[4];
  record_mark(static_cast<uint32_t>(msg.size()), mark);
  stream.insert(stream.end(), mark, mark + 4);
  stream.insert(stream.end(), msg.begin(), msg.end());
}

// Two lines of 256 bytes: "VOLT <v>;*CLS;*CLS..." each.
std::vector<uint8_t> two_lines(const char* volt) {
  std::string line = std::string("VOLT ") + volt;
  while (line.size() < 255) line += ";*CLS";
  line += "\n";
  CHECK_EQ(line.size(), 256u);
  const std::string both = line + line;
  return std::vector<uint8_t>(both.begin(), both.end());
}

}  // namespace

TEST(two_device_writes_coalesced_beyond_a_kilobyte_are_taken_in_chunks) {
  // Two device_writes of 512 data bytes each (kVxiMaxRecvSize), coalesced by TCP into one segment
  // larger than the spill: the protocol can take them one after the other, so nothing is kept
  // and the client is not closed (it was, when a segment had to fit the spill as a whole).
  Link l;
  REQUIRE(l.create());
  std::vector<uint8_t> stream;
  add_record(stream, call(20, kVxi11CoreProg, 1, 11, {l.lid, 1000, 0, kVxiEnd}, two_lines("5.125"), true));
  add_record(stream, call(21, kVxi11CoreProg, 1, 11, {l.lid, 1000, 0, kVxiEnd}, two_lines("6.125"), true));
  REQUIRE(stream.size() > RxSpill::kCapacity);
  VxiSink sink(l);
  RxSpill spill;
  CHECK(spill.receive(stream.data(), stream.size(), sink));
  CHECK_EQ(spill.size(), 0u);
  sink.run();
  const std::vector<uint32_t> want = {512, 512};
  CHECK(sink.written == want);
  REQUIRE(l.supply.calls.size() == 4u);
  CHECK_NEAR(*l.supply.calls[0].sp.v_set, 5.125, 1e-6);
  CHECK_NEAR(*l.supply.calls[3].sp.v_set, 6.125, 1e-6);
}

TEST(vxi11_stop_queued_behind_a_waiting_read_runs_when_it_comes_through_the_spill) {
  // One segment: a write that starts a *OPC? wait, the read that waits for it, and a write with
  // SYST:STOP behind them. The calls go on being handled while the read waits, so nothing is kept
  // and STOP runs at once.
  Link l;
  REQUIRE(l.create());
  l.supply.settled = false;
  std::vector<uint8_t> stream;
  add_record(stream, call(30, kVxi11CoreProg, 1, 11, {l.lid, 1000, 0, kVxiEnd}, bytes("VOLT 5;*OPC?"), true));
  add_record(stream, call(31, kVxi11CoreProg, 1, 12, {l.lid, 1024, 5000, 0, 0, 0}));
  add_record(stream, call(32, kVxi11CoreProg, 1, 11, {l.lid, 1000, 0, kVxiEnd}, bytes("SYST:STOP"), true));
  VxiSink sink(l);
  RxSpill spill;
  CHECK(spill.receive(stream.data(), stream.size(), sink));
  sink.run();
  CHECK_EQ(spill.size(), 0u);
  CHECK(l.core.waiting());
  REQUIRE(l.supply.calls.size() == 2u);
  CHECK(l.supply.calls[1].kind == FakeRemote::Kind::stop);
  const std::vector<uint32_t> want = {12, 9};
  CHECK(sink.written == want);
}
