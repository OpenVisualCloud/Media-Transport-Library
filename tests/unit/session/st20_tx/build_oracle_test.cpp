/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Pins every packet the ST 2110-20/-22 TX builder tasklets build for one frame: the
 * bytes of all segments, the mbuf fields the transmitter reads (idx, tsc and ptp stamps,
 * vrx room, priv, offload and segment layout), the stats a builder bumps, the next seq
 * and the frame and ext refcounts before and after the pkts are freed. The chain
 * and no-chain builds must put the same bytes on the wire, the R leg must equal the P leg
 * but for its own headers, a copied payload must fit the chain mbuf room of the library,
 * and each build matches a golden digest.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='*St20TxBuildOracle*'
 */

#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "session/st20_tx_harness.h"

namespace {

constexpr int kIpOff = 14;
constexpr int kUdpOff = 34;
constexpr int kRtpOff = UT_TXV_ORACLE_HDR_LEN;
constexpr uint16_t kContinuation = 0x8000;

struct Case {
  const char* name;
  ut_txv_oracle_cfg cfg;
  bool continuation; /* some pkt carries the SRD continuation and its extra row hdr */
};

ut_txv_oracle_cfg Frame(enum st20_packing packing, uint32_t width, uint32_t height) {
  ut_txv_oracle_cfg c = {};
  c.kind = UT_TXV_ORACLE_FRAME;
  c.packing = packing;
  c.fmt = ST20_FMT_YUV_422_10BIT;
  c.width = width;
  c.height = height;
  return c;
}

ut_txv_oracle_cfg Rtp(uint32_t pkts) {
  ut_txv_oracle_cfg c = {};
  c.kind = UT_TXV_ORACLE_RTP;
  c.rtp_pkts = pkts;
  return c;
}

ut_txv_oracle_cfg St22() {
  ut_txv_oracle_cfg c = {};
  c.kind = UT_TXV_ORACLE_ST22;
  c.codestream = 5500; /* 5 pkts of 1152, the last short */
  return c;
}

template <typename F>
ut_txv_oracle_cfg With(ut_txv_oracle_cfg c, F set) {
  set(c);
  return c;
}

std::vector<Case> Cases() {
  const auto bpm = Frame(ST20_PACKING_BPM, 1920, 8);
  const auto gpm = Frame(ST20_PACKING_GPM, 1920, 8);
  const auto gpm_sl = Frame(ST20_PACKING_GPM_SL, 1920, 8);
  const auto bpm_line = Frame(ST20_PACKING_BPM, 504, 8); /* a pkt is a line */
  return {
      {"St20Bpm", bpm_line, false},
      {"St20Gpm", gpm, true},
      {"St20GpmSl", gpm_sl, false},
      {"St20BpmCrossLine", bpm, true},
      {"St20BpmPad", With(bpm_line, [](auto& c) { c.line_pad = 64; }), false},
      {"St20BpmCrossLinePad", With(bpm, [](auto& c) { c.line_pad = 64; }), true},
      {"St20GpmCrossLinePad", With(gpm, [](auto& c) { c.line_pad = 64; }), true},
      {"St20GpmSlPad", With(gpm_sl, [](auto& c) { c.line_pad = 64; }), false},
      {"St20InterlacedSecondField",
       With(Frame(ST20_PACKING_BPM, 1920, 16),
            [](auto& c) { c.interlaced = c.second_field = true; }),
       true},
      {"St20MultiSrcPort",
       With(Frame(ST20_PACKING_BPM, 1920, 48), [](auto& c) { c.multi_src_port = true; }),
       true},
      {"St20SoftwareCksum", With(gpm, [](auto& c) { c.sw_cksum = true; }), true},
      {"St20DirectChain", With(bpm, [](auto& c) { c.direct_chain = true; }), true},
      {"St20PageTable", With(bpm, [](auto& c) { c.page_table = true; }), true},
      {"St20DirectChainPageTable",
       With(bpm, [](auto& c) { c.direct_chain = c.page_table = true; }), true},
      {"St22", St22(), false},
      {"St22InterlacedSecondField",
       With(St22(), [](auto& c) { c.interlaced = c.second_field = true; }), false},
      {"St22PageTable", With(St22(), [](auto& c) { c.page_table = true; }), false},
      {"St22SoftwareCksum", With(St22(), [](auto& c) { c.sw_cksum = true; }), false},
      {"Rtp", Rtp(10), false},
      {"RtpInterlacedSecondField",
       With(Rtp(10), [](auto& c) { c.interlaced = c.second_field = true; }), false},
      {"RtpMultiSrcPort", With(Rtp(140), [](auto& c) { c.multi_src_port = true; }),
       false},
      {"RtpSoftwareCksum", With(Rtp(10), [](auto& c) { c.sw_cksum = true; }), false},
  };
}

/* FNV-1a 64 */
uint64_t Fnv(uint64_t h, const void* p, size_t n) {
  const uint8_t* b = static_cast<const uint8_t*>(p);
  for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x100000001b3ULL;
  return h;
}

struct Build {
  ut_txv_oracle_out out = {};
  ~Build() {
    ut_txv_oracle_release(&out);
  }
  Build() = default;
  Build(const Build&) = delete;

