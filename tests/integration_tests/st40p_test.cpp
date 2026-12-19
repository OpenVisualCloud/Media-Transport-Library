/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2025 Intel Corporation
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <thread>
#include <vector>

#include "log.h"
#include "test_harness.hpp"
#include "tests.hpp"

/* st40_pipeline_api.h is not included by tests.hpp, pull it in for st40p + is_late */
#include <mtl/st40_pipeline_api.h>

#define ABORT_TEST_UDP_PORT (40000)
#define EPOCH_DROP_TEST_UDP_PORT (40100)
#define ST40P_TEST_PAYLOAD_TYPE (113)
#define FMD_TEST_UDP_PORT (40200)
#define FMD_TEST_PAYLOAD_TYPE (115)
#define FMD_TEST_DIT (0x2a5a5a)
#define FMD_TEST_PADDED(size) (((size) + 3) & ~3u)
/* 5 s at 59.94 fps is ~300 items, enough for a 10% rate check */
#define FMD_TEST_DURATION_S (5)

namespace {

using ScopedSt40pTx = mtl_test::ScopedHandle<st40p_tx_handle, st40p_tx_free>;
using ScopedSt40pRx = mtl_test::ScopedHandle<st40p_rx_handle, st40p_rx_free>;

struct St40pWorkerCfg {
  bool block_get = true;
  bool user_pacing = false;
  uint64_t user_pacing_base_tai = 0;
  uint64_t user_pacing_step_ns = 35ULL * static_cast<uint64_t>(NS_PER_MS);
  uint16_t udw_len = 0; /* 0 = minimal empty frame */
  bool fill_pattern = false;
  uint16_t did = 0x43;
  uint16_t sdid = 0x02;
  uint16_t line_number = 10;
  uint16_t hori_offset = 0;
  bool verify_meta_and_sha = false;
  uint32_t expect_rx_udw_buf_size = 0;
  std::atomic<bool>* rx_slot_addr_matched = nullptr;
};

struct St40pAvailCtx {
  tests_context* ctx = nullptr;
  std::atomic<int> avail_cnt{0};
};

int test_st40p_frame_available(void* priv) {
  auto* s = static_cast<tests_context*>(priv);
  std::unique_lock<std::mutex> lck(s->mtx);
  s->cv.notify_all();
  return 0;
}

int test_st40p_tx_frame_done(void* priv, struct st40_frame_info* fi) {
  auto* s = static_cast<tests_context*>(priv);
  if (!__atomic_load_n(&s->handle, __ATOMIC_ACQUIRE)) return -EIO;
  if (!fi || fi->status != ST_FRAME_STATUS_COMPLETE) {
    __atomic_fetch_add(&s->incomplete_frame_cnt, 1, __ATOMIC_RELAXED);
  }
  __atomic_fetch_add(&s->fb_send_done, 1, __ATOMIC_RELAXED);
  return 0;
}

int test_st40p_avail_cb(void* priv) {
  auto* ac = static_cast<St40pAvailCtx*>(priv);
  ac->avail_cnt.fetch_add(1, std::memory_order_relaxed);
  return test_st40p_frame_available(ac->ctx);
}

int test_st40p_avail_tx_frame_done(void* priv, struct st40_frame_info* fi) {
  auto* ac = static_cast<St40pAvailCtx*>(priv);
  return test_st40p_tx_frame_done(ac->ctx, fi);
}

struct st40p_tx_ops make_st40p_tx_ops(struct st_tests_context* ctx,
                                      tests_context* test_ctx, const char* name,
                                      uint16_t udp_port, bool block_get = true,
                                      bool redundant = false,
                                      bool mcast_single_port = false,
                                      uint32_t extra_flags = 0,
                                      uint32_t max_udw_buff_size = 1024) {
  struct st40p_tx_ops ops;
  memset(&ops, 0, sizeof(ops));
  ops.name = name;
  ops.priv = test_ctx;
  if (mcast_single_port) {
    ops.port.num_port = 1;
    memcpy(ops.port.dip_addr[MTL_SESSION_PORT_P], ctx->mcast_ip_addr[MTL_PORT_P],
           MTL_IP_ADDR_LEN);
    (void)snprintf(ops.port.port[MTL_SESSION_PORT_P], MTL_PORT_MAX_LEN, "%s",
                   ctx->para.port[MTL_PORT_P]);
    ops.port.udp_port[MTL_SESSION_PORT_P] = udp_port;
    ops.port.payload_type = ST40P_TEST_PAYLOAD_TYPE;
  } else {
    mtl_test::fill_tx_port(ops.port, ctx, udp_port, ST40P_TEST_PAYLOAD_TYPE, 0,
                           redundant);
  }
  ops.fps = ST_FPS_P59_94;
  ops.interlaced = false;
  ops.framebuff_cnt = test_ctx->fb_cnt;
  ops.max_udw_buff_size = max_udw_buff_size;
  ops.flags = (block_get ? ST40P_TX_FLAG_BLOCK_GET : 0) | extra_flags;
  if (!block_get) ops.notify_frame_available = test_st40p_frame_available;
  return ops;
}

struct st40p_rx_ops make_st40p_rx_ops(struct st_tests_context* ctx,
                                      tests_context* test_ctx, const char* name,
                                      uint16_t udp_port, bool block_get = true,
                                      bool redundant = false,
                                      bool mcast_single_port = false,
                                      uint32_t max_udw_buff_size = 1024) {
  struct st40p_rx_ops ops;
  memset(&ops, 0, sizeof(ops));
  ops.name = name;
  ops.priv = test_ctx;
  if (mcast_single_port) {
    ops.port.num_port = 1;
    memcpy(ops.port.ip_addr[MTL_SESSION_PORT_P], ctx->mcast_ip_addr[MTL_PORT_P],
           MTL_IP_ADDR_LEN);
    const enum mtl_port rx_port = (ctx->para.num_ports >= 2) ? MTL_PORT_R : MTL_PORT_P;
    (void)snprintf(ops.port.port[MTL_SESSION_PORT_P], MTL_PORT_MAX_LEN, "%s",
                   ctx->para.port[rx_port]);
    ops.port.udp_port[MTL_SESSION_PORT_P] = udp_port;
    ops.port.payload_type = ST40P_TEST_PAYLOAD_TYPE;
  } else {
    mtl_test::fill_rx_port(ops.port, ctx, udp_port, ST40P_TEST_PAYLOAD_TYPE, 0,
                           redundant);
  }
  ops.interlaced = false;
  ops.framebuff_cnt = test_ctx->fb_cnt;
  ops.max_udw_buff_size = max_udw_buff_size;
  ops.rtp_ring_size = 1024;
  ops.flags = block_get ? ST40P_RX_FLAG_BLOCK_GET : 0;
  if (!block_get) ops.notify_frame_available = test_st40p_frame_available;
  return ops;
}

void st40p_tx_ops_init(tests_context* st40, struct st40p_tx_ops* ops_tx) {
  *ops_tx = make_st40p_tx_ops(st40->ctx, st40, "st40p_test_tx",
                              ABORT_TEST_UDP_PORT + st40->idx, /*block_get=*/true,
                              /*redundant=*/false, /*mcast_single_port=*/true);
}

void st40p_rx_ops_init(tests_context* st40, struct st40p_rx_ops* ops_rx) {
  *ops_rx = make_st40p_rx_ops(st40->ctx, st40, "st40p_test_rx",
                              ABORT_TEST_UDP_PORT + st40->idx, /*block_get=*/true,
                              /*redundant=*/false, /*mcast_single_port=*/true);
}

void st40p_fmd_tx_mcast_ops_init(tests_context* st40, struct st40p_tx_ops* ops_tx) {
  st40p_tx_ops_init(st40, ops_tx);
  ops_tx->flags |= ST40P_TX_FLAG_FAST_METADATA;
  ops_tx->fmd_dit = FMD_TEST_DIT;
}

void st40p_fmd_rx_mcast_ops_init(tests_context* st40, struct st40p_rx_ops* ops_rx) {
  st40p_rx_ops_init(st40, ops_rx);
  ops_rx->flags |= ST40P_RX_FLAG_FAST_METADATA;
}

void st40p_tx_assert_cnt(int expect_cnt) {
  auto* ctx = st_test_ctx();
  struct st_var_info var;
  EXPECT_GE(st_get_var_info(ctx->handle, &var), 0);
  EXPECT_EQ(var.st40_tx_sessions_cnt, expect_cnt);
}

void st40p_rx_assert_cnt(int expect_cnt) {
  auto* ctx = st_test_ctx();
  struct st_var_info var;
  EXPECT_GE(st_get_var_info(ctx->handle, &var), 0);
  EXPECT_EQ(var.st40_rx_sessions_cnt, expect_cnt);
}

void st40p_tx_worker(tests_context* s, St40pWorkerCfg cfg) {
  auto handle = (st40p_tx_handle)__atomic_load_n(&s->handle, __ATOMIC_ACQUIRE);
  if (!handle) return;
  auto st = s->ctx->handle;
  uint64_t seq = 0;
  while (!s->stop) {
    auto* fi = st40p_tx_get_frame(handle);
    if (!fi) {
      if (!cfg.block_get) {
        std::unique_lock<std::mutex> lck(s->mtx);
        if (!s->stop) s->cv.wait_for(lck, std::chrono::milliseconds(10));
      }
      continue;
    }
    if (cfg.udw_len > 0 && fi->meta && fi->udw_buffer_size >= cfg.udw_len) {
      fi->meta_num = 1;
      memset(&fi->meta[0], 0, sizeof(fi->meta[0]));
      fi->meta[0].did = cfg.did;
      fi->meta[0].sdid = cfg.sdid;
      fi->meta[0].line_number = cfg.line_number;
      fi->meta[0].hori_offset = cfg.hori_offset;
      fi->meta[0].udw_offset = 0;
      fi->meta[0].udw_size = cfg.udw_len;
      if (cfg.fill_pattern && fi->udw_buff_addr) {
        for (uint16_t i = 0; i < cfg.udw_len; i++) {
          fi->udw_buff_addr[i] = static_cast<uint8_t>(0xA0 + i);
        }
      }
      fi->udw_buffer_fill = cfg.udw_len;
    } else {
      fi->meta_num = 0;
      fi->udw_buffer_fill = 0;
    }
    if (cfg.user_pacing) {
      fi->tfmt = ST10_TIMESTAMP_FMT_TAI;
      fi->timestamp =
          cfg.user_pacing_base_tai
              ? (cfg.user_pacing_base_tai + seq * cfg.user_pacing_step_ns)
              : (mtl_ptp_read_time(st) + static_cast<uint64_t>(20) * 1000 * 1000);
      seq++;
    }
    st40p_tx_put_frame(handle, fi);
    __atomic_fetch_add(&s->fb_send, 1, __ATOMIC_RELAXED);
  }
}

void st40p_rx_worker(tests_context* s, St40pWorkerCfg cfg) {
  auto handle = (st40p_rx_handle)__atomic_load_n(&s->handle, __ATOMIC_ACQUIRE);
  if (!handle) return;
  bool has_prev_rtp_ts = false;
  uint32_t prev_rtp_ts = 0;
  while (!s->stop) {
    auto* fi = st40p_rx_get_frame(handle);
    if (!fi) {
      if (!cfg.block_get) {
        std::unique_lock<std::mutex> lck(s->mtx);
        if (!s->stop) s->cv.wait_for(lck, std::chrono::milliseconds(10));
      }
      continue;
    }
    if (cfg.verify_meta_and_sha) {
      if (fi->status != ST_FRAME_STATUS_COMPLETE) {
        __atomic_fetch_add(&s->incomplete_frame_cnt, 1, __ATOMIC_RELAXED);
      }
      bool meta_ok =
          fi->meta != nullptr && fi->meta_num == 1 &&
          fi->udw_buffer_fill == cfg.udw_len && fi->meta[0].did == cfg.did &&
          fi->meta[0].sdid == cfg.sdid && fi->meta[0].line_number == cfg.line_number &&
          fi->meta[0].hori_offset == cfg.hori_offset &&
          fi->meta[0].udw_size == cfg.udw_len && fi->udw_buff_addr != nullptr &&
          fi->tfmt == ST10_TIMESTAMP_FMT_MEDIA_CLK &&
          fi->timestamp == fi->rtp_timestamp && fi->rtp_marker && fi->pkts_total >= 1u &&
          (!cfg.expect_rx_udw_buf_size ||
           fi->udw_buffer_size == cfg.expect_rx_udw_buf_size);
      if (has_prev_rtp_ts && static_cast<int32_t>(fi->rtp_timestamp - prev_rtp_ts) <= 0) {
        meta_ok = false;
      }
      prev_rtp_ts = fi->rtp_timestamp;
      has_prev_rtp_ts = true;
      if (!meta_ok) __atomic_fetch_add(&s->rx_meta_fail_cnt, 1, __ATOMIC_RELAXED);

      if (cfg.rx_slot_addr_matched && !cfg.rx_slot_addr_matched->load()) {
        for (int idx = 0; idx < s->fb_cnt; idx++) {
          if (st40p_rx_get_udw_buff_addr(handle, static_cast<uint16_t>(idx)) ==
              fi->udw_buff_addr) {
            cfg.rx_slot_addr_matched->store(true, std::memory_order_relaxed);
            break;
          }
        }
      }

      if (fi->udw_buff_addr && fi->udw_buffer_fill == cfg.udw_len) {
        unsigned char digest[SHA256_DIGEST_LENGTH];
        SHA256(fi->udw_buff_addr, cfg.udw_len, digest);
        bool matched = false;
        for (int i = 0; i < TEST_MAX_SHA_HIST_NUM; i++) {
          if (memcmp(digest, s->shas[i], SHA256_DIGEST_LENGTH) == 0) {
            matched = true;
            break;
          }
        }
        if (!matched) __atomic_fetch_add(&s->sha_fail_cnt, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&s->check_sha_frame_cnt, 1, __ATOMIC_RELAXED);
      }
    }
    st40p_rx_put_frame(handle, fi);
    __atomic_fetch_add(&s->fb_rec, 1, __ATOMIC_RELAXED);
  }
}

/* Compact RAII loopback pair; member declaration order guarantees strict reverse
 * teardown: workers -> mtl_stop -> handles -> contexts. */
struct St40pLoopback {
  mtl_test::ScopedContext tx_ctx;
  mtl_test::ScopedContext rx_ctx;
  St40pAvailCtx tx_avail_ctx;
  St40pAvailCtx rx_avail_ctx;
  ScopedSt40pTx tx;
  ScopedSt40pRx rx;
  mtl_test::ScopedMtlStart mtl;
  mtl_test::ScopedWorker tx_worker;
  mtl_test::ScopedWorker rx_worker;
  struct st40p_tx_ops ops_tx = {};
  struct st40p_rx_ops ops_rx = {};

