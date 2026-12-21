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

TEST(portmapper_replies_fit_the_room_a_tcp_caller_keeps) {
  // instruments.cpp takes a portmapper call only with room for kPmapMaxReply and the mark.
  uint8_t out[128];
  const std::vector<std::vector<uint8_t>> calls = {
      call(1, kPmapProg, 2, 0, {}),                                  // NULL
      call(2, kPmapProg, 2, 3, {kVxi11CoreProg, 1, kProtoTcp, 0}),   // GETPORT
      call(3, kPmapProg, 3, 3, {}),                                  // PROG_MISMATCH: the longest
      call(4, 100003, 3, 0, {}),                                     // PROG_UNAVAIL
      call(5, kPmapProg, 2, 3, {kVxi11CoreProg}),                    // GARBAGE_ARGS
  };
  size_t longest = 0;
  for (const auto& c : calls) {
    const size_t n = portmap_handle(c.data(), c.size(), 9009, out, sizeof(out));
    CHECK(n > 0 && n <= kPmapMaxReply);
    if (n > longest) longest = n;
  }
  CHECK_EQ(longest, kPmapMaxReply);
}

TEST(record_reader_shows_the_waiting_messages_without_taking_them) {
  RecordReader rr;
  // "ab" + "c" in two fragments, then "xyz", then the start of a third message.
  const uint8_t s[] = {0x00, 0, 0, 2, 'a', 'b', 0x80, 0, 0, 1, 'c', 0x80, 0, 0, 3, 'x', 'y', 'z', 0x80, 0, 0, 5, 'q'};
  CHECK_EQ(rr.feed(s, sizeof(s)), sizeof(s));
  CHECK_EQ(rr.waiting(), 2u);
  uint8_t buf[16];
  size_t len = 0;
  REQUIRE(rr.peek(0, buf, sizeof(buf), len));
  CHECK_EQ(std::string(reinterpret_cast<const char*>(buf), len), std::string("abc"));
  REQUIRE(rr.peek(1, buf, sizeof(buf), len));
  CHECK_EQ(std::string(reinterpret_cast<const char*>(buf), len), std::string("xyz"));
  CHECK(!rr.peek(2, buf, sizeof(buf), len));
  CHECK(!rr.peek(0, buf, 2, len));  // does not fit
  // Written back in place, across the fragments.
  const uint8_t blank[] = {'A', ' ', 'C'};
  rr.poke(0, blank, sizeof(blank));
  REQUIRE(rr.next() == RecordReader::Result::message);
  CHECK_EQ(std::string(reinterpret_cast<const char*>(rr.message()), rr.message_len()), std::string("A C"));
  CHECK_EQ(rr.waiting(), 1u);
  REQUIRE(rr.peek(0, buf, sizeof(buf), len));
  CHECK_EQ(std::string(reinterpret_cast<const char*>(buf), len), std::string("xyz"));
  REQUIRE(rr.next() == RecordReader::Result::message);
  // A message next() has started (its first fragment taken into the message): peek joins it.
  RecordReader part;
  const uint8_t p1[] = {0x00, 0, 0, 2, 'h', 'i'};
  part.feed(p1, sizeof(p1));
  CHECK(part.next() == RecordReader::Result::none);
  CHECK_EQ(part.waiting(), 0u);
  const uint8_t p2[] = {0x80, 0, 0, 1, '!'};
  part.feed(p2, sizeof(p2));
  CHECK_EQ(part.waiting(), 1u);
  REQUIRE(part.peek(0, buf, sizeof(buf), len));
  CHECK_EQ(std::string(reinterpret_cast<const char*>(buf), len), std::string("hi!"));
  const uint8_t up[] = {'H', 'I', '?'};
  part.poke(0, up, sizeof(up));
  REQUIRE(part.next() == RecordReader::Result::message);
  CHECK_EQ(std::string(reinterpret_cast<const char*>(part.message()), part.message_len()), std::string("HI?"));
  // The reader keeps a whole call and kRecordKeep more.
  RecordReader full;
  std::vector<uint8_t> lots(kRecordBuf + 10, 0);
  CHECK_EQ(full.feed(lots.data(), lots.size()), kRecordBuf);
}