  uint64_t Digest() const {
    uint64_t h = 0xcbf29ce484222325ULL;
    for (int port = 0; port < 2; port++) {
      h = Fnv(h, &out.n[port], sizeof(out.n[port]));
      for (uint32_t i = 0; i < out.n[port]; i++) {
        const ut_txv_oracle_pkt& p = out.pkt[port][i];
        h = Fnv(h, &p.len, sizeof(p.len));
        h = Fnv(h, p.data, p.len);
        h = Fnv(h, &p.meta, sizeof(p.meta));
      }
    }
    return Fnv(h, &out.state, sizeof(out.state));
  }
};

int RunBuild(const ut_txv_oracle_cfg& cfg, bool no_chain, int num_port, Build* b) {
  ut_txv_oracle_cfg c = cfg;
  c.no_chain = no_chain;
  c.num_port = num_port;
  ut_txv_ctx* ctx = ut_txv_create();
  if (!ctx) return -ENOMEM;
  int ret = ut_txv_oracle_run(ctx, &c, &b->out);
  ut_txv_destroy(ctx);
  return ret;
}

uint16_t Be16(const uint8_t* p) {
  return static_cast<uint16_t>(p[0] << 8 | p[1]);
}

/* the ipv4 header sums to 0xffff when it carries a checksum */
bool Ipv4CksumValid(const uint8_t* ip) {
  uint32_t sum = 0;
  for (int i = 0; i < 20; i += 2) sum += Be16(ip + i);
  while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
  return sum == 0xffff;
}

/* what tv_init_hdr() leaves a leg's pkts: its macs, ips and the dst port */
void ExpectLegHeaders(const Build& b, int port, const ut_txv_oracle_cfg& cfg) {
  for (uint32_t i = 0; i < b.out.n[port]; i++) {
    const ut_txv_oracle_pkt& p = b.out.pkt[port][i];
    if (!p.len) continue;
    SCOPED_TRACE("port " + std::to_string(port) + " pkt " + std::to_string(i));
    EXPECT_EQ(0, memcmp(p.data, b.out.hdr[port], kIpOff));
    EXPECT_EQ(0, memcmp(p.data + 26, b.out.hdr[port] + 26, 8));
    EXPECT_EQ(0, memcmp(p.data + 36, b.out.hdr[port] + 36, 2));
    EXPECT_EQ(p.len - kIpOff, Be16(p.data + kIpOff + 2));
    EXPECT_EQ(p.len - kUdpOff, Be16(p.data + kUdpOff + 4));
    if (cfg.sw_cksum)
      EXPECT_TRUE(Ipv4CksumValid(p.data + kIpOff));
    else
      EXPECT_EQ(0, Be16(p.data + kIpOff + 10));
  }
}

struct Golden {
  uint64_t no_chain;
  uint64_t chain;
};

/* captured per case and port count on main */
const std::map<std::string, Golden>& Goldens() {
  static const std::map<std::string, Golden> g = {
      {"Rtp/1", {0x336a3a39929a9e0fULL, 0x47903dd62e820cafULL}},
      {"Rtp/2", {0x76d68923bf188680ULL, 0x7f0967e4d32f7826ULL}},
      {"RtpInterlacedSecondField/1", {0x95ca537fc2d643c5ULL, 0xfd4ed826734fa437ULL}},
      {"RtpInterlacedSecondField/2", {0xf309bb3c21deee04ULL, 0xad99096350692392ULL}},
      {"RtpMultiSrcPort/1", {0x8f775411234790faULL, 0x19a7fbfde84acee4ULL}},
      {"RtpMultiSrcPort/2", {0x9bfb457705e6a948ULL, 0xe67d870912171380ULL}},
      {"RtpSoftwareCksum/1", {0xdc6875ccbd1e692cULL, 0x7dce7f58a5f65670ULL}},
      {"RtpSoftwareCksum/2", {0x17c8e61a66ed344cULL, 0x9bfb0ca4c958a9beULL}},
      {"St20Bpm/1", {0x585c7aa42004a4f6ULL, 0xc42a85c164355fcfULL}},
      {"St20Bpm/2", {0x3d9f3f0b3228fc2fULL, 0x9f693d13bc4a5b19ULL}},
      {"St20BpmCrossLine/1", {0x818c50807342c0b6ULL, 0x68e717238644974fULL}},
      {"St20BpmCrossLine/2", {0xdddb1974f4c22a2aULL, 0x3c338bf7666bac65ULL}},
      {"St20BpmCrossLinePad/1", {0xa1a6458c940765d5ULL, 0x554b78f4663789f8ULL}},
      {"St20BpmCrossLinePad/2", {0x9b2a04386356e656ULL, 0x53a59f168959d3dULL}},
      {"St20BpmPad/1", {0x85e0964fffdae908ULL, 0xe95e4b2281e17a70ULL}},
      {"St20BpmPad/2", {0xa3555fcdba4035abULL, 0xf05f245d94fc84b1ULL}},
      {"St20DirectChain/1", {0x818c50807342c0b6ULL, 0xaf6ed30047234488ULL}},
      {"St20DirectChain/2", {0xdddb1974f4c22a2aULL, 0xe649f285515e752eULL}},
      {"St20DirectChainPageTable/1", {0x818c50807342c0b6ULL, 0xbe310dca3eac0ed4ULL}},
      {"St20DirectChainPageTable/2", {0xdddb1974f4c22a2aULL, 0xc7b97156cf8e2efeULL}},
      {"St20Gpm/1", {0x94997ad5744c6927ULL, 0xc5f5eba20072c3b4ULL}},
      {"St20Gpm/2", {0x1d15462db3d74ba2ULL, 0x8e561d78630eecb2ULL}},
      {"St20GpmCrossLinePad/1", {0xdfb4855473febe0cULL, 0xe3a59e78769ecd64ULL}},
      {"St20GpmCrossLinePad/2", {0x5929e450b7c5c4eeULL, 0xdd1155132fdda41aULL}},
      {"St20GpmSl/1", {0xf1f364c9b7885412ULL, 0x92a11ce79f454cb9ULL}},
      {"St20GpmSl/2", {0x9296fd7d0a0f1342ULL, 0x6434e306b3cd25f0ULL}},
      {"St20GpmSlPad/1", {0x4345b00bbb9ef23dULL, 0x6be730d42911e478ULL}},
      {"St20GpmSlPad/2", {0x8f41b668e3bd4c32ULL, 0x6d743c87daf5996cULL}},
      {"St20InterlacedSecondField/1", {0x6390c071cf31437bULL, 0x359aa6f90d553951ULL}},
      {"St20InterlacedSecondField/2", {0x77baa76679f4167bULL, 0xb5dff37ec483c968ULL}},
      {"St20MultiSrcPort/1", {0x1c2ae98aa385d8dULL, 0xc9080a7762af45a0ULL}},
      {"St20MultiSrcPort/2", {0x70281b8b828ff5b5ULL, 0xb2a6880b8d9c9043ULL}},
      {"St20PageTable/1", {0x818c50807342c0b6ULL, 0xea191a6bc415ed71ULL}},
      {"St20PageTable/2", {0xdddb1974f4c22a2aULL, 0xfcfc5ec1ff8d722bULL}},
      {"St20SoftwareCksum/1", {0xdfd97c05a284f586ULL, 0x38f3d5fe5b37d89dULL}},
      {"St20SoftwareCksum/2", {0x37a30085bc07ee46ULL, 0xbe035a61986e96deULL}},
      {"St22/1", {0xc5870c9a49cabf52ULL, 0xdadf387d94449deULL}},
      {"St22/2", {0xee72fe7dc7ec7b88ULL, 0x3cf0ce6f80383d3fULL}},
      {"St22InterlacedSecondField/1", {0xc58877bb68d3242ULL, 0x81be616ac5cd7ebeULL}},
      {"St22InterlacedSecondField/2", {0xa1265f3ca79caf50ULL, 0x2530f1be690afe94ULL}},
      {"St22PageTable/1", {0xc5870c9a49cabf52ULL, 0xd1936912a6b1758bULL}},
      {"St22PageTable/2", {0xee72fe7dc7ec7b88ULL, 0x719aa9f64f9b57cdULL}},
      {"St22SoftwareCksum/1", {0x973bf5c9d8d09953ULL, 0x9a9f63a73ce195f7ULL}},
      {"St22SoftwareCksum/2", {0xf5a891b9f504007bULL, 0x5fed923c90859bacULL}},
  };
  return g;
}

struct Param {
  Case c;
  int num_port;
};

void PrintTo(const Param& p, std::ostream* os) {
  *os << p.c.name << " on " << p.num_port << " port";
}

class St20TxBuildOracleTest : public ::testing::TestWithParam<Param> {
 protected:
  void SetUp() override {
    ASSERT_EQ(0, ut_txv_init());
  }
};

TEST_P(St20TxBuildOracleTest, ChainAndNoChainPutTheSameBytesOnTheWire) {
  const Param& p = GetParam();
  Build no_chain, chain;
  ASSERT_EQ(0, RunBuild(p.c.cfg, true, p.num_port, &no_chain));
  ASSERT_EQ(0, RunBuild(p.c.cfg, false, p.num_port, &chain));

  for (int port = 0; port < p.num_port; port++) {
    ASSERT_GT(no_chain.out.n[port], 0u);
    ASSERT_EQ(no_chain.out.n[port], chain.out.n[port]);
    for (uint32_t i = 0; i < chain.out.n[port]; i++) {
      const ut_txv_oracle_pkt& a = no_chain.out.pkt[port][i];
      const ut_txv_oracle_pkt& b = chain.out.pkt[port][i];
      ASSERT_EQ(a.len, b.len) << "port " << port << " pkt " << i;
      EXPECT_EQ(0, memcmp(a.data, b.data, a.len)) << "port " << port << " pkt " << i;
    }
    ExpectLegHeaders(chain, port, p.c.cfg);
    ExpectLegHeaders(no_chain, port, p.c.cfg);
  }
}

TEST_P(St20TxBuildOracleTest, TheRedundantLegEqualsTheMainLegButForItsHeaders) {
  const Param& p = GetParam();
  if (p.num_port < 2) GTEST_SKIP() << "one port";
  for (bool no_chain : {true, false}) {
    SCOPED_TRACE(no_chain ? "no chain" : "chain");
    Build b;
    ASSERT_EQ(0, RunBuild(p.c.cfg, no_chain, 2, &b));
    ASSERT_EQ(b.out.n[0], b.out.n[1]);
    EXPECT_NE(0, memcmp(b.out.hdr[0], b.out.hdr[1], UT_TXV_ORACLE_HDR_LEN));
    for (uint32_t i = 0; i < b.out.n[0]; i++) {
      const ut_txv_oracle_pkt& m = b.out.pkt[0][i];
      const ut_txv_oracle_pkt& r = b.out.pkt[1][i];
      ASSERT_EQ(m.len, r.len) << "pkt " << i;
      if (!m.len) continue;
      EXPECT_EQ(0, memcmp(m.data + kRtpOff, r.data + kRtpOff, m.len - kRtpOff))
          << "pkt " << i;
    }
  }
}

TEST_P(St20TxBuildOracleTest, ACopiedPayloadFitsTheChainMbuf) {
  const Param& p = GetParam();
  Build b;
  ASSERT_EQ(0, RunBuild(p.c.cfg, false, p.num_port, &b));
  EXPECT_EQ(0u, b.out.chain_overruns);
}

class St20TxBuildOracleFrameTest : public St20TxBuildOracleTest {};

TEST_P(St20TxBuildOracleFrameTest, ReachesTheContinuationPath) {
  const Param& p = GetParam();
  Build b;
  ASSERT_EQ(0, RunBuild(p.c.cfg, true, p.num_port, &b));
  bool seen = false;
  for (uint32_t i = 0; i < b.out.n[0]; i++) {
    const ut_txv_oracle_pkt& pkt = b.out.pkt[0][i];
    /* st20 rtp: row_offset at +18 of the 20 byte header */
    if (pkt.len && (Be16(pkt.data + kRtpOff + 18) & kContinuation)) seen = true;
  }
  EXPECT_EQ(p.c.continuation, seen);
}

TEST_P(St20TxBuildOracleTest, MatchesTheGoldenDigest) {
  const Param& p = GetParam();
  const std::string key = std::string(p.c.name) + "/" + std::to_string(p.num_port);
  Build no_chain, chain;
  ASSERT_EQ(0, RunBuild(p.c.cfg, true, p.num_port, &no_chain));
  ASSERT_EQ(0, RunBuild(p.c.cfg, false, p.num_port, &chain));

  auto it = Goldens().find(key);
  if (it == Goldens().end()) {
    ADD_FAILURE() << "GOLDEN {\"" << key << "\", {0x" << std::hex << no_chain.Digest()
                  << "ULL, 0x" << chain.Digest() << "ULL}},";
    return;
  }
  EXPECT_EQ(it->second.no_chain, no_chain.Digest()) << key << " no chain";
  EXPECT_EQ(it->second.chain, chain.Digest()) << key << " chain";
}

std::vector<Param> Params() {
  std::vector<Param> v;
  for (const Case& c : Cases())
    for (int num_port : {1, 2}) v.push_back({c, num_port});
  return v;
}

std::vector<Param> FrameParams() {
  std::vector<Param> v;
  for (const Case& c : Cases())
    if (c.cfg.kind == UT_TXV_ORACLE_FRAME) v.push_back({c, 1});
  return v;
}

std::string ParamName(const ::testing::TestParamInfo<Param>& info) {
  return std::string(info.param.c.name) + "_" + std::to_string(info.param.num_port) +
         "Port";
}

INSTANTIATE_TEST_SUITE_P(Builders, St20TxBuildOracleTest, ::testing::ValuesIn(Params()),
                         ParamName);
INSTANTIATE_TEST_SUITE_P(Builders, St20TxBuildOracleFrameTest,
                         ::testing::ValuesIn(FrameParams()), ParamName);

}  // namespace