  St40pLoopback(struct st_tests_context* ctx, uint16_t fb_cnt = 3, bool check_sha = false)
      : tx_ctx(mtl_test::make_context(ctx, 0, fb_cnt, check_sha)),
        rx_ctx(mtl_test::make_context(ctx, 0, fb_cnt, check_sha)),
        mtl(ctx->handle) {
  }

  void create(struct st_tests_context* ctx, uint16_t udp_port, const char* tag,
              bool block_get = true, bool redundant = false, uint32_t tx_max_udw = 1024,
              uint32_t rx_max_udw = 1024, bool notify_tx_done = false, bool fmd = false) {
    tx_avail_ctx.ctx = tx_ctx.get();
    rx_avail_ctx.ctx = rx_ctx.get();
    ops_tx = make_st40p_tx_ops(ctx, tx_ctx.get(), tag, udp_port, block_get, redundant,
                               /*mcast_single_port=*/false,
                               fmd ? ST40P_TX_FLAG_FAST_METADATA : 0, tx_max_udw);
    if (fmd) ops_tx.fmd_dit = FMD_TEST_DIT;
    if (!block_get) {
      ops_tx.priv = &tx_avail_ctx;
      ops_tx.notify_frame_available = test_st40p_avail_cb;
      if (notify_tx_done) ops_tx.notify_frame_done = test_st40p_avail_tx_frame_done;
    } else if (notify_tx_done) {
      ops_tx.notify_frame_done = test_st40p_tx_frame_done;
    }
    tx.reset(st40p_tx_create(ctx->handle, &ops_tx));
    ASSERT_TRUE(tx);
    if (block_get) {
      EXPECT_EQ(st40p_tx_set_block_timeout(tx.get(), NS_PER_S), 0);
    }
    __atomic_store_n(&tx_ctx->handle, tx.get(), __ATOMIC_RELEASE);

    ops_rx = make_st40p_rx_ops(ctx, rx_ctx.get(), tag, udp_port, block_get, redundant,
                               /*mcast_single_port=*/false, rx_max_udw);
    if (fmd) ops_rx.flags |= ST40P_RX_FLAG_FAST_METADATA;
    if (!block_get) {
      ops_rx.priv = &rx_avail_ctx;
      ops_rx.notify_frame_available = test_st40p_avail_cb;
    }
    rx.reset(st40p_rx_create(ctx->handle, &ops_rx));
    ASSERT_TRUE(rx);
    if (block_get) {
      EXPECT_EQ(st40p_rx_set_block_timeout(rx.get(), NS_PER_S), 0);
    }
    __atomic_store_n(&rx_ctx->handle, rx.get(), __ATOMIC_RELEASE);
  }

  void start_workers(const St40pWorkerCfg& cfg, bool with_rx = true) {
    std::function<void()> tx_wake =
        cfg.block_get
            ? std::function<void()>([h = tx.get()]() { st40p_tx_wake_block(h); })
            : nullptr;
    tx_worker = mtl_test::ScopedWorker(tx_ctx.get(),
                                       std::thread(st40p_tx_worker, tx_ctx.get(), cfg),
                                       std::move(tx_wake));
    if (with_rx) {
      std::function<void()> rx_wake =
          cfg.block_get
              ? std::function<void()>([h = rx.get()]() { st40p_rx_wake_block(h); })
              : nullptr;
      rx_worker = mtl_test::ScopedWorker(rx_ctx.get(),
                                         std::thread(st40p_rx_worker, rx_ctx.get(), cfg),
                                         std::move(rx_wake));
    }
  }

