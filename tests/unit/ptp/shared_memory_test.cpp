/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * MTL_FLAG_PTP_SHARED_MEMORY: the PTP time of a host page in an ivshmem device. The data
 * plane takes this time for each pacing epoch, so no read may give 0.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='PtpSharedMemory*'
 */

#include <gtest/gtest.h>

#include <cerrno>
#include <cstring>
#include <string>
#include <thread>

#include "mtl_api.h"
#include "ptp/ptp_harness.h"
#include "ptp/ptp_shared_memory_harness.h"

namespace {

constexpr uint64_t kPtpNs = 1796820000000000000ull;
constexpr uint64_t kGuestTsc = 1000000ull;
constexpr uint16_t kRedHat = 0x1af4;
constexpr uint16_t kIvshmem = 0x1110;
/* 5 ms, the refresh interval of the anchor of a thread, in ticks of 0.5 ns */
constexpr uint64_t kRefreshTsc = 10000000ull;

class PtpSharedMemoryReadTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_ptp_init(), 0);
    ut_ptp_shared_memory_page_init(&page_, kGuestTsc, kPtpNs);
    page_.ns_per_tsc = 0.5;
    shared_memory_ = ut_ptp_shared_memory_open_page(&page_);
    ASSERT_NE(shared_memory_, nullptr);
  }
  void TearDown() override {
    mt_ptp_shared_memory_close(shared_memory_);
  }
  struct mt_ptp_shared_memory_page page_;
  struct mt_ptp_shared_memory_ctx* shared_memory_ = nullptr;
};

TEST_F(PtpSharedMemoryReadTest, ExtrapolatesThePageByTheTsc) {
  EXPECT_EQ(ut_ptp_shared_memory_now_tsc(shared_memory_, kGuestTsc + 2000),
            kPtpNs + 1000);
  EXPECT_EQ(ut_ptp_shared_memory_now_tsc(shared_memory_, kGuestTsc + 6000),
            kPtpNs + 3000);
  EXPECT_EQ(ut_ptp_shared_memory_extrapolate(&page_, kGuestTsc - 1000), kPtpNs - 500);
  EXPECT_EQ(mt_ptp_shared_memory_take_fallbacks(shared_memory_), 0u);
}

TEST_F(PtpSharedMemoryReadTest, AWriterInProgressGivesTheLastGoodSample) {
  page_.seq = 3;
  page_.ptp_ns = 1; /* half written */
  EXPECT_EQ(ut_ptp_shared_memory_now_tsc(shared_memory_, kGuestTsc + 2000),
            kPtpNs + 1000);
  EXPECT_EQ(mt_ptp_shared_memory_take_fallbacks(shared_memory_), 1u);
  EXPECT_EQ(mt_ptp_shared_memory_take_fallbacks(shared_memory_), 0u);
}

TEST_F(PtpSharedMemoryReadTest, ABadHeaderGivesTheLastGoodSample) {
  page_.magic = 0;
  EXPECT_EQ(ut_ptp_shared_memory_now_tsc(shared_memory_, kGuestTsc + 2000),
            kPtpNs + 1000);
  page_.magic = MT_PTP_SHARED_MEMORY_MAGIC;
  page_.ns_per_tsc = 0.0;
  EXPECT_EQ(ut_ptp_shared_memory_now_tsc(shared_memory_, kGuestTsc + 2000 + kRefreshTsc),
            kPtpNs + 1000 + 5000000);
  EXPECT_EQ(mt_ptp_shared_memory_take_fallbacks(shared_memory_), 2u);
}

TEST_F(PtpSharedMemoryReadTest, TheLastGoodSampleIsTheNewestPage) {
  page_.seq = 4;
  page_.guest_tsc = kGuestTsc + 10000;
  page_.ptp_ns = kPtpNs + 7000;
  EXPECT_EQ(ut_ptp_shared_memory_now_tsc(shared_memory_, kGuestTsc + 10000),
            kPtpNs + 7000);
  page_.magic = 0;
  EXPECT_EQ(ut_ptp_shared_memory_now_tsc(shared_memory_, kGuestTsc + 12000),
            kPtpNs + 8000);
  /* a new thread has no anchor, so it can take only the last good sample */
  uint64_t new_thread_ns = 0;
  std::thread([&] {
    new_thread_ns = ut_ptp_shared_memory_now_tsc(shared_memory_, kGuestTsc + 12000);
  }).join();
  EXPECT_EQ(new_thread_ns, kPtpNs + 8000);
}