namespace {

// The firmware's VXI-11 loop (instruments.cpp, run_protocol): an output buffer of 1,400 bytes
// (kOutBuf), Vxi11Core::step with its room, each reply queued with its record mark. The client
// reads when the test says so.
struct Wire {
  static constexpr size_t kOut = 1400;
  Link& l;
  RecordReader rec;
  VxiAheadWork work;
  std::vector<uint8_t> out;
  bool overflow = false;
  explicit Wire(Link& link) : l(link) {}
  void send(const std::vector<uint8_t>& msg) {
    std::vector<uint8_t> s;
    add_record(s, msg);
    REQUIRE(rec.feed(s.data(), s.size()) == s.size());
  }
  Vxi11Core::Next run() {
    for (;;) {
      size_t n = 0;
      const Vxi11Core::Next r = l.core.step(rec, kOut - out.size(), l.now, l.out, sizeof(l.out), work, n);
      if (r != Vxi11Core::Next::reply) return r;
      if (n == 0) continue;
      if (n + 4 > kOut - out.size()) {
        overflow = true;  // queue_out() would close the client
        return r;
      }
      uint8_t mark[4];
      record_mark(static_cast<uint32_t>(n), mark);
      out.insert(out.end(), mark, mark + 4);
      out.insert(out.end(), l.out, l.out + n);
    }
  }
  // The client reads everything queued: the replies, without their marks.
  std::vector<std::vector<uint8_t>> read() {
    std::vector<std::vector<uint8_t>> r;
    size_t pos = filler;  // what fill() put there is not a reply
    filler = 0;
    while (pos + 4 <= out.size()) {
      const size_t n = (static_cast<size_t>(out[pos + 1]) << 16) | (static_cast<size_t>(out[pos + 2]) << 8) | out[pos + 3];
      if (pos + 4 + n > out.size()) {
        CHECK(false);  // a reply cut short
        break;
      }
      r.emplace_back(out.begin() + static_cast<std::ptrdiff_t>(pos + 4), out.begin() + static_cast<std::ptrdiff_t>(pos + 4 + n));
      pos += 4 + n;
    }
    out.clear();
    return r;
  }
  std::vector<uint8_t> write_call(uint32_t xid, const char* text, uint32_t flags = kVxiEnd) {
    return call(xid, kVxi11CoreProg, 1, 11, {l.lid, 1000, 0, flags}, bytes(text), true);
  }
  std::vector<uint8_t> read_call(uint32_t xid) { return call(xid, kVxi11CoreProg, 1, 12, {l.lid, 1024, 2000, 0, 0, 0}); }
  // Fills the output buffer as a client that has not read yet would have it.
  void fill(size_t n) {
    out.assign(n, 0);
    filler = n;
  }
  size_t filler = 0;
};

size_t stops(const FakeRemote& f) {
  size_t n = 0;
  for (const auto& c : f.calls) n += c.kind == FakeRemote::Kind::stop ? 1u : 0u;
  return n;
}

}  // namespace

TEST(pipelined_calls_are_answered_as_the_client_reads_never_beyond_the_output_buffer) {
  // Two write/read pairs, each write a line of 30 *IDN? (720 bytes of calls): 1,952 bytes of
  // replies with their marks, more than the 1,400-byte output buffer. Every reply was queued at
  // once before; the second read then closed the client as one that does not read.
  Link l;
  REQUIRE(l.create());
  Wire w(l);
  std::string line;
  for (int k = 0; k < 30; ++k) line += k == 0 ? "*IDN?" : ";*IDN?";
  line += "\n";
  size_t in = 0;
  for (uint32_t x = 0; x < 2; ++x) {
    const auto wc = w.write_call(40 + 2 * x, line.c_str());
    const auto rc = w.read_call(41 + 2 * x);
    w.send(wc);
    w.send(rc);
    in += wc.size() + rc.size() + 8;
  }
  CHECK_EQ(in, 720u);
  // The first pair is answered; the second waits for room.
  CHECK(w.run() == Vxi11Core::Next::held);
  CHECK(!w.overflow);
  auto replies = w.read();
  REQUIRE(replies.size() == 2u);
  size_t total = 0;
  for (const auto& r : replies) total += r.size() + 4;
  // The client reads: the rest is answered.
  CHECK(w.run() == Vxi11Core::Next::none);
  CHECK(!w.overflow);
  const auto more = w.read();
  REQUIRE(more.size() == 2u);
  for (const auto& r : more) total += r.size() + 4;
  CHECK_EQ(total, 1952u);
  CHECK(total > Wire::kOut);
  Reply r;
  REQUIRE(parse_reply(more[1].data(), more[1].size(), r));
  CHECK_EQ(r.xid, 43u);
  uint32_t err = 99, reason = 0;
  const uint8_t* data = nullptr;
  uint32_t len = 0;
  r.rest.u32(err);
  r.rest.u32(reason);
  REQUIRE(r.rest.opaque(data, len, 4096));
  CHECK_EQ(err, 0u);
  CHECK_EQ(len, 30u * 29u + 30u);  // 30 answers of 29 bytes, 29 ';' and the '\n'
}