  void stop_all() {
    tx_worker.stop();
    rx_worker.stop();
    EXPECT_GE(mtl.stop(), 0);
  }
};

void st40p_tx_epoch_drop_test(bool user_pacing) {
  auto ctx = st_test_ctx();
  auto st = ctx->handle;
  auto test_ctx = mtl_test::make_context(ctx, 0, 3);

  struct UserTsDoneCtx {
    uint64_t base_tai = 0;
    uint64_t step_ns = 35ULL * static_cast<uint64_t>(NS_PER_MS);
    std::atomic<uint64_t> done_seq{0};
    std::atomic<int> rtp_ts_mismatch{0};
  } done_ctx;

  uint32_t extra_flags =
      user_pacing ? (ST40P_TX_FLAG_USER_PACING | ST40P_TX_FLAG_USER_TIMESTAMP) : 0;
  auto ops_tx =
      make_st40p_tx_ops(ctx, test_ctx.get(), "st40p_epoch_drop_test",
                        EPOCH_DROP_TEST_UDP_PORT, /*block_get=*/true,
                        /*redundant=*/false, /*mcast_single_port=*/true, extra_flags);
  if (user_pacing) {
    ops_tx.priv = &done_ctx;
    ops_tx.notify_frame_done = [](void* priv, struct st40_frame_info* fi) -> int {
      auto* p = static_cast<UserTsDoneCtx*>(priv);
      const uint64_t seq = p->done_seq.fetch_add(1, std::memory_order_acq_rel);
      const uint64_t expect_tai = p->base_tai + seq * p->step_ns;
      const uint32_t expect_rtp = st10_tai_to_media_clk(expect_tai, 90000);
      if (!fi || fi->rtp_timestamp != expect_rtp) {
        p->rtp_ts_mismatch.fetch_add(1, std::memory_order_relaxed);
      }
      return 0;
    };
  }

  ScopedSt40pTx tx_handle;
  mtl_test::ScopedMtlStart mtl_run(st);
  EXPECT_GE(mtl_run.start(), 0);

  if (user_pacing) {
    done_ctx.base_tai = mtl_ptp_read_time(st) + 60ULL * static_cast<uint64_t>(NS_PER_MS);
  }

  tx_handle.reset(st40p_tx_create(st, &ops_tx));
  ASSERT_TRUE(tx_handle);
  EXPECT_EQ(st40p_tx_set_block_timeout(tx_handle.get(), NS_PER_S), 0);
  __atomic_store_n(&test_ctx->handle, tx_handle.get(), __ATOMIC_RELEASE);

  St40pWorkerCfg cfg;
  cfg.user_pacing = user_pacing;
  if (user_pacing) {
    cfg.user_pacing_base_tai = done_ctx.base_tai;
    cfg.user_pacing_step_ns = done_ctx.step_ns;
  }
  const uint64_t t_start = st_test_get_monotonic_time();
  mtl_test::ScopedWorker tx_worker(test_ctx.get(),
                                   std::thread(st40p_tx_worker, test_ctx.get(), cfg),
                                   [h = tx_handle.get()]() { st40p_tx_wake_block(h); });

  if (user_pacing) {
    EXPECT_TRUE(mtl_test::wait_until(
        [&]() {
          struct st40_tx_user_stats st_now;
          return st40p_tx_get_session_stats(tx_handle.get(), &st_now) >= 0 &&
                 st_now.common.stat_frames_sent >= 15u &&
                 done_ctx.done_seq.load(std::memory_order_acquire) >= 15u;
        },
        6000));
  } else {
    /* Wait for >= 60 paced frames (~1.0 s at 59.94 fps) to verify zero epoch drops. */
    std::vector<tests_context*> tx_ctxs = {test_ctx.get()};
    EXPECT_TRUE(mtl_test::wait_for_all(tx_ctxs, mtl_test::tx_frames, 60, 6000));
  }
  const uint64_t elapsed_ms =
      (st_test_get_monotonic_time() - t_start) / static_cast<uint64_t>(NS_PER_MS);

  tx_worker.stop();
  EXPECT_GE(mtl_run.stop(), 0);

  struct st40_tx_user_stats stats;
  EXPECT_GE(st40p_tx_get_session_stats(tx_handle.get(), &stats), 0);
  EXPECT_GT(mtl_test::tx_frames(test_ctx.get()), 0);
  if (!user_pacing) {
    EXPECT_EQ(stats.common.stat_epoch_drop, 0u);
  } else {
    /* Under ST40P_TX_FLAG_USER_PACING, tx_ancillary_calc_epoch returns early before
     * stat_epoch_drop; verify real pacing via done_seq, rtp_timestamp, and elapsed_ms. */
    EXPECT_GE(stats.common.stat_frames_sent, 15u);
    EXPECT_GE(done_ctx.done_seq.load(std::memory_order_acquire), 15u);
    EXPECT_EQ(done_ctx.rtp_ts_mismatch.load(std::memory_order_relaxed), 0);
    EXPECT_EQ(stats.common.stat_error_user_timestamp, 0u);
    EXPECT_EQ(stats.common.stat_epoch_mismatch, 0u);
    EXPECT_GE(elapsed_ms, 420u)
        << "15 user-paced frames at 35ms spacing should take >= 420ms";
  }
}

template <typename Ops, typename Handle, Handle (*CreateFn)(mtl_handle, Ops*),
          int (*FreeFn)(Handle), typename InitFn>
void expect_st40p_create_fails(
    InitFn ops_init,
    std::initializer_list<std::pair<const char*, std::function<void(Ops&)>>> cases) {
  auto* ctx = st_test_ctx();
  mtl_handle st = ctx->handle;
  auto test_ctx = mtl_test::make_context(ctx, 0, 2);
  Ops base;
  ops_init(test_ctx.get(), &base);

  EXPECT_EQ(CreateFn(st, nullptr), nullptr);
  EXPECT_EQ(CreateFn(nullptr, &base), nullptr);
  for (const auto& [label, mutate] : cases) {
    Ops ops = base;
    mutate(ops);
    EXPECT_FALSE(
        static_cast<bool>(mtl_test::ScopedHandle<Handle, FreeFn>(CreateFn(st, &ops))))
        << label;
  }
}

} /* namespace */

MTL_MARK(St40p, put_frame_abort, "st40p_tx,st40p_rx", "ST40P_BASE,PUT_FRAME_ABORT",
         "api_contract,negative,stats",
         "Abort TX and RX st40p frames, reject double-abort, and verify dropped stats "
         "with zero frames sent before normal streaming.");
TEST(St40p, put_frame_abort) {
  auto ctx = st_test_ctx();
  MTL_TEST_REQUIRE_PORTS(ctx, 2);

  constexpr uint64_t kFbCnt = 3;
  St40pLoopback lb(ctx, static_cast<uint16_t>(kFbCnt));
  ASSERT_NO_FATAL_FAILURE(lb.create(ctx, ABORT_TEST_UDP_PORT + 14, "st40p_abort"));

  /* Acquire and abort kFbCnt + 1 TX frames before starting MTL; double-abort must fail.
   */
  for (uint64_t i = 0; i < kFbCnt + 1; i++) {
    struct st40_frame_info* tx_fi = st40p_tx_get_frame(lb.tx.get());
    ASSERT_NE(tx_fi, nullptr) << "TX get_frame failed at iteration " << i;
    EXPECT_EQ(st40p_tx_put_frame_abort(lb.tx.get(), tx_fi), 0);
    EXPECT_LT(st40p_tx_put_frame_abort(lb.tx.get(), tx_fi), 0);
  }

  struct st40_tx_user_stats tx_stats;
  struct st40_rx_user_stats rx_stats;
  memset(&tx_stats, 0, sizeof(tx_stats));
  memset(&rx_stats, 0, sizeof(rx_stats));
  EXPECT_EQ(st40p_tx_get_session_stats(lb.tx.get(), &tx_stats), 0);
  EXPECT_EQ(tx_stats.common.stat_frames_dropped, kFbCnt + 1);

  /* Start MTL briefly without calling st40p_tx_put_frame; aborted frames must not send.
   */
  EXPECT_GE(lb.mtl.start(), 0);
  st_usleep(150 * 1000);
  EXPECT_GE(lb.mtl.stop(), 0);

  EXPECT_EQ(st40p_tx_get_session_stats(lb.tx.get(), &tx_stats), 0);
  EXPECT_EQ(st40p_rx_get_session_stats(lb.rx.get(), &rx_stats), 0);
  EXPECT_EQ(tx_stats.common.stat_frames_sent, 0u);
  EXPECT_EQ(rx_stats.common.stat_frames_received, 0u);

  /* Stream normal frames from TX to RX, then acquire and abort kFbCnt * 2 RX frames. */
  St40pWorkerCfg cfg;
  lb.start_workers(cfg, /*with_rx=*/false);
  EXPECT_GE(lb.mtl.start(), 0);
  std::vector<tests_context*> tx_ctxs = {lb.tx_ctx.get()};
  EXPECT_TRUE(mtl_test::wait_for_all(tx_ctxs, mtl_test::tx_frames, 15, 5000));

  for (uint64_t i = 0; i < kFbCnt * 2; i++) {
    struct st40_frame_info* rx_fi = st40p_rx_get_frame(lb.rx.get());
    ASSERT_NE(rx_fi, nullptr) << "RX get_frame failed at iteration " << i;
    EXPECT_EQ(st40p_rx_put_frame_abort(lb.rx.get(), rx_fi), 0);
    EXPECT_LT(st40p_rx_put_frame_abort(lb.rx.get(), rx_fi), 0);
  }

  lb.stop_all();
}

MTL_MARK(St40p, frame_is_late, "st40p_tx", "ST40P_BASE,DROP_WHEN_LATE",
         "api_contract,timing",
         "Verify st40_frame_is_late returns true for past TAI timestamps and false for "
         "future TAI or media-clock timestamps.");
TEST(St40p, frame_is_late) {
  auto st = st_test_ctx()->handle;
  struct st40_frame_info frame_info;
  memset(&frame_info, 0, sizeof(frame_info));
  frame_info.tfmt = ST10_TIMESTAMP_FMT_TAI;
  const uint64_t now = mtl_ptp_read_time(st);
  frame_info.timestamp = now - NS_PER_S;
  EXPECT_TRUE(st40_frame_is_late(st, &frame_info));

  frame_info.timestamp = now + (uint64_t)10 * NS_PER_S;
  EXPECT_FALSE(st40_frame_is_late(st, &frame_info));

  frame_info.tfmt = ST10_TIMESTAMP_FMT_MEDIA_CLK;
  frame_info.timestamp = 0;
  EXPECT_FALSE(st40_frame_is_late(st, &frame_info));
}

/* Verify redundant TX and RX port stats for st40p ancillary sessions (requires 4 ports).
 */
MTL_MARK(St40p, redundant_stats, "st40p_tx,st40p_rx", "ST40P_BASE,REDUNDANT",
         "stats,wire_counters",
         "Loop back a redundant 4-port st40p 59.94 fps session and verify balanced P/R "
         "port stats, redundant packets, and zero corruption.");