TEST_F(PtpSharedMemoryReadTest, AReadBeforeThePtpEpochIsNotZero) {
  page_.seq = 4;
  page_.ptp_ns = 1000;
  EXPECT_EQ(ut_ptp_shared_memory_now_tsc(shared_memory_, 0), 1000u);
}

/* the hot path reads the anchor of its thread, not the page that the host writes */
TEST_F(PtpSharedMemoryReadTest, ThePageIsReadAgainOnlyAfterTheRefreshInterval) {
  EXPECT_EQ(ut_ptp_shared_memory_now_tsc(shared_memory_, kGuestTsc + 2000),
            kPtpNs + 1000);
  page_.seq = 4;
  page_.ptp_ns = kPtpNs + 100000; /* the host servo moved its time 100 us ahead */
  EXPECT_EQ(ut_ptp_shared_memory_now_tsc(shared_memory_, kGuestTsc + 4000),
            kPtpNs + 2000);
  EXPECT_EQ(ut_ptp_shared_memory_now_tsc(shared_memory_, kGuestTsc + 2000 + kRefreshTsc),
            kPtpNs + 100000 + 1000 + 5000000);
}

TEST_F(PtpSharedMemoryReadTest, ABusyPageKeepsTheAnchorOfTheThread) {
  EXPECT_EQ(ut_ptp_shared_memory_now_tsc(shared_memory_, kGuestTsc + 2000),
            kPtpNs + 1000);
  page_.seq = 5;
  page_.ptp_ns = 1; /* half written */
  const uint64_t t = kGuestTsc + 2000 + kRefreshTsc;
  EXPECT_EQ(ut_ptp_shared_memory_now_tsc(shared_memory_, t), kPtpNs + 1000 + 5000000);
  EXPECT_EQ(ut_ptp_shared_memory_now_tsc(shared_memory_, t + 2000),
            kPtpNs + 2000 + 5000000);
  EXPECT_EQ(mt_ptp_shared_memory_take_fallbacks(shared_memory_), 1u)
      << "one failed refresh, not one per read";
}

TEST_F(PtpSharedMemoryReadTest, ARefreshDoesNotMoveTheTimeBack) {
  EXPECT_EQ(ut_ptp_shared_memory_now_tsc(shared_memory_, kGuestTsc), kPtpNs);
  const uint64_t before =
      ut_ptp_shared_memory_now_tsc(shared_memory_, kGuestTsc + kRefreshTsc - 2);
  ASSERT_EQ(before, kPtpNs + 5000000 - 1);
  page_.seq = 4;
  page_.ptp_ns = kPtpNs - 3000; /* the host servo moved its time 3 us back */
  EXPECT_GE(ut_ptp_shared_memory_now_tsc(shared_memory_, kGuestTsc + kRefreshTsc),
            before);
}

TEST_F(PtpSharedMemoryReadTest, AStepOfTheHostClockBackIsTaken) {
  EXPECT_EQ(ut_ptp_shared_memory_now_tsc(shared_memory_, kGuestTsc + 2000),
            kPtpNs + 1000);
  page_.seq = 4;
  page_.ptp_ns = kPtpNs - 1000000000ull; /* the host clock stepped 1 s back */
  EXPECT_EQ(ut_ptp_shared_memory_now_tsc(shared_memory_, kGuestTsc + 2000 + kRefreshTsc),
            kPtpNs - 1000000000ull + 1000 + 5000000);
}

TEST(PtpSharedMemoryOpenPageTest, RefusesAPageThatIsNotValid) {
  ASSERT_EQ(ut_ptp_init(), 0);
  struct mt_ptp_shared_memory_page pg;
  ut_ptp_shared_memory_page_init(&pg, kGuestTsc, kPtpNs);
  pg.magic = 0xdeadbeefull;
  EXPECT_EQ(ut_ptp_shared_memory_open_page(&pg), nullptr);
  ut_ptp_shared_memory_page_init(&pg, kGuestTsc, kPtpNs);
  pg.version = MT_PTP_SHARED_MEMORY_VERSION + 1;
  EXPECT_EQ(ut_ptp_shared_memory_open_page(&pg), nullptr);
  ut_ptp_shared_memory_page_init(&pg, kGuestTsc, kPtpNs);
  pg.ns_per_tsc = 10.0;
  EXPECT_EQ(ut_ptp_shared_memory_open_page(&pg), nullptr);
  ut_ptp_shared_memory_page_init(&pg, kGuestTsc, 0);
  EXPECT_EQ(ut_ptp_shared_memory_open_page(&pg), nullptr);
}

class PtpSharedMemoryTreeTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(ut_ptp_shared_memory_tree_create(), 0);
    ut_ptp_shared_memory_page_init(&page_, ut_ptp_shared_memory_tsc(), kPtpNs);
  }
  void TearDown() override {
    ut_ptp_shared_memory_tree_destroy();
  }
  struct mt_ptp_shared_memory_page page_;
};

TEST_F(PtpSharedMemoryTreeTest, OpenMapsBar2OfTheIvshmemDevice) {
  struct mt_ptp_shared_memory_page other = page_;
  other.ptp_ns = kPtpNs + 1;
  ASSERT_EQ(ut_ptp_shared_memory_tree_add("0000:00:04.0", 0x8086, kIvshmem, &other), 0);
  ASSERT_EQ(ut_ptp_shared_memory_tree_add("0000:00:05.0", kRedHat, kIvshmem, &page_), 0);

  struct mt_ptp_shared_memory_ctx* shared_memory = nullptr;
  ASSERT_EQ(mt_ptp_shared_memory_open(&shared_memory), 0);
  struct mt_ptp_shared_memory_page snap;
  ASSERT_TRUE(mt_ptp_shared_memory_snapshot(shared_memory, &snap));
  EXPECT_EQ(snap.ptp_ns, kPtpNs);
  EXPECT_GE(mt_ptp_shared_memory_now(shared_memory), kPtpNs);
  mt_ptp_shared_memory_close(shared_memory);
}

TEST_F(PtpSharedMemoryTreeTest, OpenSkipsAnIvshmemDeviceWithNoValidPage) {
  struct mt_ptp_shared_memory_page bad = page_;
  bad.magic = 0;
  ASSERT_EQ(ut_ptp_shared_memory_tree_add("0000:00:04.0", kRedHat, kIvshmem, &bad), 0);
  ASSERT_EQ(ut_ptp_shared_memory_tree_add("0000:00:05.0", kRedHat, kIvshmem, nullptr), 0);
  struct mt_ptp_shared_memory_ctx* shared_memory = nullptr;
  EXPECT_EQ(mt_ptp_shared_memory_open(&shared_memory), -ENODEV);
}

TEST_F(PtpSharedMemoryTreeTest, OpenTakesAPageThatTheHostWritesDuringTheOpen) {
  ASSERT_EQ(ut_ptp_shared_memory_tree_add("0000:00:05.0", kRedHat, kIvshmem, &page_), 0);
  ut_ptp_shared_memory_host_write_after_tsc("0000:00:05.0", &page_);
  struct mt_ptp_shared_memory_ctx* shared_memory = nullptr;
  EXPECT_EQ(mt_ptp_shared_memory_open(&shared_memory), 0);
  mt_ptp_shared_memory_close(shared_memory);
}

TEST_F(PtpSharedMemoryTreeTest, OpenSkipsAnotherRedHatDevice) {
  ASSERT_EQ(ut_ptp_shared_memory_tree_add("0000:00:04.0", kRedHat, 0x1041, &page_), 0);
  struct mt_ptp_shared_memory_ctx* shared_memory = nullptr;
  EXPECT_EQ(mt_ptp_shared_memory_open(&shared_memory), -ENODEV);
}

class PtpSharedMemoryInitTest : public PtpSharedMemoryTreeTest {
 protected:
  void SetUp() override {
    PtpSharedMemoryTreeTest::SetUp();
    ASSERT_EQ(ut_ptp_init(), 0);
    ctx_ = ut_ptp_create();
    ASSERT_NE(ctx_, nullptr);
  }
  void TearDown() override {
    ut_ptp_uinit(ctx_);
    ut_ptp_destroy(ctx_);
    PtpSharedMemoryTreeTest::TearDown();
  }
  void AddDevice() {
    ASSERT_EQ(ut_ptp_shared_memory_tree_add("0000:00:05.0", kRedHat, kIvshmem, &page_),
              0);
  }
  /* the host writes page_ again, with its guest_tsc moved by delta_ns */
  void MovePage(double delta_ns) {
    page_.seq += 2;
    page_.guest_tsc += (uint64_t)(int64_t)(delta_ns / page_.ns_per_tsc);
    ASSERT_EQ(ut_ptp_shared_memory_tree_write("0000:00:05.0", &page_), 0);
  }
  std::string StatLog() {
    ut_ptp_log_start();
    ut_ptp_stat_dump(ctx_);
    ut_ptp_log_stop();
    return ut_ptp_log_text();
  }
  ut_ptp_ctx* ctx_ = nullptr;
};

