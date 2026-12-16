/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The IP rules every TX validator applies to a redundant (two-port) session, at
 * create (*_ops_check) and at update_destination (st_tx_dest_info_check), and the port
 * rule of the session init (mt_build_port_map).
 */

#include <gtest/gtest.h>

#include <cerrno>
#include <cstring>
#include <string>
#include <tuple>

#include "session/st20_tx_harness.h"
#include "session/st30_tx_harness.h"
#include "session/st40_tx_harness.h"

extern "C" int st_tx_dest_info_check(struct st_tx_dest_info* dst, int num_ports);

namespace {

struct Validator {
  const char* name;
  int (*check)(const struct st_tx_dest_info* dst);
};

struct IpCase {
  const char* name;
  uint8_t ip[MTL_SESSION_PORT_MAX][MTL_IP_ADDR_LEN];
  int expect;
};

int st20_check(const struct st_tx_dest_info* dst) {
  return ut_txv_ops_check_dest(false, dst);
}

int st22_check(const struct st_tx_dest_info* dst) {
  return ut_txv_ops_check_dest(true, dst);
}

/* st_tx_dest_info_check() takes a non-const dst; copy to keep the Validator type */
int update_destination_check(const struct st_tx_dest_info* dst) {
  struct st_tx_dest_info copy = *dst;
  return st_tx_dest_info_check(&copy, MTL_SESSION_PORT_MAX);
}

class TxRedundantIpTest : public testing::TestWithParam<std::tuple<Validator, IpCase>> {};

TEST_P(TxRedundantIpTest, Check) {
  const Validator& v = std::get<0>(GetParam());
  const IpCase& c = std::get<1>(GetParam());
  struct st_tx_dest_info dst;

  memset(&dst, 0, sizeof(dst));
  memcpy(dst.dip_addr, c.ip, sizeof(dst.dip_addr));
  EXPECT_EQ(v.check(&dst), c.expect);
}

INSTANTIATE_TEST_SUITE_P(
    Rules, TxRedundantIpTest,
    testing::Combine(
        testing::Values(Validator{"St20", st20_check}, Validator{"St22", st22_check},
                        Validator{"St30", ut_txa30_ops_check_dest},
                        Validator{"St40", ut_txa_ops_check_dest},
                        Validator{"UpdateDestination", update_destination_check}),
        testing::Values(IpCase{"DistinctGroups", {{239, 1, 1, 1}, {239, 1, 1, 2}}, 0},
                        /* the two ports are two networks: each carries the group */
                        IpCase{"SameGroup", {{239, 1, 1, 1}, {239, 1, 1, 1}}, 0},
                        IpCase{"DistinctUnicast", {{10, 0, 0, 1}, {10, 0, 0, 2}}, 0},
                        /* one receiver address that both networks route to */
                        IpCase{"SameUnicast", {{10, 0, 0, 1}, {10, 0, 0, 1}}, 0},
                        IpCase{"ZeroR", {{239, 1, 1, 1}, {0, 0, 0, 0}}, -EINVAL})),
    [](const testing::TestParamInfo<std::tuple<Validator, IpCase>>& info) {
      return std::string(std::get<0>(info.param).name) + std::get<1>(info.param).name;
    });

/* the destination IPs may be the same, the MTL ports of the two legs may not */
class TxRedundantPortTest : public testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(0, ut_txv_init());
    ctx_ = ut_txv_create();
    ASSERT_NE(ctx_, nullptr);
  }
  void TearDown() override {
    ut_txv_destroy(ctx_);
  }
  ut_txv_ctx* ctx_ = nullptr;
};

TEST_F(TxRedundantPortTest, OnePortForBothLegsIsRefused) {
  EXPECT_EQ(ut_txv_init_ports(ctx_, "ut_txv_p0", "ut_txv_p0"), -EIO);
}

TEST_F(TxRedundantPortTest, TwoPortsForTheLegsAreTaken) {
  EXPECT_EQ(ut_txv_init_ports(ctx_, "ut_txv_p0", "ut_txv_p1"), 0);
}

}  // namespace