TEST(stop_in_a_write_held_for_output_room_runs_at_once_and_once) {
  Link l;
  REQUIRE(l.create());
  Wire w(l);
  w.fill(Wire::kOut - 100);  // the client has not read: no room for the longest reply
  w.send(w.write_call(50, "VOLT 5;*IDN?"));
  w.send(w.read_call(51));
  w.send(w.write_call(52, "OUTP OFF;SYST:STOP"));
  CHECK(w.run() == Vxi11Core::Next::held);
  // STOP and output off ran; VOLT 5 before them waits for its turn.
  REQUIRE(l.supply.calls.size() == 2u);
  CHECK(l.supply.calls[0].kind == FakeRemote::Kind::set_output);
  CHECK(l.supply.calls[0].sp.on && !*l.supply.calls[0].sp.on && !l.supply.calls[0].sp.v_set);
  CHECK(l.supply.calls[1].kind == FakeRemote::Kind::stop);
  // Woken again while still held (more data, SENDPLUS): nothing runs twice.
  CHECK(w.run() == Vxi11Core::Next::held);
  CHECK_EQ(l.supply.calls.size(), 2u);
  // The client reads: the calls run in order. Output off again in its place; STOP not again.
  w.read();
  CHECK(w.run() == Vxi11Core::Next::none);
  REQUIRE(l.supply.calls.size() == 4u);
  CHECK(l.supply.calls[2].kind == FakeRemote::Kind::set_output);
  CHECK(l.supply.calls[2].sp.v_set);
  CHECK(l.supply.calls[3].kind == FakeRemote::Kind::set_output);
  CHECK(!*l.supply.calls[3].sp.on);
  CHECK_EQ(stops(l.supply), 1u);
  CHECK_EQ(l.session.errors().size(), 0u);
  CHECK_EQ(w.read().size(), 3u);  // every call answered
}

TEST(a_held_stop_split_over_writes_or_started_in_the_input_runs_once_whole) {
  // A line that continues across device_writes (no END), and one that began in the input.
  Link l;
  REQUIRE(l.create());
  Wire w(l);
  w.send(w.write_call(60, "SYST:", 0));  // taken: the input holds "SYST:"
  CHECK(w.run() == Vxi11Core::Next::none);
  w.read();
  w.fill(Wire::kOut);
  w.send(w.write_call(61, "ST", 0));
  w.send(w.write_call(62, "OP"));  // END ends the line
  CHECK(w.run() == Vxi11Core::Next::held);
  CHECK_EQ(stops(l.supply), 1u);
  w.read();
  CHECK(w.run() == Vxi11Core::Next::none);
  CHECK_EQ(stops(l.supply), 1u);
  CHECK_EQ(l.session.errors().size(), 0u);  // marked whole: no "SYST:" left behind
  // A line not complete yet runs nothing early; its end, once it arrives, runs it.
  w.fill(Wire::kOut);
  w.send(w.write_call(63, "SYST:STOP", 0));
  CHECK(w.run() == Vxi11Core::Next::held);
  CHECK_EQ(stops(l.supply), 1u);
  w.send(w.write_call(64, "\n", 0));
  CHECK(w.run() == Vxi11Core::Next::held);
  CHECK_EQ(stops(l.supply), 2u);
  w.read();
  CHECK(w.run() == Vxi11Core::Next::none);
  CHECK_EQ(stops(l.supply), 2u);
  CHECK_EQ(l.session.errors().size(), 0u);
}