TEST_F(PtpSharedMemoryInitTest, ThePortTakesThePtpTimeOfThePage) {
  page_.locked = 1;
  page_.utc_offset = 37;
  AddDevice();
  ASSERT_EQ(ut_ptp_shared_memory_init(ctx_), 0);
  EXPECT_TRUE(ut_ptp_master_initialized(ctx_));
  EXPECT_TRUE(ut_ptp_locked(ctx_));
  uint64_t now = ut_ptp_time(ctx_);
  EXPECT_GE(now, kPtpNs);
  EXPECT_LT(now, kPtpNs + 1000000000ull);
  EXPECT_EQ(ut_ptp_wait_stable(ctx_), 0);
}

TEST_F(PtpSharedMemoryInitTest, NoDeviceFailsTheInit) {
  EXPECT_EQ(ut_ptp_shared_memory_init(ctx_), -ENODEV);
  EXPECT_FALSE(ut_ptp_has_shared_memory(ctx_));
}

TEST_F(PtpSharedMemoryInitTest, AnotherTimeSourceFailsTheInit) {
  AddDevice();
  ut_ptp_set_flags(ctx_, MTL_FLAG_PTP_SHARED_MEMORY | MTL_FLAG_PTP_SOURCE_TSC);
  EXPECT_EQ(ut_ptp_shared_memory_init(ctx_), -EINVAL);
  EXPECT_FALSE(ut_ptp_has_shared_memory(ctx_));
}

TEST_F(PtpSharedMemoryInitTest, TheBuiltInPtpFailsTheInit) {
  AddDevice();
  ut_ptp_set_flags(ctx_, MTL_FLAG_PTP_SHARED_MEMORY | MTL_FLAG_PTP_ENABLE);
  EXPECT_EQ(ut_ptp_shared_memory_init(ctx_), -EINVAL);
  EXPECT_FALSE(ut_ptp_has_shared_memory(ctx_));
}

TEST_F(PtpSharedMemoryInitTest, AUserPtpTimeFnFailsTheInit) {
  AddDevice();
  ut_ptp_set_flags(ctx_, MTL_FLAG_PTP_SHARED_MEMORY);
  ut_ptp_set_user_time_fn(ctx_);
  EXPECT_EQ(ut_ptp_shared_memory_init(ctx_), -EINVAL);
  EXPECT_FALSE(ut_ptp_has_shared_memory(ctx_));
}

/* other PFs and the host can use the PHC of a PF, so MTL does not set it to the page */
TEST_F(PtpSharedMemoryInitTest, OnlyAPfWithNicRxTimestampsWarnsAboutItsPhc) {
  AddDevice();
  for (bool pf : {false, true}) {
    SCOPED_TRACE(pf);
    ut_ptp_set_hw_rx_timestamp(ctx_, pf);
    ut_ptp_log_start();
    ASSERT_EQ(ut_ptp_shared_memory_init(ctx_), 0);
    ut_ptp_log_stop();
    std::string log = ut_ptp_log_text();
    EXPECT_EQ(log.find("does not sync the PHC") != std::string::npos, pf) << log;
    ut_ptp_uinit(ctx_);
  }
}

TEST_F(PtpSharedMemoryInitTest, ThePortParsesNoPtpMessage) {
  AddDevice();
  ASSERT_EQ(ut_ptp_shared_memory_init(ctx_), 0);
  uint8_t follow_up[44] = {0};
  follow_up[0] = 8; /* follow_up */
  follow_up[1] = 2;
  for (int i = 34; i < 44; i++) follow_up[i] = 1;
  ut_ptp_set_tx_pool(ctx_);
  ut_ptp_set_t2_sequence_id(ctx_, 0);
  EXPECT_EQ(ut_ptp_parse(ctx_, follow_up, sizeof(follow_up)), 0);
  EXPECT_EQ(ut_ptp_t1(ctx_), 0u);
}

TEST_F(PtpSharedMemoryInitTest, UinitClosesThePage) {
  AddDevice();
  ASSERT_EQ(ut_ptp_shared_memory_init(ctx_), 0);
  ut_ptp_uinit(ctx_);
  EXPECT_FALSE(ut_ptp_has_shared_memory(ctx_));
}

/* The ports of one mtl_init() share one map of the ivshmem device: a NetUIO handle that
 * one port closes can unmap the page that another port still reads. */