MTL_NEEDS(St40p, redundant_stats, "cross_pf_quad");
TEST(St40p, redundant_stats) {
  auto ctx = st_test_ctx();
  MTL_TEST_REQUIRE_PORTS(ctx, 4);

  St40pLoopback lb(ctx);
  ASSERT_NO_FATAL_FAILURE(lb.create(ctx, ABORT_TEST_UDP_PORT + 100, "st40p_redundant",
                                    /*block_get=*/true, /*redundant=*/true));
  lb.start_workers(St40pWorkerCfg{});

  EXPECT_GE(lb.mtl.start(), 0);
  /* Wait until both redundant RX legs carry traffic, then receive >= 50 frames
   * (~0.83 s at 59.94 fps) to stabilize port byte balance. */
  EXPECT_TRUE(mtl_test::wait_until(
      [&]() {
        struct st40_rx_user_stats st_rx;
        return st40p_rx_get_session_stats(lb.rx.get(), &st_rx) >= 0 &&
               st_rx.common.port[MTL_SESSION_PORT_P].bytes > 0 &&
               st_rx.common.port[MTL_SESSION_PORT_R].bytes > 0;
      },
      6000));
  int rx_base = mtl_test::rx_frames(lb.rx_ctx.get());
  EXPECT_TRUE(mtl_test::wait_until(
      [&]() { return mtl_test::rx_frames(lb.rx_ctx.get()) - rx_base >= 50; }, 6000));
  lb.stop_all();

  struct st40_tx_user_stats tx_stats;
  struct st40_rx_user_stats rx_stats;
  EXPECT_GE(st40p_tx_get_session_stats(lb.tx.get(), &tx_stats), 0);
  EXPECT_GE(st40p_rx_get_session_stats(lb.rx.get(), &rx_stats), 0);
  mtl_test::expect_redundant_port_stats(tx_stats, rx_stats, /*check_tx_packets=*/true);
  EXPECT_GT(mtl_test::rx_frames(lb.rx_ctx.get()), 0);
  EXPECT_GT(rx_stats.common.stat_pkts_redundant, 0u);
  EXPECT_EQ(rx_stats.common.stat_frames_corrupted, 0u);
}

MTL_MARK(St40p, tx_no_epoch_drop, "st40p_tx", "ST40P_BASE", "lifecycle,stats,pacing",
         "Create a blocking st40p TX session after mtl_start, send 60 frames at 59.94 "
         "fps, and verify zero epoch drops.");
TEST(St40p, tx_no_epoch_drop) {
  st40p_tx_epoch_drop_test(false);
}
MTL_MARK(St40p, tx_user_pacing_no_epoch_drop, "st40p_tx", "ST40P_BASE,USER_PACING",
         "lifecycle,pacing,timing,stats",
         "Create a user-paced st40p TX session after mtl_start at 35ms TAI spacing and "
         "verify RTP timestamps, elapsed time, and stats.");
TEST(St40p, tx_user_pacing_no_epoch_drop) {
  st40p_tx_epoch_drop_test(true);
}

static void st40p_session_stats_reset_test(bool fmd) {
  auto ctx = st_test_ctx();
  MTL_TEST_REQUIRE_PORTS(ctx, 2);

  St40pLoopback lb(ctx);
  ASSERT_NO_FATAL_FAILURE(lb.create(ctx, ABORT_TEST_UDP_PORT + 24, "st40p_stats",
                                    /*block_get=*/true, /*redundant=*/false, 1024, 1024,
                                    /*notify_tx_done=*/false, fmd));
  St40pWorkerCfg cfg;
  cfg.udw_len = 16;
  cfg.fill_pattern = true;
  lb.start_workers(cfg);

  EXPECT_GE(lb.mtl.start(), 0);
  EXPECT_TRUE(mtl_test::wait_until(
      [&]() { return mtl_test::rx_frames(lb.rx_ctx.get()) >= 15; }, 6000));
  lb.stop_all();
  /* Under --auto_start_stop, mtl_stop() is a no-op so up to kFbCnt queued frames
   * may still drain on the scheduler thread after tx_worker joins. */
  st_usleep(80 * 1000);

  struct st40_tx_user_stats tx_stats;
  struct st40_rx_user_stats rx_stats;
  ASSERT_GE(st40p_tx_get_session_stats(lb.tx.get(), &tx_stats), 0);
  EXPECT_GT(tx_stats.common.port[MTL_SESSION_PORT_P].packets, 0u);
  EXPECT_GT(tx_stats.common.port[MTL_SESSION_PORT_P].bytes, 0u);
  EXPECT_GT(tx_stats.common.port[MTL_SESSION_PORT_P].frames, 0u);
  EXPECT_GT(tx_stats.common.stat_frames_sent, 0u);
  EXPECT_GE(st40p_tx_reset_session_stats(lb.tx.get()), 0);
  ASSERT_GE(st40p_tx_get_session_stats(lb.tx.get(), &tx_stats), 0);
  EXPECT_EQ(tx_stats.common.port[MTL_SESSION_PORT_P].packets, 0u);
  EXPECT_EQ(tx_stats.common.port[MTL_SESSION_PORT_P].bytes, 0u);
  EXPECT_EQ(tx_stats.common.port[MTL_SESSION_PORT_P].frames, 0u);
  EXPECT_EQ(tx_stats.common.stat_frames_sent, 0u);
  EXPECT_EQ(tx_stats.common.stat_frames_dropped, 0u);

  EXPECT_LT(st40p_tx_get_session_stats(nullptr, &tx_stats), 0);
  EXPECT_LT(st40p_tx_get_session_stats(lb.tx.get(), nullptr), 0);
  EXPECT_LT(st40p_tx_reset_session_stats(nullptr), 0);

  /* Free TX before resetting RX stats so no packets arrive under DEV_AUTO_START_STOP. */
  lb.tx.reset();
  st_usleep(20 * 1000);

  ASSERT_GE(st40p_rx_get_session_stats(lb.rx.get(), &rx_stats), 0);
  EXPECT_GT(rx_stats.common.port[MTL_SESSION_PORT_P].packets, 0u);
  EXPECT_GT(rx_stats.common.port[MTL_SESSION_PORT_P].bytes, 0u);
  EXPECT_GT(rx_stats.common.port[MTL_SESSION_PORT_P].frames, 0u);
  EXPECT_GT(rx_stats.common.stat_frames_received, 0u);
  EXPECT_GE(st40p_rx_reset_session_stats(lb.rx.get()), 0);
  ASSERT_GE(st40p_rx_get_session_stats(lb.rx.get(), &rx_stats), 0);
  EXPECT_EQ(rx_stats.common.port[MTL_SESSION_PORT_P].packets, 0u);
  EXPECT_EQ(rx_stats.common.port[MTL_SESSION_PORT_P].bytes, 0u);
  EXPECT_EQ(rx_stats.common.port[MTL_SESSION_PORT_P].frames, 0u);
  EXPECT_EQ(rx_stats.common.stat_frames_received, 0u);
  EXPECT_EQ(rx_stats.common.stat_frames_dropped, 0u);

  EXPECT_LT(st40p_rx_get_session_stats(nullptr, &rx_stats), 0);
  EXPECT_LT(st40p_rx_get_session_stats(lb.rx.get(), nullptr), 0);
  EXPECT_LT(st40p_rx_reset_session_stats(nullptr), 0);
}

MTL_MARK(St40p, session_stats_reset, "st40p_tx,st40p_rx",
         "ST40P_BASE,SESSION_STATS_RESET", "stats,negative,api_contract",
         "Stream st40p loopback, verify TX/RX session stats accumulate and reset to "
         "zero, and check null-argument errors.");
TEST(St40p, session_stats_reset) {
  st40p_session_stats_reset_test(false);
}
MTL_MARK(St40p, fmd_session_stats_reset, "st40p_tx,st40p_rx",
         "ST40P_BASE,ST40_FMD,SESSION_STATS_RESET", "stats,negative,api_contract",
         "Stream st40p fast metadata loopback, verify TX/RX session stats accumulate "
         "and reset to zero, and check null-argument errors.");
TEST(St40p, fmd_session_stats_reset) {
  st40p_session_stats_reset_test(true);
}

MTL_MARK(St40p, update_dest_and_source, "st40p_tx,st40p_rx", "ST40P_BASE,UPDATE_SOURCE",
         "integrity,fps,api_contract",
         "Switch st40p TX destination and RX source to multicast and back, verifying RX "
         "quiet gap, 59.94 fps rate, metadata, and SHA256.");
