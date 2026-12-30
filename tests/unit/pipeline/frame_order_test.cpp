/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The pipelines keep the order of the frames when the buffers come free in another order,
 * also while frames come in. st22p has more tests in st22p_frame_order_test.cpp.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='FrameOrder*'
 */

#include <gtest/gtest.h>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>

#include <chrono>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "pipeline/st20p_harness.h"
#include "pipeline/st20p_tx_harness.h"
#include "pipeline/st22p_harness.h"
#include "pipeline/st22p_tx_harness.h"
#include "pipeline/st30p_harness.h"
#include "pipeline/st30p_tx_harness.h"
#include "pipeline/st40p_harness.h"
#include "pipeline/st40p_tx_harness.h"

/* the frame that ST_OLDEST_FRAMEBUFF gives if frames 1 and 2 land in the first two slots
 * when its scan has just passed the first */
extern "C" int ut_oldest_framebuff_mid_scan(void);

namespace {

constexpr int kFrames = 3;
const std::vector<uint64_t> kInOrder{0, 1, 2, 3, 4, 5};

/* The app holds the second buffer while frames 3 and 4 take the others. Then it comes
 * free for frame 5, between those two. `process` runs before the app gets a frame. */
template <typename Receive, typename Process, typename Get, typename Put>
void CheckRx(Receive receive, Process process, Get get, Put put) {
  uint32_t next = 0;
  std::vector<uint64_t> got;
  decltype(get()) frames[kFrames];
  for (auto& frame : frames) {
    ASSERT_EQ(0, receive(next++));
    process();
    frame = get();
    ASSERT_NE(nullptr, frame);
    got.push_back(frame->timestamp);
  }
  for (int i : {0, 2, 1}) {
    ASSERT_EQ(0, put(frames[i]));
    ASSERT_EQ(0, receive(next++));
  }
  for (int i = 0; i < kFrames; i++) process();
  for (int i = 0; i < kFrames; i++) {
    auto frame = get();
    ASSERT_NE(nullptr, frame);
    got.push_back(frame->timestamp);
  }
  EXPECT_EQ(kInOrder, got);
}

/* The transport gives the buffers back in another order, too. `sent` has the frame that
 * each buffer held. */
template <typename Get, typename Put, typename Process, typename Next, typename Done>
void CheckTx(Get get, Put put, Process process, Next next_frame, Done done) {
  uint64_t next = 0;
  uint64_t held[kFrames];
  std::vector<uint64_t> sent;
  auto app = [&] {
    auto frame = get();
    ASSERT_NE(nullptr, frame.first);
    held[frame.second] = next++;
    ASSERT_EQ(0, put(frame.first));
  };
  uint16_t idx[kFrames];
  auto send = [&](uint16_t* to) {
    process();
    ASSERT_EQ(0, next_frame(to));
    sent.push_back(held[*to]);
  };
  for (int i = 0; i < kFrames; i++) app();
  for (auto& i : idx) send(&i);
  for (int i : {2, 0, 1}) {
    ASSERT_EQ(0, done(idx[i]));
    app();
  }
  for (auto& i : idx) send(&i);
  EXPECT_EQ(kInOrder, sent);
}

TEST(FrameOrderTest, OldestOfTwoThatComeDuringTheScan) {
  EXPECT_EQ(1, ut_oldest_framebuff_mid_scan());
}

/* Frames come back to back while another thread looks for the oldest one. The app holds
 * all buffers but the first and the last, so that a scan is long: it passes the first,
 * frame n lands there, and frame n + 1 lands in the last one, which the scan then finds.
 */
constexpr int kManyFrames = 512;
constexpr uint64_t kRaceFrames = 20000;
constexpr auto kRaceBudget = std::chrono::seconds(20);

/* `produce` puts a frame in, `consume` takes one and gives its number; false: none now */
template <typename Produce, typename Consume>
void CheckRace(uint64_t first, Produce produce, Consume consume) {
  const uint64_t end = first + kRaceFrames;
  const auto deadline = std::chrono::steady_clock::now() + kRaceBudget;
  auto late = [&] { return std::chrono::steady_clock::now() > deadline; };
  std::thread producer([&] {
    for (uint64_t n = first; n < end;) {
      if (produce(n))
        n++;
      else if (late())
        return;
      else
        std::this_thread::yield();
    }
  });
  /* it has the affinity of this thread, which the EAL pinned to one CPU */
  cpu_set_t next_cpu;
  CPU_ZERO(&next_cpu);
  CPU_SET((sched_getcpu() + 1) % sysconf(_SC_NPROCESSORS_ONLN), &next_cpu);
  pthread_setaffinity_np(producer.native_handle(), sizeof(next_cpu), &next_cpu);

  uint64_t taken = 0, swaps = 0, last = 0;
  while (taken < kRaceFrames && !late()) {
    uint64_t n;
    if (!consume(&n)) {
      std::this_thread::yield();
      continue;
    }
    if (n < last) swaps++;
    last = n;
    taken++;
  }
  producer.join();
  EXPECT_EQ(kRaceFrames, taken);
  EXPECT_EQ(0u, swaps);
}

template <typename Receive, typename Process, typename Get, typename Put>
void CheckRxRace(Receive receive, Process process, Get get, Put put) {
  std::vector<decltype(get())> frames;
  for (int i = 0; i < kManyFrames; i++) {
    ASSERT_EQ(0, receive(i));
    process();
    frames.push_back(get());
    ASSERT_NE(nullptr, frames.back());
  }
  ASSERT_EQ(0, put(frames.front()));
  ASSERT_EQ(0, put(frames.back()));
  CheckRace(
      kManyFrames, [&](uint64_t n) { return receive(n) == 0; },
      [&](uint64_t* n) {
        process();
        auto frame = get();
        if (!frame) return false;
        *n = frame->timestamp;
        return put(frame) == 0;
      });
}

template <typename Get, typename Put, typename Process, typename Next, typename Done>
void CheckTxRace(Get get, Put put, Process process, Next next_frame, Done done) {
  std::vector<uint64_t> held(kManyFrames);
  std::vector<decltype(get())> frames;
  for (int i = 0; i < kManyFrames; i++) {
    frames.push_back(get());
    ASSERT_NE(nullptr, frames.back().first);
  }
  for (const auto& frame : {frames.front(), frames.back()}) {
    ASSERT_EQ(0, put(frame.first));
    process();
    uint16_t idx;
    ASSERT_EQ(0, next_frame(&idx));
    ASSERT_EQ(0, done(idx));
  }
  CheckRace(
      1,
      [&](uint64_t n) {
        auto frame = get();
        if (!frame.first) return false;
        held[frame.second] = n;
        return put(frame.first) == 0;
      },
      [&](uint64_t* n) {
        process();
        uint16_t idx;
        if (next_frame(&idx) < 0) return false;
        *n = held[idx];
        return done(idx) == 0;
      });
}

enum class Convert { kNone, kInternal, kPlugin };

std::string ConvertName(const ::testing::TestParamInfo<Convert>& info) {
  if (info.param == Convert::kNone) return "None";
  return info.param == Convert::kInternal ? "Internal" : "Plugin";
}

class FrameOrderSt20pTest : public ::testing::TestWithParam<Convert> {};
class FrameOrderSt20pTxTest : public FrameOrderSt20pTest {};

TEST_P(FrameOrderSt20pTest, Rx) {
  ASSERT_EQ(0, ut20p_init());
  ut20p_ctx* ctx = ut20p_ctx_create(kFrames);
  ASSERT_NE(nullptr, ctx);
  if (GetParam() == Convert::kInternal) ut20p_ctx_set_internal_converter(ctx);
  if (GetParam() == Convert::kPlugin) ut20p_ctx_set_plugin_converter(ctx);
  CheckRx(
      [&](uint32_t t) { return ut20p_inject_frame(ctx, ST_FRAME_STATUS_COMPLETE, t); },
      [&] {
        if (GetParam() != Convert::kPlugin) return;
        struct st20_convert_frame_meta* meta = ut20p_convert_get_frame(ctx);
        ASSERT_NE(nullptr, meta);
        ASSERT_EQ(0, ut20p_convert_put_frame(ctx, meta, 0));
      },
      [&] { return ut20p_get_frame(ctx); },
      [&](struct st_frame* frame) { return ut20p_put_frame(ctx, frame); });
  ut20p_ctx_destroy(ctx);
}

TEST_P(FrameOrderSt20pTest, RxRace) {
  ASSERT_EQ(0, ut20p_init());
  ut20p_ctx* ctx = ut20p_ctx_create(kManyFrames);
  ASSERT_NE(nullptr, ctx);
  if (GetParam() == Convert::kInternal) ut20p_ctx_set_internal_converter(ctx);
  if (GetParam() == Convert::kPlugin) ut20p_ctx_set_plugin_converter(ctx);
  CheckRxRace(
      [&](uint32_t t) { return ut20p_inject_frame(ctx, ST_FRAME_STATUS_COMPLETE, t); },
      [&] {
        if (GetParam() != Convert::kPlugin) return;
        struct st20_convert_frame_meta* meta = ut20p_convert_get_frame(ctx);
        if (!meta) return;
        ASSERT_EQ(0, ut20p_convert_put_frame(ctx, meta, 0));
      },
      [&] { return ut20p_get_frame(ctx); },
      [&](struct st_frame* frame) { return ut20p_put_frame(ctx, frame); });
  ut20p_ctx_destroy(ctx);
}

TEST_P(FrameOrderSt20pTxTest, Tx) {
  ASSERT_EQ(0, ut20p_tx_init());
  ut20p_tx_ctx* ctx = ut20p_tx_ctx_create(kFrames);
  ASSERT_NE(nullptr, ctx);
  const bool plugin = GetParam() == Convert::kPlugin;
  if (plugin) ut20p_tx_ctx_set_plugin_converter(ctx);
  CheckTx(
      [&] {
        struct st_frame* frame = ut20p_tx_get_frame(ctx);
        return std::make_pair(frame, frame ? ut20p_tx_frame_idx(frame) : 0);
      },
      [&](struct st_frame* frame) {
        if (!plugin) return ut20p_tx_put_frame(ctx, frame);
        ut20p_tx_set_frame_ready(ctx, ut20p_tx_frame_idx(frame));
        return 0;
      },
      [&] {
        if (!plugin) return;
        struct st20_convert_frame_meta* meta = ut20p_tx_convert_get_frame(ctx);
        ASSERT_NE(nullptr, meta);
        meta->dst->data_size = 1; /* 0 is a failed conversion */
        ASSERT_EQ(0, ut20p_tx_convert_put_frame(ctx, meta, 0));
      },
      [&](uint16_t* idx) { return ut20p_tx_next_frame(ctx, idx); },
      [&](uint16_t idx) { return ut20p_tx_frame_done(ctx, idx); });
  ut20p_tx_ctx_destroy(ctx);
}

TEST_P(FrameOrderSt20pTxTest, TxRace) {
  ASSERT_EQ(0, ut20p_tx_init());
  ut20p_tx_ctx* ctx = ut20p_tx_ctx_create(kManyFrames);
  ASSERT_NE(nullptr, ctx);
  const bool plugin = GetParam() == Convert::kPlugin;
  if (plugin) ut20p_tx_ctx_set_plugin_converter(ctx);
  CheckTxRace(
      [&] {
        struct st_frame* frame = ut20p_tx_get_frame(ctx);
        return std::make_pair(frame, frame ? ut20p_tx_frame_idx(frame) : 0);
      },
      [&](struct st_frame* frame) {
        if (!plugin) return ut20p_tx_put_frame(ctx, frame);
        ut20p_tx_set_frame_ready(ctx, ut20p_tx_frame_idx(frame));
        return 0;
      },
      [&] {
        if (!plugin) return;
        struct st20_convert_frame_meta* meta = ut20p_tx_convert_get_frame(ctx);
        if (!meta) return;
        meta->dst->data_size = 1; /* 0 is a failed conversion */
        ASSERT_EQ(0, ut20p_tx_convert_put_frame(ctx, meta, 0));
      },
      [&](uint16_t* idx) { return ut20p_tx_next_frame(ctx, idx); },
      [&](uint16_t idx) { return ut20p_tx_frame_done(ctx, idx); });
  ut20p_tx_ctx_destroy(ctx);
}

/* the internal converter runs in put_frame, as without a converter */
INSTANTIATE_TEST_SUITE_P(Convert, FrameOrderSt20pTxTest,
                         ::testing::Values(Convert::kNone, Convert::kPlugin),
                         ConvertName);
INSTANTIATE_TEST_SUITE_P(Convert, FrameOrderSt20pTest,
                         ::testing::Values(Convert::kNone, Convert::kInternal,
                                           Convert::kPlugin),
                         ConvertName);

TEST(FrameOrderSt30pTest, Rx) {
  ASSERT_EQ(0, ut30p_init());
  ut30p_ctx* ctx = ut30p_ctx_create(kFrames);
  ASSERT_NE(nullptr, ctx);
  CheckRx(
      [&](uint32_t t) { return ut30p_inject_frame(ctx, ST_FRAME_STATUS_COMPLETE, t); },
      [] {}, [&] { return ut30p_get_frame(ctx); },
      [&](struct st30_frame* frame) { return ut30p_put_frame(ctx, frame); });
  ut30p_ctx_destroy(ctx);
}

TEST(FrameOrderSt30pTest, RxRace) {
  ASSERT_EQ(0, ut30p_init());
  ut30p_ctx* ctx = ut30p_ctx_create(kManyFrames);
  ASSERT_NE(nullptr, ctx);
  CheckRxRace(
      [&](uint32_t t) { return ut30p_inject_frame(ctx, ST_FRAME_STATUS_COMPLETE, t); },
      [] {}, [&] { return ut30p_get_frame(ctx); },
      [&](struct st30_frame* frame) { return ut30p_put_frame(ctx, frame); });
  ut30p_ctx_destroy(ctx);
}

TEST(FrameOrderSt30pTest, Tx) {
  ASSERT_EQ(0, ut30p_tx_init());
  ut30p_tx_ctx* ctx = ut30p_tx_ctx_create(kFrames);
  ASSERT_NE(nullptr, ctx);
  CheckTx(
      [&] {
        struct st30_frame* frame = ut30p_tx_get_frame(ctx);
        return std::make_pair(frame, frame ? ut30p_tx_frame_idx(frame) : 0);
      },
      [&](struct st30_frame* frame) { return ut30p_tx_put_frame(ctx, frame); }, [] {},
      [&](uint16_t* idx) { return ut30p_tx_next_frame(ctx, idx); },
      [&](uint16_t idx) { return ut30p_tx_frame_done(ctx, idx); });
  ut30p_tx_ctx_destroy(ctx);
}

TEST(FrameOrderSt30pTest, TxRace) {
  ASSERT_EQ(0, ut30p_tx_init());
  ut30p_tx_ctx* ctx = ut30p_tx_ctx_create(kManyFrames);
  ASSERT_NE(nullptr, ctx);
  CheckTxRace(
      [&] {
        struct st30_frame* frame = ut30p_tx_get_frame(ctx);
        return std::make_pair(frame, frame ? ut30p_tx_frame_idx(frame) : 0);
      },
      [&](struct st30_frame* frame) { return ut30p_tx_put_frame(ctx, frame); }, [] {},
      [&](uint16_t* idx) { return ut30p_tx_next_frame(ctx, idx); },
      [&](uint16_t idx) { return ut30p_tx_frame_done(ctx, idx); });
  ut30p_tx_ctx_destroy(ctx);
}

TEST(FrameOrderSt40pTest, Rx) {
  ASSERT_EQ(0, ut40p_init());
  ut40p_ctx* ctx = ut40p_ctx_create(kFrames);
  ASSERT_NE(nullptr, ctx);
  static uint8_t udw;
  CheckRx(
      [&](uint32_t t) {
        return ut40p_inject_frame(ctx, &udw, ST_FRAME_STATUS_COMPLETE, false, t);
      },
      [] {}, [&] { return ut40p_get_frame(ctx); },
      [&](struct st40_frame_info* frame) { return ut40p_put_frame(ctx, frame); });
  ut40p_ctx_destroy(ctx);
}

TEST(FrameOrderSt40pTest, RxRace) {
  ASSERT_EQ(0, ut40p_init());
  ut40p_ctx* ctx = ut40p_ctx_create(kManyFrames);
  ASSERT_NE(nullptr, ctx);
  static uint8_t udw;
  CheckRxRace(
      [&](uint32_t t) {
        return ut40p_inject_frame(ctx, &udw, ST_FRAME_STATUS_COMPLETE, false, t);
      },
      [] {}, [&] { return ut40p_get_frame(ctx); },
      [&](struct st40_frame_info* frame) { return ut40p_put_frame(ctx, frame); });
  ut40p_ctx_destroy(ctx);
}

TEST(FrameOrderSt40pTest, Tx) {
  ASSERT_EQ(0, ut40p_tx_init());
  ut40p_tx_ctx* ctx = ut40p_tx_ctx_create(kFrames);
  ASSERT_NE(nullptr, ctx);
  CheckTx(
      [&] {
        struct st40_frame_info* frame = ut40p_tx_get_frame(ctx);
        return std::make_pair(frame, frame ? ut40p_tx_frame_idx(frame) : 0);
      },
      [&](struct st40_frame_info* frame) { return ut40p_tx_put_frame(ctx, frame); },
      [] {}, [&](uint16_t* idx) { return ut40p_tx_next_frame(ctx, idx); },
      [&](uint16_t idx) { return ut40p_tx_frame_done(ctx, idx); });
  ut40p_tx_ctx_destroy(ctx);
}

TEST(FrameOrderSt40pTest, TxRace) {
  ASSERT_EQ(0, ut40p_tx_init());
  ut40p_tx_ctx* ctx = ut40p_tx_ctx_create(kManyFrames);
  ASSERT_NE(nullptr, ctx);
  CheckTxRace(
      [&] {
        struct st40_frame_info* frame = ut40p_tx_get_frame(ctx);
        return std::make_pair(frame, frame ? ut40p_tx_frame_idx(frame) : 0);
      },
      [&](struct st40_frame_info* frame) { return ut40p_tx_put_frame(ctx, frame); },
      [] {}, [&](uint16_t* idx) { return ut40p_tx_next_frame(ctx, idx); },
      [&](uint16_t idx) { return ut40p_tx_frame_done(ctx, idx); });
  ut40p_tx_ctx_destroy(ctx);
}

class FrameOrderSt22pTest : public ::testing::TestWithParam<bool> {};

TEST_P(FrameOrderSt22pTest, RxRace) {
  ASSERT_EQ(0, ut22p_init());
  ut22p_ctx* ctx = ut22p_ctx_create(kManyFrames);
  ASSERT_NE(nullptr, ctx);
  if (GetParam()) ut22p_ctx_set_decoder(ctx);
  CheckRxRace(
      [&](uint32_t t) { return ut22p_inject_frame(ctx, ST_FRAME_STATUS_COMPLETE, t); },
      [&] {
        if (!GetParam()) return;
        struct st22_decode_frame_meta* meta = ut22p_decode_get_meta(ctx);
        if (!meta) return;
        ASSERT_EQ(0, ut22p_decode_put_meta(ctx, meta));
      },
      [&] { return ut22p_get_frame(ctx); },
      [&](struct st_frame* frame) { return ut22p_put_frame(ctx, frame); });
  ut22p_ctx_destroy(ctx);
}

TEST_P(FrameOrderSt22pTest, TxRace) {
  ASSERT_EQ(0, ut22p_tx_init());
  ut22p_tx_ctx* ctx = ut22p_tx_ctx_create(kManyFrames);
  ASSERT_NE(nullptr, ctx);
  if (GetParam()) ut22p_tx_ctx_set_encoder(ctx);
  CheckTxRace(
      [&] {
        struct st_frame* frame = ut22p_tx_get_frame(ctx);
        return std::make_pair(frame, frame ? ut22p_tx_frame_idx(frame) : 0);
      },
      [&](struct st_frame* frame) { return ut22p_tx_put_frame(ctx, frame); },
      [&] {
        if (!GetParam()) return;
        struct st22_encode_frame_meta* meta = ut22p_tx_encode_get_meta(ctx);
        if (!meta) return;
        ASSERT_EQ(0, ut22p_tx_encode_put_meta(ctx, meta));
      },
      [&](uint16_t* idx) { return ut22p_tx_next_frame(ctx, idx); },
      [&](uint16_t idx) { return ut22p_tx_frame_done(ctx, idx); });
  ut22p_tx_ctx_destroy(ctx);
}

INSTANTIATE_TEST_SUITE_P(Codec, FrameOrderSt22pTest, ::testing::Bool(),
                         [](const auto& info) {
                           return info.param ? "Codec" : "NoCodec";
                         });

}  // namespace