TEST(a_waiting_read_is_answered_only_with_room_and_calls_after_it_still_run) {
  // A read waits for *OPC? while the output is full: STOP behind it runs at once (held calls are
  // scanned), and the read's answer goes out once the client has read.
  Link l;
  REQUIRE(l.create());
  Wire w(l);
  l.supply.settled = false;
  w.send(w.write_call(70, "VOLT 5;*OPC?"));
  w.send(w.read_call(71));
  CHECK(w.run() == Vxi11Core::Next::none);
  CHECK(l.core.waiting());
  w.read();
  w.fill(Wire::kOut - 50);
  w.send(w.write_call(72, "SYST:STOP"));
  l.supply.settled = true;
  l.session.process(l.now);
  CHECK(w.run() == Vxi11Core::Next::held);
  CHECK_EQ(stops(l.supply), 1u);
  CHECK(l.core.waiting());  // no room for its answer yet
  w.read();
  CHECK(w.run() == Vxi11Core::Next::none);
  CHECK(!l.core.waiting());
  const auto replies = w.read();
  REQUIRE(replies.size() == 2u);
  Reply r;
  REQUIRE(parse_reply(replies[0].data(), replies[0].size(), r));
  CHECK_EQ(r.xid, 71u);  // the read's "1"
  CHECK_EQ(stops(l.supply), 1u);
}

TEST(held_calls_of_another_link_or_procedure_run_nothing_early) {
  Link l;
  REQUIRE(l.create());
  Wire w(l);
  w.fill(Wire::kOut);
  w.send(call(80, kVxi11CoreProg, 1, 11, {l.lid + 1, 1000, 0, kVxiEnd}, bytes("SYST:STOP"), true));  // wrong link
  w.send(call(81, kVxi11CoreProg, 1, 14, {l.lid, 0, 0, 0}));  // device_trigger
  CHECK(w.run() == Vxi11Core::Next::held);
  CHECK(l.supply.calls.empty());
  w.read();
  CHECK(w.run() == Vxi11Core::Next::none);
  CHECK(l.supply.calls.empty());
}

namespace {

// 63 lines of "*CLS   " and then `last` (8 bytes, no '\n'): 512 bytes, kVxiMaxRecvSize.
std::string clear_lines_then(const char* last) {
  std::string m;
  for (int k = 0; k < 63; ++k) m += "*CLS   \n";
  m += last;
  CHECK_EQ(m.size(), static_cast<size_t>(kVxiMaxRecvSize));
  return m;
}

size_t offs(const FakeRemote& f) {
  size_t n = 0;
  for (const auto& c : f.calls) n += (c.kind == FakeRemote::Kind::set_output && c.sp.on && !*c.sp.on) ? 1u : 0u;
  return n;
}

}  // namespace

TEST(a_full_512_byte_write_with_end_runs_every_line_and_its_last) {
  // The input is full when END comes: its lines stay and the last line ("OUTP OFF") runs once they
  // have made room. It was all dropped as one overlong line (-363), while the write reported 512.
  Link l;
  REQUIRE(l.create());
  CHECK_EQ(l.write(clear_lines_then("OUTP OFF").c_str()), kVxiMaxRecvSize);
  CHECK_EQ(l.session.input_len(), 0u);
  CHECK_EQ(offs(l.supply), 1u);
  CHECK_EQ(l.supply.calls.size(), 1u);
  CHECK_EQ(l.session.errors().size(), 0u);
  CHECK_EQ(l.session.errors_total(), 0u);
}

TEST(a_held_write_after_an_owed_end_starts_a_line_of_its_own) {
  // A *OPC? waits; a 512-byte write with END fills the input and its last line ("VOLT 1") is owed
  // its END. A held write "OUTP OFF" after it is a line of its own: it runs at once (it would be
  // "VOLT 1OUTP OFF", no urgent command, if it continued that line).
  Link l;
  REQUIRE(l.create());
  Wire w(l);
  l.supply.settled = false;
  w.send(w.write_call(90, "*OPC?"));
  CHECK(w.run() == Vxi11Core::Next::none);
  REQUIRE(l.session.busy());
  w.send(w.write_call(91, clear_lines_then("VOLT 1  ").c_str()));
  CHECK(w.run() == Vxi11Core::Next::none);
  CHECK_EQ(l.session.input_len(), static_cast<size_t>(kVxiMaxRecvSize));
  CHECK(!l.session.input_open_line());
  w.read();
  w.fill(Wire::kOut);
  w.send(w.write_call(92, "OUTP OFF"));
  CHECK(w.run() == Vxi11Core::Next::held);
  CHECK_EQ(offs(l.supply), 1u);
  CHECK_EQ(l.supply.calls.size(), 1u);
  l.supply.settled = true;
  l.session.process(l.now);
  w.read();
  CHECK(w.run() == Vxi11Core::Next::none);
  // In order: VOLT 1, then output off again in its place.
  REQUIRE(l.supply.calls.size() == 3u);
  CHECK_NEAR(*l.supply.calls[1].sp.v_set, 1.0, 1e-6);
  CHECK_EQ(offs(l.supply), 2u);
  CHECK_EQ(l.session.errors_total(), 0u);
}