TEST(St40p, update_dest_and_source) {
  auto ctx = st_test_ctx();
  MTL_TEST_REQUIRE_PORTS(ctx, 2);

  constexpr uint16_t kBasePort = ABORT_TEST_UDP_PORT + 30;
  constexpr uint16_t kUdwLen = 16;
  const double expect_fps = st_frame_rate(ST_FPS_P59_94);

  St40pLoopback lb(ctx, 3, /*check_sha=*/true);
  ASSERT_NO_FATAL_FAILURE(lb.create(ctx, kBasePort, "st40p_switch"));
  uint8_t pattern[kUdwLen];
  for (uint16_t i = 0; i < kUdwLen; i++) pattern[i] = static_cast<uint8_t>(0xA0 + i);
  SHA256(pattern, kUdwLen, lb.rx_ctx->shas[0]);

  St40pWorkerCfg cfg;
  cfg.udw_len = kUdwLen;
  cfg.fill_pattern = true;
  cfg.verify_meta_and_sha = true;
  cfg.expect_rx_udw_buf_size = 1024;
  lb.start_workers(cfg);

  EXPECT_GE(lb.mtl.start(), 0);
  EXPECT_TRUE(mtl_test::wait_until(
      [&]() { return mtl_test::rx_frames(lb.rx_ctx.get()) >= 15; }, 6000));

  auto verify_switch = [&](const uint8_t* tx_dip, const uint8_t* rx_ip, uint16_t udp_port,
                           const char* label) {
    struct st_tx_dest_info dst;
    memset(&dst, 0, sizeof(dst));
    memcpy(dst.dip_addr[MTL_SESSION_PORT_P], tx_dip, MTL_IP_ADDR_LEN);
    dst.udp_port[MTL_SESSION_PORT_P] = udp_port;
    EXPECT_GE(st40p_tx_update_destination(lb.tx.get(), &dst), 0) << label;

    /* Drain in-flight packets, then prove RX stops receiving until source updates. */
    st_usleep(100 * 1000);
    const int quiet_base = mtl_test::rx_frames(lb.rx_ctx.get());
    st_usleep(150 * 1000);
    EXPECT_EQ(mtl_test::rx_frames(lb.rx_ctx.get()), quiet_base)
        << label << " (RX must stop after TX-only destination update)";

    struct st_rx_source_info src;
    memset(&src, 0, sizeof(src));
    memcpy(src.ip_addr[MTL_SESSION_PORT_P], rx_ip, MTL_IP_ADDR_LEN);
    src.udp_port[MTL_SESSION_PORT_P] = udp_port;
    EXPECT_GE(st40p_rx_update_source(lb.rx.get(), &src), 0) << label;

    const int baseline = mtl_test::rx_frames(lb.rx_ctx.get());
    std::vector<tests_context*> rx_ctxs = {lb.rx_ctx.get()};
    auto delta_rx = [&](tests_context* c) { return mtl_test::rx_frames(c) - baseline; };
    /* 1.0 s window, >= 25 frames after 3-frame warmup: <= 1.7% edge error vs +/-10%. */
    auto win = mtl_test::measure_rate_window(rx_ctxs, delta_rx, 3, 25, 1000);
    EXPECT_TRUE(win.warmed_up) << label;
    EXPECT_TRUE(win.complete) << label;
    EXPECT_GT(delta_rx(lb.rx_ctx.get()), 0) << label;
    EXPECT_NEAR(win.rate[0], expect_fps, expect_fps * 0.1) << label;
  };

  verify_switch(ctx->mcast_ip_addr[MTL_PORT_R], ctx->mcast_ip_addr[MTL_PORT_R],
                kBasePort + 2, "mcast R");
  verify_switch(lb.ops_tx.port.dip_addr[MTL_SESSION_PORT_P],
                lb.ops_rx.port.ip_addr[MTL_SESSION_PORT_P], kBasePort, "initial");

  lb.stop_all();
  EXPECT_GT(mtl_test::sha_checked_frames(lb.rx_ctx.get()), 0);
  EXPECT_EQ(mtl_test::relaxed_load(&lb.rx_ctx->rx_meta_fail_cnt), 0);
  EXPECT_EQ(mtl_test::relaxed_load(&lb.rx_ctx->sha_fail_cnt), 0);
  EXPECT_EQ(mtl_test::relaxed_load(&lb.rx_ctx->incomplete_frame_cnt), 0);
}

MTL_MARK(St40p, tx_create_free_mix, "st40p_tx", "ST40P_BASE", "lifecycle,api_contract",
         "Create and free st40p TX sessions in mixed batches (2 base, 3 step x 4) and "
         "verify session and scheduler counts.");
TEST(St40p, tx_create_free_mix) {
  mtl_test::verify_create_free<struct st40p_tx_ops, st40p_tx_handle, st40p_tx_create,
                               st40p_tx_free>(st40p_tx_ops_init, st40p_tx_assert_cnt, 2,
                                              3, 4);
}
MTL_MARK(St40p, tx_create_free_max, "st40p_tx", "ST40P_BASE", "lifecycle,api_contract",
         "Allocate st40p TX sessions to capacity, free all, and verify scheduler count "
         "and resource reclamation.");
TEST(St40p, tx_create_free_max) {
  mtl_test::verify_create_free_max<struct st40p_tx_ops, st40p_tx_handle, st40p_tx_create,
                                   st40p_tx_free>(st40p_tx_ops_init, st40p_tx_assert_cnt,
                                                  TEST_CREATE_FREE_MAX);
}
MTL_MARK(St40p, rx_create_free_mix, "st40p_rx", "ST40P_BASE", "lifecycle,api_contract",
         "Create and free st40p RX sessions in mixed batches (2 base, 3 step x 4) and "
         "verify session and scheduler counts.");
TEST(St40p, rx_create_free_mix) {
  mtl_test::verify_create_free<struct st40p_rx_ops, st40p_rx_handle, st40p_rx_create,
                               st40p_rx_free>(st40p_rx_ops_init, st40p_rx_assert_cnt, 2,
                                              3, 4);
}
MTL_MARK(St40p, rx_create_free_max, "st40p_rx", "ST40P_BASE", "lifecycle,api_contract",
         "Allocate st40p RX sessions to capacity, free all, and verify scheduler count "
         "and resource reclamation.");
TEST(St40p, rx_create_free_max) {
  mtl_test::verify_create_free_max<struct st40p_rx_ops, st40p_rx_handle, st40p_rx_create,
                                   st40p_rx_free>(st40p_rx_ops_init, st40p_rx_assert_cnt,
                                                  TEST_CREATE_FREE_MAX);
}

MTL_MARK(St40p, tx_create_expect_fail, "st40p_tx", "ST40P_BASE", "negative,api_contract",
         "Verify st40p_tx_create rejects null args, invalid ports, bad FPS, zero "
         "UDW/framebuff sizes, and invalid force-NUMA flags.");
TEST(St40p, tx_create_expect_fail) {
  mtl_test::verify_invalid_ports<struct st40p_tx_ops, st40p_tx_handle, st40p_tx_create,
                                 st40p_tx_free>(st40p_tx_ops_init);
  expect_st40p_create_fails<struct st40p_tx_ops, st40p_tx_handle, st40p_tx_create,
                            st40p_tx_free>(
      st40p_tx_ops_init,
      {
          {"invalid fps", [](auto& o) { o.fps = ST_FPS_MAX; }},
          {"zero max_udw_buff_size", [](auto& o) { o.max_udw_buff_size = 0; }},
          {"zero framebuff_cnt", [](auto& o) { o.framebuff_cnt = 0; }},
          {"force numa", [](auto& o) { o.flags |= ST40P_TX_FLAG_FORCE_NUMA; }},
          {"invalid primary port",
           [](auto& o) {
             snprintf(o.port.port[MTL_SESSION_PORT_P], MTL_PORT_MAX_LEN, "invalid_port");
           }},
      });
}

MTL_MARK(St40p, rx_create_expect_fail, "st40p_rx", "ST40P_BASE", "negative,api_contract",
         "Verify st40p_rx_create rejects null args, zero num_port, invalid port name, "
         "zero UDW/framebuff sizes, and force-NUMA.");
TEST(St40p, rx_create_expect_fail) {
  /* Do not call verify_invalid_ports here:
   * lib/src/st2110/pipeline/st40_pipeline_rx.c:159-174 clamps ops->port.num_port to
   * MTL_SESSION_PORT_MAX and calls mt_port_id(impl, MTL_PORT_MAX) when port[1] is empty.
   */
  expect_st40p_create_fails<struct st40p_rx_ops, st40p_rx_handle, st40p_rx_create,
                            st40p_rx_free>(
      st40p_rx_ops_init,
      {
          {"zero num_port", [](auto& o) { o.port.num_port = 0; }},
          {"zero max_udw_buff_size", [](auto& o) { o.max_udw_buff_size = 0; }},
          {"zero framebuff_cnt", [](auto& o) { o.framebuff_cnt = 0; }},
          {"force numa", [](auto& o) { o.flags |= ST40P_RX_FLAG_FORCE_NUMA; }},
          {"invalid primary port",
           [](auto& o) {
             snprintf(o.port.port[MTL_SESSION_PORT_P], MTL_PORT_MAX_LEN, "invalid_port");
           }},
      });
}

/* End-to-end non-blocking st40p TX/RX test with TX/RX introspection, queue meta,
 * notify_frame_available, notify_frame_done, ANC metadata, SHA256 digest, and FPS. */
MTL_MARK(St40p, digest_non_block, "st40p_tx,st40p_rx", "ST40P_BASE",
         "api_contract,negative,integrity,timing,fps",
         "Loop back non-blocking 59.94 fps st40p ANC (240B UDW) and verify buffer/queue "
         "APIs, OOB nulls, callbacks, metadata, SHA256, and FPS.");