class PtpSharedMemoryPortsTest : public PtpSharedMemoryInitTest {
 protected:
  void TearDown() override {
    for (int port = MTL_PORT_P + 1; port < MTL_PORT_MAX; port++)
      ut_ptp_uinit_port(ctx_, port);
    PtpSharedMemoryInitTest::TearDown();
  }
  void InitPorts(int num_ports) {
    for (int port = 0; port < num_ports; port++)
      ASSERT_EQ(ut_ptp_shared_memory_init_port(ctx_, port), 0) << port;
  }
};

/* The fallbacks count the refreshes of the one map of the instance, not of a port. */
TEST_F(PtpSharedMemoryPortsTest, OnlyPort0ReportsTheFallbacksOfTheInstance) {
  AddDevice();
  InitPorts(2);
  ut_ptp_log_start();
  ut_ptp_stat_dump_port(ctx_, 1);
  ut_ptp_log_stop();
  std::string port1 = ut_ptp_log_text();
  ut_ptp_log_start();
  ut_ptp_stat_dump_port(ctx_, 0);
  ut_ptp_log_stop();
  std::string port0 = ut_ptp_log_text();

  EXPECT_NE(port1.find("PTP(1): shared memory gm_offset"), std::string::npos) << port1;
  EXPECT_EQ(port1.find("fallbacks"), std::string::npos) << port1;
  EXPECT_NE(port0.find("PTP(0): shared memory fallbacks 0, all ports"), std::string::npos)
      << port0;
}

TEST_F(PtpSharedMemoryPortsTest, OnePortOpensTheDeviceOnce) {
  AddDevice();
  InitPorts(1);
  EXPECT_EQ(ut_ptp_shared_memory_opens(), 1);
}

TEST_F(PtpSharedMemoryPortsTest, TwoPortsOpenTheDeviceOnce) {
  AddDevice();
  InitPorts(2);
  EXPECT_EQ(ut_ptp_shared_memory_opens(), 1);
  EXPECT_EQ(ut_ptp_shared_memory_of_port(ctx_, 1), ut_ptp_shared_memory_of_port(ctx_, 0));
}

TEST_F(PtpSharedMemoryPortsTest, EachPortOfAllPortsUsesTheOneMap) {
  AddDevice();
  InitPorts(MTL_PORT_MAX);
  EXPECT_EQ(ut_ptp_shared_memory_opens(), 1);
  for (int port = 1; port < MTL_PORT_MAX; port++)
    EXPECT_EQ(ut_ptp_shared_memory_of_port(ctx_, port),
              ut_ptp_shared_memory_of_port(ctx_, 0))
        << port;
}

TEST_F(PtpSharedMemoryPortsTest, APortKeepsThePageWhenAnotherPortStops) {
  AddDevice();
  InitPorts(2);
  ut_ptp_uinit_port(ctx_, 0);
  EXPECT_EQ(ut_ptp_shared_memory_closes(), 0);
  EXPECT_FALSE(ut_ptp_has_shared_memory(ctx_));
  EXPECT_GE(ut_ptp_time_of_port(ctx_, 1), kPtpNs);
}

TEST_F(PtpSharedMemoryPortsTest, TheLastPortClosesTheDeviceOnce) {
  AddDevice();
  InitPorts(MTL_PORT_MAX);
  for (int port = 0; port < MTL_PORT_MAX; port++) ut_ptp_uinit_port(ctx_, port);
  EXPECT_EQ(ut_ptp_shared_memory_closes(), 1);
  EXPECT_EQ(ut_ptp_shared_memory_of_port(ctx_, MTL_PORT_MAX - 1), nullptr);
}

TEST_F(PtpSharedMemoryPortsTest, AnInitAfterTheUinitOpensTheDeviceAgain) {
  AddDevice();
  InitPorts(2);
  ut_ptp_uinit_port(ctx_, 0);
  ut_ptp_uinit_port(ctx_, 1);
  InitPorts(2);
  EXPECT_EQ(ut_ptp_shared_memory_opens(), 2);
  EXPECT_EQ(ut_ptp_shared_memory_closes(), 1);
}