TEST(held_writes_follow_the_path_rule_for_stop_and_output_off) {
  // While calls wait for room: STAT OFF after OUTP:STAT ON in the same line is output off, STOP
  // after SYST:ERR? is SYST:STOP; both run at once. "STAT OFF" in a write of its own starts a new
  // line at the root: no output off (-113 in its turn), nothing runs early.
  Link l;
  REQUIRE(l.create());
  Wire w(l);
  w.fill(Wire::kOut);
  w.send(w.write_call(100, "OUTP:STAT ON;STAT OFF"));
  w.send(w.write_call(101, "SYST:ERR?;STOP"));
  w.send(w.write_call(102, "STAT OFF"));
  CHECK(w.run() == Vxi11Core::Next::held);
  REQUIRE(l.supply.calls.size() == 2u);
  CHECK_EQ(offs(l.supply), 1u);
  CHECK_EQ(stops(l.supply), 1u);
  CHECK(w.run() == Vxi11Core::Next::held);
  CHECK_EQ(l.supply.calls.size(), 2u);  // scanned once
  w.read();
  CHECK(w.run() == Vxi11Core::Next::none);
  // In order: ON, OFF again in its place; STOP not again; the lone STAT OFF is undefined.
  REQUIRE(l.supply.calls.size() == 4u);
  CHECK(*l.supply.calls[2].sp.on);
  CHECK(!*l.supply.calls[3].sp.on);
  CHECK_EQ(stops(l.supply), 1u);
  CHECK_EQ(l.session.errors().size(), 1u);
  CHECK_EQ(l.session.errors_total(), 1u);
}

TEST(a_held_stop_that_ran_early_leaves_the_path_and_a_forged_mark_is_refused) {
  Link l;
  REQUIRE(l.create());
  Wire w(l);
  w.fill(Wire::kOut);
  w.send(w.write_call(110, "SYST:STOP;STOP:STAT?"));
  w.send(w.write_call(111, "\x01YST:ERR?;STOP"));  // a client's 0x01: no mark
  CHECK(w.run() == Vxi11Core::Next::held);
  CHECK_EQ(stops(l.supply), 1u);
  CHECK_EQ(l.supply.calls.size(), 1u);
  w.read();
  CHECK(w.run() == Vxi11Core::Next::none);
  CHECK_EQ(stops(l.supply), 1u);
  // STOP:STAT? answered (SYST:STOP:STAT?); the forged unit -102 and STOP from the root -113. The
  // forged unit was a query, all of that line's: its empty answer follows (the answer and the mark).
  CHECK_EQ(std::string(l.session.output(), l.session.output_len()), std::string("0\n") + scpi::kEmptyAnswer);
  CHECK_EQ(l.session.errors_total(), 2u);
  // A write taken at once (no wait): the same.
  CHECK_EQ(l.write("\x01YST:ERR?;STOP"), 14u);
  CHECK_EQ(stops(l.supply), 1u);
  CHECK_EQ(l.session.errors_total(), 4u);
}

// A VXI-11 client that writes 40 queries before reading: each read gets the next answers in order
// (the session holds a line with queries until the earlier answers are read), and none is lost.
TEST(vxi11_queries_written_before_reading_are_all_answered_in_order) {
  Link l;
  REQUIRE(l.create());
  std::string m;
  for (int k = 0; k < 40; ++k) m += "*IDN?\n";
  CHECK_EQ(l.write(m.c_str()), m.size());
  std::string got;
  for (int k = 0; k < 100 && got.size() < 40 * 30; ++k) {
    uint32_t err = 99, reason = 0;
    got += l.read_reply(l.read(), &err, &reason);
    REQUIRE(err == 0u);
  }
  std::string want;
  for (int k = 0; k < 40; ++k) want += "RIDEN,RD6024,12345,1.36/0.1.0\n";
  CHECK_EQ(got, want);
  CHECK(!l.session.output_held());
  CHECK_EQ(l.session.errors_total(), 0u);
}