TEST(St40p, digest_non_block) {
  auto* ctx = st_test_ctx();
  MTL_TEST_REQUIRE_PORTS(ctx, 2);

  constexpr uint16_t kFbCnt = 3;
  constexpr uint32_t kTxMaxUdwSize = 2048;
  constexpr uint32_t kRxMaxUdwSize = 1536;
  constexpr uint16_t kUdwLen = 240;
  constexpr uint16_t kUdpPort = ABORT_TEST_UDP_PORT + 40;
  const double expect_fps = st_frame_rate(ST_FPS_P59_94);

  St40pLoopback lb(ctx, kFbCnt, /*check_sha=*/true);
  ASSERT_NO_FATAL_FAILURE(lb.create(ctx, kUdpPort, "st40p_digest_nb",
                                    /*block_get=*/false, /*redundant=*/false,
                                    kTxMaxUdwSize, kRxMaxUdwSize,
                                    /*notify_tx_done=*/true));

  /* TX/RX introspection, queue meta, and OOB slot checks. */
  EXPECT_EQ(st40p_tx_max_udw_buff_size(lb.tx.get()), kTxMaxUdwSize);
  EXPECT_EQ(st40p_rx_max_udw_buff_size(lb.rx.get()), kRxMaxUdwSize);

  struct st_queue_meta qmeta;
  memset(&qmeta, 0, sizeof(qmeta));
  EXPECT_GE(st40p_rx_get_queue_meta(lb.rx.get(), &qmeta), 0);
  EXPECT_EQ(qmeta.num_port, 1);

  std::vector<void*> seen_udw, seen_fb;
  for (uint16_t idx = 0; idx < kFbCnt; idx++) {
    auto* udw = static_cast<uint8_t*>(st40p_tx_get_udw_buff_addr(lb.tx.get(), idx));
    auto* fb = static_cast<struct st40_frame*>(st40p_tx_get_fb_addr(lb.tx.get(), idx));
    ASSERT_NE(udw, nullptr);
    ASSERT_NE(fb, nullptr);
    EXPECT_EQ(fb->data, udw);
    EXPECT_EQ(std::find(seen_udw.begin(), seen_udw.end(), udw), seen_udw.end());
    EXPECT_EQ(std::find(seen_fb.begin(), seen_fb.end(), fb), seen_fb.end());
    seen_udw.push_back(udw);
    seen_fb.push_back(fb);
    st_test_rand_data(udw, kUdwLen, idx);
    SHA256(udw, kUdwLen, lb.tx_ctx->shas[idx]);
  }
  memcpy(lb.rx_ctx->shas, lb.tx_ctx->shas,
         static_cast<size_t>(kFbCnt) * SHA256_DIGEST_LENGTH);

  EXPECT_EQ(st40p_tx_get_udw_buff_addr(lb.tx.get(), kFbCnt), nullptr);
  EXPECT_EQ(st40p_tx_get_udw_buff_addr(lb.tx.get(), kFbCnt * 2), nullptr);
  EXPECT_EQ(st40p_tx_get_fb_addr(lb.tx.get(), kFbCnt), nullptr);
  EXPECT_EQ(st40p_tx_get_fb_addr(lb.tx.get(), kFbCnt * 2), nullptr);
  EXPECT_EQ(st40p_rx_get_udw_buff_addr(lb.rx.get(), kFbCnt), nullptr);
  EXPECT_EQ(st40p_rx_get_udw_buff_addr(lb.rx.get(), kFbCnt * 2), nullptr);

  std::atomic<bool> rx_slot_matched{false};
  St40pWorkerCfg cfg;
  cfg.block_get = false;
  cfg.udw_len = kUdwLen;
  cfg.hori_offset = 0x10;
  cfg.verify_meta_and_sha = true;
  cfg.expect_rx_udw_buf_size = kRxMaxUdwSize;
  cfg.rx_slot_addr_matched = &rx_slot_matched;
  lb.start_workers(cfg);

  EXPECT_GE(lb.mtl.start(), 0);
  /* 2.0 s window, >= 50 frames after 6-frame warmup: <= 1% edge error vs +/-10%. */
  std::vector<tests_context*> rx_ctxs = {lb.rx_ctx.get()};
  auto win = mtl_test::measure_rate_window(rx_ctxs, mtl_test::rx_frames, 6, 50, 2000,
                                           8000, 10000);
  EXPECT_TRUE(win.warmed_up);
  EXPECT_TRUE(win.complete);
  lb.stop_all();

  EXPECT_TRUE(rx_slot_matched.load());
  EXPECT_GT(lb.tx_avail_ctx.avail_cnt.load(std::memory_order_relaxed), 0);
  EXPECT_GT(lb.rx_avail_ctx.avail_cnt.load(std::memory_order_relaxed), 0);
  EXPECT_GT(mtl_test::tx_frames(lb.tx_ctx.get()), 0);
  EXPECT_GT(mtl_test::tx_done_frames(lb.tx_ctx.get()), 0);
  EXPECT_GE(mtl_test::tx_done_frames(lb.tx_ctx.get()),
            mtl_test::tx_frames(lb.tx_ctx.get()) - static_cast<int>(kFbCnt));
  EXPECT_EQ(mtl_test::relaxed_load(&lb.tx_ctx->incomplete_frame_cnt), 0);
  EXPECT_GT(mtl_test::rx_frames(lb.rx_ctx.get()), 0);
  EXPECT_GT(mtl_test::sha_checked_frames(lb.rx_ctx.get()), 0);
  EXPECT_EQ(mtl_test::relaxed_load(&lb.rx_ctx->rx_meta_fail_cnt), 0);
  EXPECT_EQ(mtl_test::relaxed_load(&lb.rx_ctx->sha_fail_cnt), 0);
  EXPECT_EQ(mtl_test::relaxed_load(&lb.rx_ctx->incomplete_frame_cnt), 0);
  EXPECT_NEAR(win.rate[0], expect_fps, expect_fps * 0.1);
}

struct st40p_fmd_case {
  uint32_t dit;
  uint8_t k_bit;
  uint32_t item_size; /* at least 4: the first 4 bytes carry the item seq */
  bool redundant;
  /* USER_TIMESTAMP: item n gets the TAI of epoch ts_epoch + n, plus ts_offset_ns */
  bool user_timestamp = false;
  uint64_t ts_offset_ns = 0;
  /* ST40_TX_TEST_SEQ_GAP on this many frames; debug builds only */
  uint16_t seq_gap_frames = 0;
  /* the lost items, and the frames with seq_discont, that the case allows */
  uint64_t max_lost = 2;
  /* run until each RX port lost this many packets; 0: run FMD_TEST_DURATION_S */
  uint64_t min_port_lost = 0;
};

struct st40p_fmd_rx_check {
  st40p_fmd_case c;
  std::vector<uint8_t> want;
  int frames = 0;
  int bad_frames = 0;   /* header, fill, contents or zero padding wrong */
  int out_of_order = 0; /* seq not after the previous one: a duplicate or reorder */
  uint64_t seq_lost = 0;
  bool have_seq = false;
  uint32_t last_seq = 0;
  int discont_frames = 0;
  /* seq_discont set, or not, against whether the item follows the one before it */
  int discont_mismatch = 0;
  int marker_frames = 0;
  bool have_prev = false;
  uint32_t prev_seq = 0;
  uint64_t first_ns = 0;
  uint64_t last_ns = 0;
  uint64_t ts_epoch = 0;
  int rtp_mismatch = 0;
};

static uint64_t st40p_fmd_item_tai(const st40p_fmd_rx_check* chk, uint32_t seq) {
  const unsigned __int128 epoch = chk->ts_epoch + seq;
  return static_cast<uint64_t>(epoch * NS_PER_S * 1001 / 60000) + chk->c.ts_offset_ns;
}

static void st40p_fmd_fill_item(uint8_t* item, uint32_t size, uint32_t seq) {
  for (uint32_t i = 0; i < size; i++)
    item[i] = i < 4 ? (uint8_t)(seq >> (24 - 8 * i)) : (uint8_t)(seq + i);
}

static void st40p_fmd_rx_check_frame(st40p_fmd_rx_check* chk,
                                     const struct st40_frame_info* f) {
  uint32_t padded = FMD_TEST_PADDED(chk->c.item_size);
  bool ok = f->fmd_dit == chk->c.dit && f->fmd_k_bit == chk->c.k_bit &&
            f->meta_num == 0 && f->udw_buffer_fill == padded && f->udw_buff_addr;
  uint32_t seq = 0;

  if (ok) {
    const uint8_t* b = f->udw_buff_addr;
    seq = ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | b[3];
    std::fill(chk->want.begin(), chk->want.end(), 0);
    st40p_fmd_fill_item(chk->want.data(), chk->c.item_size, seq);
    ok = memcmp(b, chk->want.data(), padded) == 0;
    if (ok && chk->c.user_timestamp &&
        f->rtp_timestamp != st10_tai_to_media_clk(st40p_fmd_item_tai(chk, seq), 90000))
      chk->rtp_mismatch++;
  }

  uint64_t now = st_test_get_monotonic_time();
  if (!chk->frames) chk->first_ns = now;
  chk->last_ns = now;
  chk->frames++;
  if (f->rtp_marker) chk->marker_frames++;
  if (f->seq_discont) chk->discont_frames++;
  if (!ok) {
    chk->bad_frames++;
    chk->have_prev = false;
    return;
  }
  bool broken = chk->have_prev && seq != chk->prev_seq + 1;
  if (f->seq_discont != broken) chk->discont_mismatch++;
  chk->have_prev = true;
  chk->prev_seq = seq;
  if (chk->have_seq) {
    int32_t delta = (int32_t)(seq - chk->last_seq);
    if (delta <= 0) {
      chk->out_of_order++;
      return;
    }
    chk->seq_lost += delta - 1;
  }
  chk->have_seq = true;
  chk->last_seq = seq;
}

static void st40p_fmd_tx_ops_init(struct st40p_tx_ops* ops, tests_context* test_ctx,
                                  uint32_t dit, uint8_t k_bit, uint32_t item_size) {
  auto ctx = test_ctx->ctx;

  memset(ops, 0, sizeof(*ops));
  ops->name = "st40p_fmd_tx";
  ops->priv = test_ctx;
  ops->port.num_port = 1;
  memcpy(ops->port.dip_addr[MTL_SESSION_PORT_P], ctx->para.sip_addr[MTL_PORT_R],
         MTL_IP_ADDR_LEN);
  (void)snprintf(ops->port.port[MTL_SESSION_PORT_P], MTL_PORT_MAX_LEN, "%s",
                 ctx->para.port[MTL_PORT_P]);
  ops->port.udp_port[MTL_SESSION_PORT_P] = FMD_TEST_UDP_PORT;
  ops->port.payload_type = FMD_TEST_PAYLOAD_TYPE;
  ops->fps = ST_FPS_P59_94;
  ops->framebuff_cnt = test_ctx->fb_cnt;
  ops->max_udw_buff_size = item_size;
  ops->flags = ST40P_TX_FLAG_FAST_METADATA | ST40P_TX_FLAG_BLOCK_GET;
  ops->fmd_dit = dit;
  ops->fmd_k_bit = k_bit;
}

static void st40p_fmd_rx_ops_init(struct st40p_rx_ops* ops, tests_context* test_ctx,
                                  uint32_t item_size) {
  auto ctx = test_ctx->ctx;

  memset(ops, 0, sizeof(*ops));
  ops->name = "st40p_fmd_rx";
  ops->priv = test_ctx;
  ops->port.num_port = 1;
  memcpy(ops->port.ip_addr[MTL_SESSION_PORT_P], ctx->para.sip_addr[MTL_PORT_P],
         MTL_IP_ADDR_LEN);
  (void)snprintf(ops->port.port[MTL_SESSION_PORT_P], MTL_PORT_MAX_LEN, "%s",
                 ctx->para.port[MTL_PORT_R]);
  ops->port.udp_port[MTL_SESSION_PORT_P] = FMD_TEST_UDP_PORT;
  ops->port.payload_type = FMD_TEST_PAYLOAD_TYPE;
  ops->framebuff_cnt = test_ctx->fb_cnt;
  /* exactly one padded item: an item that fills framebuff_size must still arrive */
  ops->max_udw_buff_size = FMD_TEST_PADDED(item_size);
  ops->rtp_ring_size = 1024;
  ops->flags = ST40P_RX_FLAG_FAST_METADATA | ST40P_RX_FLAG_BLOCK_GET;
}