TEST_F(PtpSharedMemoryPortsTest, ASecondInstanceHasItsOwnMap) {
  AddDevice();
  ut_ptp_ctx* other = ut_ptp_create();
  ASSERT_NE(other, nullptr);
  InitPorts(2);
  ASSERT_EQ(ut_ptp_shared_memory_init_port(other, 0), 0);

  EXPECT_EQ(ut_ptp_shared_memory_opens(), 2);
  EXPECT_NE(ut_ptp_shared_memory_of_port(other, 0),
            ut_ptp_shared_memory_of_port(ctx_, 0));
  ut_ptp_uinit_port(other, 0);
  EXPECT_EQ(ut_ptp_shared_memory_closes(), 1);
  EXPECT_GE(ut_ptp_time_of_port(ctx_, 1), kPtpNs);
  ut_ptp_destroy(other);
}

TEST_F(PtpSharedMemoryPortsTest, AFailedOpenKeepsNoMap) {
  EXPECT_EQ(ut_ptp_shared_memory_init_port(ctx_, 0), -ENODEV);
  EXPECT_EQ(ut_ptp_shared_memory_of_port(ctx_, 0), nullptr);
  ut_ptp_uinit_port(ctx_, 0);
  EXPECT_EQ(ut_ptp_shared_memory_closes(), 0);

  AddDevice();
  InitPorts(2);
  EXPECT_EQ(ut_ptp_shared_memory_opens(), 2);
  ut_ptp_uinit_port(ctx_, 0);
  ut_ptp_uinit_port(ctx_, 1);
  EXPECT_EQ(ut_ptp_shared_memory_closes(), 1);
}

TEST_F(PtpSharedMemoryInitTest, StatGivesThePageValues) {
  page_.locked = 1;
  page_.gm_offset_ns = -12;
  page_.path_delay_ns = 1417;
  AddDevice();
  ASSERT_EQ(ut_ptp_shared_memory_init(ctx_), 0);
  std::string log = StatLog();
  EXPECT_NE(log.find("gm_offset -12, path_delay 1417"), std::string::npos) << log;
  EXPECT_EQ(log.find("cnt"), std::string::npos) << log;
  EXPECT_TRUE(ut_ptp_locked(ctx_));
}

TEST_F(PtpSharedMemoryInitTest, StatClearsLockedOnAStalePage) {
  page_.locked = 1;
  AddDevice();
  ASSERT_EQ(ut_ptp_shared_memory_init(ctx_), 0);
  ASSERT_TRUE(ut_ptp_locked(ctx_));
  MovePage(-2e9);
  std::string log = StatLog();
  EXPECT_NE(log.find("ms old"), std::string::npos) << log;
  EXPECT_FALSE(ut_ptp_locked(ctx_));
}

TEST_F(PtpSharedMemoryInitTest, StatClearsLockedOnAPageAheadOfTheTsc) {
  page_.locked = 1;
  AddDevice();
  ASSERT_EQ(ut_ptp_shared_memory_init(ctx_), 0);
  ASSERT_TRUE(ut_ptp_locked(ctx_));
  MovePage(3600e9);
  std::string log = StatLog();
  EXPECT_NE(log.find("ahead of the TSC"), std::string::npos) << log;
  EXPECT_FALSE(ut_ptp_locked(ctx_));
}

TEST_F(PtpSharedMemoryInitTest, StatClearsLockedOnAPageThatCannotBeRead) {
  page_.locked = 1;
  AddDevice();
  ASSERT_EQ(ut_ptp_shared_memory_init(ctx_), 0);
  ASSERT_TRUE(ut_ptp_locked(ctx_));
  page_.magic = 0;
  ASSERT_EQ(ut_ptp_shared_memory_tree_write("0000:00:05.0", &page_), 0);
  std::string log = StatLog();
  EXPECT_NE(log.find("page not readable"), std::string::npos) << log;
  EXPECT_FALSE(ut_ptp_locked(ctx_));
}

/* the guest TSC starts at 0 on each boot, so a page of an earlier boot is ahead of it */
TEST_F(PtpSharedMemoryInitTest, APageAheadOfTheTscFailsTheInit) {
  page_.locked = 1;
  page_.guest_tsc += (uint64_t)(3600e9 / page_.ns_per_tsc);
  AddDevice();
  EXPECT_EQ(ut_ptp_shared_memory_init(ctx_), -ENODEV);
  EXPECT_FALSE(ut_ptp_has_shared_memory(ctx_));
}

TEST_F(PtpSharedMemoryInitTest, AStalePageFailsTheInit) {
  page_.locked = 1;
  page_.guest_tsc -= (uint64_t)(2e9 / page_.ns_per_tsc);
  AddDevice();
  EXPECT_EQ(ut_ptp_shared_memory_init(ctx_), -ENODEV);
  EXPECT_FALSE(ut_ptp_has_shared_memory(ctx_));
}

}  // namespace