// Codex review: a failed query followed by a good one in one device_write. Each read gets the reply
// to its own request: the empty answer first, then the current.
TEST(vxi11_a_failed_query_keeps_its_place_among_the_answers) {
  Link l;
  REQUIRE(l.create());
  CHECK_EQ(l.write("VOLT? BAD\nCURR?\n"), 16u);
  uint32_t err = 99, reason = 0;
  CHECK_EQ(l.read_reply(l.read(), &err, &reason), std::string(""));
  CHECK_EQ(err, 0u);
  CHECK_EQ(reason, static_cast<uint32_t>(kVxiReasonEnd));
  CHECK_EQ(l.read_reply(l.read(), &err, &reason), std::string("1.5000\n"));
  CHECK_EQ(err, 0u);
  // And the other way round, with a read by termChar that must not run past the mark.
  CHECK_EQ(l.write("CURR?;CURR?\nVOLT? BAD\nCURR?\n"), 28u);
  CHECK_EQ(l.read_reply(l.read(1024, 2000, kVxiTermCharSet, ';'), &err, &reason), std::string("1.5000;"));
  CHECK_EQ(l.read_reply(l.read(), &err, &reason), std::string("1.5000\n"));
  CHECK_EQ(l.read_reply(l.read(), &err, &reason), std::string(""));
  CHECK_EQ(reason, static_cast<uint32_t>(kVxiReasonEnd));
  CHECK_EQ(l.read_reply(l.read(), &err, &reason), std::string("1.5000\n"));
  l.write("SYST:ERR?");
  CHECK_EQ(std::atoi(l.read_reply(l.read(), &err, &reason).c_str()), -104);
}

// Codex review: a query the parser refuses (an unknown header, a control byte, a bad character)
// keeps its empty answer in order too.
TEST(vxi11_a_query_refused_by_the_parser_keeps_its_place_too) {
  Link l;
  REQUIRE(l.create());
  for (const char* bad : {"BOGUS?", "VO\x05LT?", "VO#LT?", "*FOO?"}) {
    const std::string m = std::string(bad) + "\nCURR?\n";
    CHECK_EQ(l.write(m.c_str()), m.size());
    uint32_t err = 99, reason = 0;
    CHECK_EQ(l.read_reply(l.read(), &err, &reason), std::string(""));
    CHECK_EQ(reason, static_cast<uint32_t>(kVxiReasonEnd));
    CHECK_EQ(l.read_reply(l.read(), &err, &reason), std::string("1.5000\n"));
    l.write("*CLS");
  }
  // A command that is not a query answers nothing, as before: the next read gets CURR?'s answer.
  CHECK_EQ(l.write("BOGUS 5\nCURR?\n"), 14u);
  uint32_t err = 99, reason = 0;
  CHECK_EQ(l.read_reply(l.read(), &err, &reason), std::string("1.5000\n"));
}

// Codex review: 40 queries on one VXI-11 line. The reads take the answers as the line makes room:
// parts without END while the line is held, the last part with END; nothing is lost.
TEST(vxi11_forty_queries_on_one_line_are_read_in_parts_and_all_answered) {
  Link l;
  REQUIRE(l.create());
  std::string line;
  for (int k = 0; k < 40; ++k) line += k == 0 ? "*IDN?" : ";*IDN?";
  line += "\n";
  CHECK_EQ(l.write(line.c_str()), line.size());
  std::string got;
  uint32_t reason = 0;
  int parts = 0;
  for (int k = 0; k < 20 && (reason & kVxiReasonEnd) == 0; ++k) {
    uint32_t err = 99;
    got += l.read_reply(l.read(), &err, &reason);
    REQUIRE(err == 0u);
    ++parts;
  }
  CHECK(parts > 1);
  std::string want;
  for (int k = 0; k < 40; ++k) want += (k == 0 ? "" : ";") + std::string("RIDEN,RD6024,12345,1.36/0.1.0");
  CHECK_EQ(got, want + "\n");
  CHECK_EQ(l.session.errors_total(), 0u);
}

// A read that reaches the answers of a line still waiting for *OPC? waits for the rest: one reply
// with END, not a part of it.
TEST(vxi11_a_read_waits_for_the_rest_of_a_line_behind_opc) {
  Link l;
  REQUIRE(l.create());
  l.supply.settled = false;
  l.write("CURR?;*OPC?\n");
  CHECK_EQ(l.read(1024, 5000), 0u);  // waits: "1.5000" is out, the line is not done
  CHECK(l.core.waiting());
  l.supply.settled = true;
  l.now += 100;
  l.session.process(l.now);  // as the firmware does before it polls
  const size_t n = l.core.poll(l.now, l.out, sizeof(l.out));
  uint32_t err = 99, reason = 0;
  CHECK_EQ(l.read_reply(n, &err, &reason), std::string("1.5000;1\n"));
  CHECK_EQ(reason, static_cast<uint32_t>(kVxiReasonEnd));
}