/* st40p FMD TX -> st40p FMD RX; every frame is one data item, checked byte by byte */
static void st40p_fmd_loopback_test(const st40p_fmd_case& c) {
  auto ctx = (struct st_tests_context*)st_test_ctx();
  auto st = ctx->handle;
  int ret;
  struct st40p_tx_ops ops_tx;
  struct st40p_rx_ops ops_rx;

  ASSERT_GE(c.item_size, 4u);
  MTL_TEST_REQUIRE_PORTS(ctx, c.redundant ? 4 : 2);

  auto test_ctx_tx = new tests_context();
  ASSERT_TRUE(test_ctx_tx != nullptr);
  test_ctx_tx->ctx = ctx;
  test_ctx_tx->fb_cnt = 3;
  st40p_fmd_tx_ops_init(&ops_tx, test_ctx_tx, c.dit, c.k_bit, c.item_size);
  if (c.redundant) {
    ops_tx.port.num_port = 2;
    memcpy(ops_tx.port.dip_addr[MTL_SESSION_PORT_P], ctx->mcast_ip_addr[MTL_PORT_P],
           MTL_IP_ADDR_LEN);
    memcpy(ops_tx.port.dip_addr[MTL_SESSION_PORT_R], ctx->mcast_ip_addr[MTL_PORT_R],
           MTL_IP_ADDR_LEN);
    (void)snprintf(ops_tx.port.port[MTL_SESSION_PORT_R], MTL_PORT_MAX_LEN, "%s",
                   ctx->para.port[MTL_PORT_R]);
    ops_tx.port.udp_port[MTL_SESSION_PORT_R] = FMD_TEST_UDP_PORT;
  }
  if (c.user_timestamp) ops_tx.flags |= ST40P_TX_FLAG_USER_TIMESTAMP;
  if (c.seq_gap_frames) {
    ops_tx.test.pattern = ST40_TX_TEST_SEQ_GAP;
    ops_tx.test.frame_count = c.seq_gap_frames;
  }
  auto tx_handle = st40p_tx_create(st, &ops_tx);
  ASSERT_TRUE(tx_handle != nullptr);

  auto test_ctx_rx = new tests_context();
  ASSERT_TRUE(test_ctx_rx != nullptr);
  test_ctx_rx->ctx = ctx;
  test_ctx_rx->fb_cnt = 3;
  st40p_fmd_rx_check chk;
  chk.c = c;
  chk.want.resize(FMD_TEST_PADDED(c.item_size));
  chk.ts_epoch = static_cast<uint64_t>((unsigned __int128)mtl_ptp_read_time(st) * 60000 /
                                       (1001 * (unsigned __int128)NS_PER_S)) +
                 1;
  test_ctx_rx->priv = &chk;

  st40p_fmd_rx_ops_init(&ops_rx, test_ctx_rx, c.item_size);
  if (c.redundant) {
    ops_rx.port.num_port = 2;
    memcpy(ops_rx.port.ip_addr[MTL_SESSION_PORT_P], ctx->mcast_ip_addr[MTL_PORT_P],
           MTL_IP_ADDR_LEN);
    memcpy(ops_rx.port.ip_addr[MTL_SESSION_PORT_R], ctx->mcast_ip_addr[MTL_PORT_R],
           MTL_IP_ADDR_LEN);
    (void)snprintf(ops_rx.port.port[MTL_SESSION_PORT_P], MTL_PORT_MAX_LEN, "%s",
                   ctx->para.port[MTL_PORT_2]);
    (void)snprintf(ops_rx.port.port[MTL_SESSION_PORT_R], MTL_PORT_MAX_LEN, "%s",
                   ctx->para.port[MTL_PORT_3]);
    ops_rx.port.udp_port[MTL_SESSION_PORT_R] = FMD_TEST_UDP_PORT;
  }
  auto rx_handle = st40p_rx_create(st, &ops_rx);
  ASSERT_TRUE(rx_handle != nullptr);

  test_ctx_tx->handle = tx_handle;
  auto tx_thread = std::thread(
      [](tests_context* s, const st40p_fmd_rx_check* chk) {
        auto handle = (st40p_tx_handle)s->handle;
        uint32_t seq = 0;
        while (!s->stop) {
          auto fi = st40p_tx_get_frame(handle);
          if (!fi) continue;
          if (chk->c.user_timestamp) {
            fi->tfmt = ST10_TIMESTAMP_FMT_TAI;
            fi->timestamp = st40p_fmd_item_tai(chk, seq);
          }
          st40p_fmd_fill_item(fi->udw_buff_addr, chk->c.item_size, seq++);
          fi->udw_buffer_fill = chk->c.item_size;
          st40p_tx_put_frame(handle, fi);
          s->fb_send++;
        }
      },
      test_ctx_tx, &chk);

  test_ctx_rx->handle = rx_handle;
  auto rx_thread = std::thread(
      [](tests_context* s) {
        auto handle = (st40p_rx_handle)s->handle;
        auto chk = (st40p_fmd_rx_check*)s->priv;
        while (!s->stop) {
          auto fi = st40p_rx_get_frame(handle);
          if (!fi) continue;
          st40p_fmd_rx_check_frame(chk, fi);
          st40p_rx_put_frame(handle, fi);
        }
      },
      test_ctx_rx);

  ret = mtl_start(st);
  EXPECT_GE(ret, 0);
  if (c.min_port_lost) {
    struct st40_rx_user_stats stats;
    EXPECT_TRUE(mtl_test::wait_until(
        [&]() {
          return st40p_rx_get_session_stats(rx_handle, &stats) >= 0 &&
                 stats.common.port[MTL_SESSION_PORT_P].lost_packets >= c.min_port_lost &&
                 stats.common.port[MTL_SESSION_PORT_R].lost_packets >= c.min_port_lost;
        },
        FMD_TEST_DURATION_S * 1000))
        << "lost on P " << stats.common.port[MTL_SESSION_PORT_P].lost_packets << ", on R "
        << stats.common.port[MTL_SESSION_PORT_R].lost_packets;
    EXPECT_EQ(stats.common.stat_pkts_unrecovered, 0u);
  } else {
    sleep(FMD_TEST_DURATION_S);
  }

  test_ctx_tx->stop = true;
  st40p_tx_wake_block(tx_handle);
  tx_thread.join();
  test_ctx_rx->stop = true;
  st40p_rx_wake_block(rx_handle);
  rx_thread.join();

  double expect_rate = st_frame_rate(ST_FPS_P59_94);
  double rate = 0;
  if (chk.frames > 1 && chk.last_ns > chk.first_ns)
    rate = (double)(chk.frames - 1) * NS_PER_S / (double)(chk.last_ns - chk.first_ns);
  info(
      "%s, dit 0x%x k %u size %u redundant %d: sent %d, received %d, discont %d, rate "
      "%f\n",
      __func__, c.dit, c.k_bit, c.item_size, c.redundant, test_ctx_tx->fb_send,
      chk.frames, chk.discont_frames, rate);
  EXPECT_GT(chk.frames, 0);
  EXPECT_NEAR(rate, expect_rate, expect_rate * 0.1);
  EXPECT_EQ(chk.bad_frames, 0);
  EXPECT_EQ(chk.out_of_order, 0);
  EXPECT_LE(chk.seq_lost, c.max_lost);
  EXPECT_EQ(chk.discont_mismatch, 0);
  EXPECT_LE(static_cast<uint64_t>(chk.discont_frames), c.max_lost);
  EXPECT_EQ(chk.marker_frames, 0);
  EXPECT_EQ(chk.rtp_mismatch, 0);

  ret = st40p_rx_free(rx_handle);
  EXPECT_GE(ret, 0);
  ret = st40p_tx_free(tx_handle);
  EXPECT_GE(ret, 0);
  delete test_ctx_rx;
  delete test_ctx_tx;
}

MTL_MARK(St40p, fmd_loopback, "st40p_tx,st40p_rx", "ST40P_BASE,ST40_FMD",
         "integrity,fps,api_contract",
         "Loop back st40p ST 2110-41 fast metadata at 59.94 fps for 5 s and verify "
         "the DIT, K-bit, bytes, padding, order, rate and seq_discont of each item.");
TEST(St40p, fmd_loopback) {
  st40p_fmd_loopback_test({FMD_TEST_DIT, 1, 61, false});
}

/* 0x3fffff is the top experimental DIT (§8.6); 1436 bytes fill the packet */
MTL_MARK(St40p, fmd_loopback_max_dit_max_item, "st40p_tx,st40p_rx", "ST40P_BASE,ST40_FMD",
         "integrity,fps,api_contract",
         "Loop back st40p fast metadata with DIT 0x3fffff and 1436-byte items and verify "
         "each item arrives whole and in order at 59.94 fps.");
TEST(St40p, fmd_loopback_max_dit_max_item) {
  st40p_fmd_loopback_test({0x3fffff, 0, 1436, false});
}

MTL_MARK(St40p, fmd_redundant_loopback, "st40p_tx,st40p_rx",
         "ST40P_BASE,ST40_FMD,REDUNDANT", "integrity,fps,api_contract",
         "Loop back redundant 4-port st40p fast metadata and verify that RX merges the "
         "two legs into one in-order item stream at 59.94 fps.");
MTL_NEEDS(St40p, fmd_redundant_loopback, "cross_pf_quad");
TEST(St40p, fmd_redundant_loopback) {
  st40p_fmd_loopback_test({0x000000, 1, 13, true});
}

MTL_MARK(St40p, fmd_user_timestamp_off_grid, "st40p_tx,st40p_rx",
         "ST40P_BASE,ST40_FMD,USER_TIMESTAMP", "integrity,timing,api_contract",
         "Loop back st40p fast metadata with USER_TIMESTAMP TAI times 2.123 ms after "
         "each epoch and verify each RX item carries the 90 kHz tick of its user "
         "timestamp.");
TEST(St40p, fmd_user_timestamp_off_grid) {
  st40p_fmd_case c{FMD_TEST_DIT, 1, 61, false};
  c.user_timestamp = true;
  c.ts_offset_ns = 2123 * (uint64_t)NS_PER_US;
  st40p_fmd_loopback_test(c);
}

/* ST 2022-7:2019 §7 (p7): with a loss on one path only, the stream is whole */
MTL_MARK(St40p, fmd_redundant_loss_each_path, "st40p_tx,st40p_rx",
         "ST40P_BASE,ST40_FMD,REDUNDANT", "integrity,stats,api_contract",
         "Send redundant st40p fast metadata that drops runs of packets on each TX path "
         "in turn, and verify RX gives each item once, in order, with no loss.");
MTL_NEEDS(St40p, fmd_redundant_loss_each_path, "cross_pf_quad");
TEST(St40p, fmd_redundant_loss_each_path) {
#ifndef MTL_SIMULATE_PACKET_DROPS
  GTEST_SKIP() << "requires MTL_SIMULATE_PACKET_DROPS (build with debugonly/debug); "
                  "without it ST40_TX_TEST_SEQ_GAP drops no packet and the test cannot "
                  "validate per-path loss";
#else
  /* ST40_TX_TEST_SEQ_GAP drops ~120 packets on each path in 240 frames, 4 or 5 a run */
  st40p_fmd_case c{0x000000, 1, 13, true};
  c.seq_gap_frames = 240;
  c.max_lost = 0;
  c.min_port_lost = 60;
  st40p_fmd_loopback_test(c);
#endif
}

MTL_MARK(St40p, fmd_tx_create_free_max, "st40p_tx", "ST40P_BASE,ST40_FMD",
         "lifecycle,api_contract",
         "Allocate st40p fast metadata TX sessions to capacity, free all, and verify "
         "scheduler count and resource reclamation.");
TEST(St40p, fmd_tx_create_free_max) {
  mtl_test::verify_create_free_max<struct st40p_tx_ops, st40p_tx_handle, st40p_tx_create,
                                   st40p_tx_free>(
      st40p_fmd_tx_mcast_ops_init, st40p_tx_assert_cnt, TEST_CREATE_FREE_MAX);
}
MTL_MARK(St40p, fmd_rx_create_free_max, "st40p_rx", "ST40P_BASE,ST40_FMD",
         "lifecycle,api_contract",
         "Allocate st40p fast metadata RX sessions to capacity, free all, and verify "
         "scheduler count and resource reclamation.");
TEST(St40p, fmd_rx_create_free_max) {
  mtl_test::verify_create_free_max<struct st40p_rx_ops, st40p_rx_handle, st40p_rx_create,
                                   st40p_rx_free>(
      st40p_fmd_rx_mcast_ops_init, st40p_rx_assert_cnt, TEST_CREATE_FREE_MAX);
}

struct st40p_fmd_late_ctx {
  std::atomic<int> dropped{0};
  std::atomic<int> complete{0};
  std::atomic<int> late{0};
};

static int st40p_fmd_late_frame_done(void* priv, struct st40_frame_info* fi) {
  auto* s = static_cast<st40p_fmd_late_ctx*>(priv);
  if (fi->status == ST_FRAME_STATUS_DROPPED)
    s->dropped++;
  else if (fi->status == ST_FRAME_STATUS_COMPLETE)
    s->complete++;
  return 0;
}

static int st40p_fmd_late_frame_late(void* priv, uint64_t /*epoch_skipped*/) {
  static_cast<st40p_fmd_late_ctx*>(priv)->late++;
  return 0;
}

MTL_MARK(St40p, fmd_tx_drop_when_late, "st40p_tx,st40p_rx",
         "ST40P_BASE,ST40_FMD,USER_PACING,DROP_WHEN_LATE", "pacing,timing,lifecycle",
         "Send st40p fast metadata with DROP_WHEN_LATE and verify each stale item is "
         "DROPPED with notify_frame_late and never reaches RX, and on-time items do.");
TEST(St40p, fmd_tx_drop_when_late) {
  auto ctx = st_test_ctx();
  auto st = ctx->handle;
  MTL_TEST_REQUIRE_PORTS(ctx, 2);

  constexpr uint32_t kItemSize = 61;
  constexpr int kOnTimeCnt = 3;
  /* more than the 3 frame buffers, so a DROPPED frame that keeps its slot stops TX */
  constexpr int kStaleCnt = 5;
  constexpr uint32_t kStaleSeq = 1000;
  const uint64_t ahead_ns = 4ULL * NS_PER_S * 1001 / 60000;

  st40p_fmd_late_ctx late;
  auto tx_ctx = mtl_test::make_context(ctx, 0, 3);
  auto rx_ctx = mtl_test::make_context(ctx, 0, 3);
  st40p_fmd_rx_check chk;
  chk.c = {FMD_TEST_DIT, 1, kItemSize, false};
  chk.want.resize(FMD_TEST_PADDED(kItemSize));
  std::atomic<uint32_t> rx_last_seq{UINT32_MAX};

  struct st40p_tx_ops ops_tx;
  st40p_fmd_tx_ops_init(&ops_tx, tx_ctx.get(), FMD_TEST_DIT, 1, kItemSize);
  ops_tx.priv = &late;
  ops_tx.flags |= ST40P_TX_FLAG_USER_PACING | ST40P_TX_FLAG_DROP_WHEN_LATE;
  ops_tx.notify_frame_done = st40p_fmd_late_frame_done;
  ops_tx.notify_frame_late = st40p_fmd_late_frame_late;
  struct st40p_rx_ops ops_rx;
  st40p_fmd_rx_ops_init(&ops_rx, rx_ctx.get(), kItemSize);

  ScopedSt40pRx rx(st40p_rx_create(st, &ops_rx));
  ASSERT_TRUE(rx);
  ScopedSt40pTx tx(st40p_tx_create(st, &ops_tx));
  ASSERT_TRUE(tx);
  EXPECT_EQ(st40p_tx_set_block_timeout(tx.get(), 3ULL * NS_PER_S), 0);
  mtl_test::ScopedMtlStart mtl(st);
  EXPECT_GE(mtl.start(), 0);
  mtl_test::ScopedWorker rx_worker(rx_ctx.get(), std::thread([&]() {
                                     while (!rx_ctx->stop) {
                                       auto* fi = st40p_rx_get_frame(rx.get());
                                       if (!fi) continue;
                                       st40p_fmd_rx_check_frame(&chk, fi);
                                       rx_last_seq = chk.last_seq;
                                       st40p_rx_put_frame(rx.get(), fi);
                                     }
                                   }),
                                   [h = rx.get()]() { st40p_rx_wake_block(h); });

  /* One item in flight at a time, so each done callback names that item. */
  auto put_one = [&](uint64_t timestamp, uint32_t seq) -> bool {
    const int done_before = late.dropped + late.complete;
    auto* fi = st40p_tx_get_frame(tx.get());
    if (!fi) return false;
    st40p_fmd_fill_item(fi->udw_buff_addr, kItemSize, seq);
    fi->udw_buffer_fill = kItemSize;
    fi->tfmt = ST10_TIMESTAMP_FMT_TAI;
    fi->timestamp = timestamp;
    if (st40p_tx_put_frame(tx.get(), fi) < 0) return false;
    return mtl_test::wait_until(
        [&]() { return late.dropped + late.complete > done_before; }, 3000, 1);
  };

  uint32_t seq = 0;
  EXPECT_TRUE(mtl_test::wait_until(
      [&]() {
        put_one(mtl_ptp_read_time(st) + ahead_ns, seq++);
        return rx_last_seq != UINT32_MAX;
      },
      15000, 1))
      << "no item reached RX";
  const int complete_base = late.complete;

  for (int i = 0; i < kOnTimeCnt; i++)
    EXPECT_TRUE(put_one(mtl_ptp_read_time(st) + ahead_ns, seq++)) << "on-time item " << i;
  for (int i = 0; i < kStaleCnt; i++) {
    const int late_before = late.late;
    EXPECT_TRUE(put_one(mtl_ptp_read_time(st) - NS_PER_S, kStaleSeq + i))
        << "stale item " << i << " never left the pipeline";
    EXPECT_TRUE(mtl_test::wait_until([&]() { return late.late > late_before; }, 3000, 1))
        << "stale item " << i << " never triggered notify_frame_late";
  }
  const uint32_t last_seq = seq;
  EXPECT_TRUE(put_one(mtl_ptp_read_time(st) + ahead_ns, seq++)) << "post-drop item";
  EXPECT_TRUE(mtl_test::wait_until([&]() { return rx_last_seq == last_seq; }, 2000))
      << "the last on-time item did not reach RX";
  rx_worker.stop();

  struct st40_tx_user_stats stats;
  ASSERT_GE(st40p_tx_get_session_stats(tx.get(), &stats), 0);
  EXPECT_EQ(stats.common.stat_frames_dropped, static_cast<uint64_t>(kStaleCnt));
  EXPECT_EQ(late.dropped.load(), kStaleCnt);
  EXPECT_EQ(late.late.load(), kStaleCnt);
  EXPECT_EQ(late.complete.load() - complete_base, kOnTimeCnt + 1);
  EXPECT_EQ(chk.bad_frames, 0);
  EXPECT_EQ(chk.out_of_order, 0);
  EXPECT_EQ(chk.seq_lost, 0u) << "a stale item reached RX";
}
