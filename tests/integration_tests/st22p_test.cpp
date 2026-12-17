/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2022 Intel Corporation
 */

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <utility>
#include <vector>

#include "harness/mock_plugin.hpp"
#include "harness/pcapng.hpp"
#include "log.h"
#include "test_harness.hpp"

#define ST22P_TEST_PAYLOAD_TYPE (114)
#define ST22P_TEST_UDP_PORT (16000)

namespace {

using ScopedSt22pTx = mtl_test::ScopedHandle<st22p_tx_handle, st22p_tx_free>;
using ScopedSt22pRx = mtl_test::ScopedHandle<st22p_rx_handle, st22p_rx_free>;
using ScopedSt22EncoderDev =
    mtl_test::ScopedHandle<st22_encoder_dev_handle, st22_encoder_unregister>;
using ScopedSt22DecoderDev =
    mtl_test::ScopedHandle<st22_decoder_dev_handle, st22_decoder_unregister>;

struct UnlinkGuard {
  const char* path = nullptr;
  ~UnlinkGuard() {
    if (path && path[0] != '\0') unlink(path);
  }
};

/* Extended test context owning atomic, dynamically sized external frame slots. */
struct St22pContext : public tests_context {
  mtl_test::ScopedExtFrames ext_frames;
  /* Optional secondary TX SHA table for source-switch verification. */
  bool check_dual_sha = false;
  uint8_t alt_shas[ST22_TEST_SHA_HIST_NUM][SHA256_DIGEST_LENGTH] = {};
  std::atomic<int> matched_tx0{0};
  std::atomic<int> matched_tx1{0};
  /* Optional interlaced field metadata tracking. */
  bool expect_interlaced = false;
  std::atomic<int> first_field_cnt{0};
  std::atomic<int> second_field_cnt{0};
  std::atomic<int> interlace_meta_fail_cnt{0};
  /* First incomplete codestream retained for post-run contract checks. */
  bool expect_incomplete = false;
  std::mutex incomplete_mtx;
  size_t incomplete_data_size = 0;
  size_t incomplete_total_size = 0;
  uint32_t incomplete_pkts_recv = 0;
  enum st_frame_status incomplete_status = ST_FRAME_STATUS_COMPLETE;
  uint32_t incomplete_rtp_timestamp = 0;
  std::vector<uint8_t> incomplete_payload;
  uint8_t tx_prefix[ST22_TEST_SHA_HIST_NUM][SHA256_DIGEST_LENGTH] = {};
};

struct St22pContextDeleter {
  void operator()(St22pContext* c) const {
    if (!c) return;
    tests_context_unit(c);
    delete c;
  }
};

using ScopedSt22pContext = std::unique_ptr<St22pContext, St22pContextDeleter>;

ScopedSt22pContext make_st22p_context(struct st_tests_context* global_ctx, int idx = 0,
                                      uint16_t fb_cnt = 3, bool check_sha = false) {
  ScopedSt22pContext c(new St22pContext());
  c->ctx = global_ctx;
  c->idx = idx;
  c->fb_cnt = fb_cnt;
  c->fb_idx = 0;
  c->check_sha = check_sha;
  return c;
}

uint64_t next_prng_u64() {
  thread_local uint64_t state = 0x9e3779b97f4a7c15ULL;
  state ^= state >> 12;
  state ^= state << 25;
  state ^= state >> 27;
  return state * 0x2545f4914f6cdd1dULL;
}

inline int atomic_inc(int& v) {
  return __atomic_fetch_add(&v, 1, __ATOMIC_RELAXED);
}

inline void set_handle(tests_context* c, void* h) {
  __atomic_store_n(&c->handle, h, __ATOMIC_RELEASE);
}

inline void* get_handle(const tests_context* c) {
  return __atomic_load_n(&c->handle, __ATOMIC_ACQUIRE);
}

/*
 * Steady-state measurement window for ST 2110-22 pipeline (50-59.94 fps):
 *   - warmup_frames = 3 absorbs pipeline bring-up and RL pacing training.
 *   - min_window_ms = 1000, min_delta_frames = 25 collects 50-60 frames and
 *     vsync ticks at 50-59.94 fps (<= 2.0% edge quantization error, inside
 *     +/-10% FPS and vsync tolerances) and exercises >= 18 fault intervals.
 */
constexpr int kSt22pRateWarmupFrames = 6;
constexpr int kSt22pRateMinDeltaFrames = 50;
constexpr int kSt22pRateMinWindowMs = 2000;

/* Member order guarantees RAII teardown: handle free -> DMA unmap -> context free. */
struct St22pTxSession {
  ScopedSt22pContext ctx;
  ScopedSt22pTx handle;
};

struct St22pRxSession {
  ScopedSt22pContext ctx;
  ScopedSt22pRx handle;
};

template <typename SessionVec>
std::vector<tests_context*> collect_ctxs(const SessionVec& sessions) {
  std::vector<tests_context*> ptrs;
  ptrs.reserve(sessions.size());
  for (const auto& s : sessions) ptrs.push_back(s.ctx.get());
  return ptrs;
}

struct St22pStreamSpec {
  enum st_fps fps = ST_FPS_P59_94;
  int width = 1920;
  int height = 1080;
  enum st_frame_fmt fmt = ST_FRAME_FMT_YUV422PLANAR10LE;
  enum st22_codec codec = ST22_CODEC_JPEGXS;
  int compress_ratio = 10;
};

struct St22pDigestScenario {
  std::vector<St22pStreamSpec> streams;
  int fail_interval = 0;
  int timeout_interval = 0;
  int timeout_ms = 0;
  int rand_ratio = 0;
  bool check_fps = true;
  bool user_timestamp = false;
  bool vsync = true;
  bool rtcp = false;
  float rtcp_loss = 0.002f; /* simulated RX loss rate of a burst */
  uint16_t rtcp_burst = 1;  /* most packets in one burst */
  bool tx_ext = false;
  bool rx_ext = false;
  bool interlace = false;
  uint32_t ssrc = 0;
  bool block_get = false;
  bool codec_block_get = false;
  bool derive = false;
  bool receive_incomplete = false;
};

constexpr uint32_t kSt22SizeTagMagic = 0x53543232U;

struct St22RandSizeTracker {
  std::mutex mtx;
  int checked_frames = 0;
  int mismatch_cnt = 0;
  std::set<size_t> distinct_sizes_below_buf;

  void reset() {
    std::lock_guard<std::mutex> lk(mtx);
    checked_frames = 0;
    mismatch_cnt = 0;
    distinct_sizes_below_buf.clear();
  }
};

St22RandSizeTracker g_rand_size_tracker;

struct St22EncoderTraits {
  using SessionHandle = st22p_encode_session;
  using PrivHandle = st22_encode_priv;
  using CreateReq = struct st22_encoder_create_req;
  using FrameMeta = struct st22_encode_frame_meta;

  static bool use_block_get(struct st_tests_context* ctx) {
    return ctx->encoder_use_block_get;
  }

  static void on_create_req(struct st_tests_context* ctx, CreateReq* req,
                            int& sleep_time_us) {
    req->max_codestream_size = req->codestream_size;
    if (ctx->encoder_use_block_get) req->resp_flag |= ST22_ENCODER_RESP_FLAG_BLOCK_GET;
    double fps = st_frame_rate(req->fps);
    if (fps == 0.0) fps = 60;
    sleep_time_us = static_cast<int>(1000 * 1000 / fps * 8 / 10);
  }

  static void set_block_timeout(SessionHandle s, uint64_t ns) {
    st22_encoder_set_block_timeout(s, ns);
  }

  static void wake_block(SessionHandle s) {
    st22_encoder_wake_block(s);
  }

  static FrameMeta* get_frame(SessionHandle s) {
    return st22_encoder_get_frame(s);
  }

  static int put_frame(SessionHandle s, FrameMeta* f, int result) {
    return st22_encoder_put_frame(s, f, result);
  }

  static void poison_failed_frame(const CreateReq& req, FrameMeta* f) {
    if (!f || !f->dst || !f->dst->addr[0]) return;
    /* Keep size > ST22_ENCODE_MIN_FRAME_SZ so ignoring result < 0 sends poisoned bytes.
     */
    constexpr size_t kMinValidCodestreamSz =
        5 * static_cast<size_t>(MTL_PKT_MAX_RTP_BYTES) + 64;
    size_t sz = req.max_codestream_size;
    if (sz > kMinValidCodestreamSz) sz = kMinValidCodestreamSz;
    if (sz > f->dst->buffer_size) sz = f->dst->buffer_size;
    f->dst->data_size = sz;
    auto* base = static_cast<uint8_t*>(f->dst->addr[0]);
    const size_t head = sz < 64 ? sz : 64;
    memset(base, 0xDE, head);
    constexpr size_t kShaLen = static_cast<size_t>(SHA256_DIGEST_LENGTH);
    if (sz >= kShaLen) {
      memset(base + sz - kShaLen, 0xDE, kShaLen);
    }
  }

  static int process_frame(const CreateReq& req, FrameMeta* f, int sleep_time_us,
                           int rand_ratio, int& frame_cnt) {
    size_t codestream_size = req.max_codestream_size;
    if (f->src->width != req.width || f->dst->width != req.width ||
        f->src->height != req.height || f->dst->height != req.height ||
        f->src->fmt != req.input_fmt || f->dst->fmt != req.output_fmt) {
      return -EIO;
    }

    /* copy src sha to the start of encode frame */
    memcpy(
        f->dst->addr[0],
        static_cast<uint8_t*>(f->src->addr[0]) + f->src->data_size - SHA256_DIGEST_LENGTH,
        SHA256_DIGEST_LENGTH);
    if (sleep_time_us > 0) st_usleep(static_cast<unsigned int>(sleep_time_us));
    if (rand_ratio > 0) {
      int ratio =
          100 - static_cast<int>(next_prng_u64() % static_cast<uint64_t>(rand_ratio));
      codestream_size = codestream_size * static_cast<size_t>(ratio) / 100;
    }
    constexpr size_t kShaLen = static_cast<size_t>(SHA256_DIGEST_LENGTH);
    if (codestream_size >= kShaLen + 2 * sizeof(uint32_t)) {
      auto* tag = static_cast<uint8_t*>(f->dst->addr[0]) + kShaLen;
      const uint32_t magic = kSt22SizeTagMagic;
      const uint32_t encoded_sz = static_cast<uint32_t>(codestream_size);
      memcpy(tag, &magic, sizeof(magic));
      memcpy(tag + sizeof(magic), &encoded_sz, sizeof(encoded_sz));
    }
    f->dst->data_size = codestream_size;
    frame_cnt++;
    return 0;
  }
};

struct St22DecoderTraits {
  using SessionHandle = st22p_decode_session;
  using PrivHandle = st22_decode_priv;
  using CreateReq = struct st22_decoder_create_req;
  using FrameMeta = struct st22_decode_frame_meta;
  /* Use a coprime interval vs encoder so failed TX frames never phase-lock
   * with RX decoder failures and silently cancel out. */
  static constexpr int kFailIntervalDelta = 1;

  static bool use_block_get(struct st_tests_context* ctx) {
    return ctx->decoder_use_block_get;
  }

  static void on_create_req(struct st_tests_context* ctx, CreateReq* req,
                            int& sleep_time_us) {
    if (ctx->decoder_use_block_get) req->resp_flag |= ST22_DECODER_RESP_FLAG_BLOCK_GET;
    double fps = st_frame_rate(req->fps);
    if (fps == 0.0) fps = 60;
    sleep_time_us = static_cast<int>(1000 * 1000 / fps * 8 / 10);
  }

  static void set_block_timeout(SessionHandle s, uint64_t ns) {
    st22_decoder_set_block_timeout(s, ns);
  }

  static void wake_block(SessionHandle s) {
    st22_decoder_wake_block(s);
  }

  static FrameMeta* get_frame(SessionHandle s) {
    return st22_decoder_get_frame(s);
  }

  static int put_frame(SessionHandle s, FrameMeta* f, int result) {
    return st22_decoder_put_frame(s, f, result);
  }

  static int process_frame(const CreateReq& req, FrameMeta* f, int sleep_time_us,
                           int rand_ratio, int& frame_cnt) {
    if (f->src->width != req.width || f->dst->width != req.width ||
        f->src->height != req.height || f->dst->height != req.height ||
        f->src->fmt != req.input_fmt || f->dst->fmt != req.output_fmt ||
        f->src->data_size > f->src->buffer_size) {
      return -EIO;
    }

    if (rand_ratio > 0) {
      constexpr size_t kShaLen = static_cast<size_t>(SHA256_DIGEST_LENGTH);
      uint32_t magic = 0;
      uint32_t expected_sz = 0;
      if (f->src->data_size >= kShaLen + 2 * sizeof(uint32_t)) {
        const auto* tag = static_cast<const uint8_t*>(f->src->addr[0]) + kShaLen;
        memcpy(&magic, tag, sizeof(magic));
        memcpy(&expected_sz, tag + sizeof(magic), sizeof(expected_sz));
      }
      std::lock_guard<std::mutex> lk(g_rand_size_tracker.mtx);
      g_rand_size_tracker.checked_frames++;
      if (magic != kSt22SizeTagMagic ||
          f->src->data_size != static_cast<size_t>(expected_sz)) {
        g_rand_size_tracker.mismatch_cnt++;
      }
      if (f->src->data_size < f->src->buffer_size) {
        g_rand_size_tracker.distinct_sizes_below_buf.insert(f->src->data_size);
      }
    }

    /* copy sha to the end of decode frame */
    memcpy(
        static_cast<uint8_t*>(f->dst->addr[0]) + f->dst->data_size - SHA256_DIGEST_LENGTH,
        f->src->addr[0], SHA256_DIGEST_LENGTH);
    if (sleep_time_us > 0) st_usleep(static_cast<unsigned int>(sleep_time_us));
    frame_cnt++;
    return 0;
  }
};

using St22MockEncoder = mtl_test::MockPluginPool<St22EncoderTraits>;
using St22MockDecoder = mtl_test::MockPluginPool<St22DecoderTraits>;

}  // namespace

int st_test_st22_plugin_unregister(struct st_tests_context* ctx) {
  if (ctx->decoder_dev_handle) {
    st22_decoder_unregister(ctx->decoder_dev_handle);
    ctx->decoder_dev_handle = NULL;
  }
  if (ctx->encoder_dev_handle) {
    st22_encoder_unregister(ctx->encoder_dev_handle);
    ctx->encoder_dev_handle = NULL;
  }
  return 0;
}

int st_test_st22_plugin_register(struct st_tests_context* ctx) {
  auto st = ctx->handle;

  struct st22_decoder_dev d_dev = {};
  d_dev.name = "st22_test_decoder";
  d_dev.priv = ctx;
  d_dev.target_device = ST_PLUGIN_DEVICE_TEST;
  d_dev.input_fmt_caps = ST_FMT_CAP_JPEGXS_CODESTREAM | ST_FMT_CAP_H264_CBR_CODESTREAM;
  d_dev.output_fmt_caps = ST_FMT_CAP_YUV422PLANAR10LE | ST_FMT_CAP_YUV422PLANAR8;
  d_dev.create_session = St22MockDecoder::create_session;
  d_dev.free_session = St22MockDecoder::free_session;
  d_dev.notify_frame_available = St22MockDecoder::notify_frame_available;
  ctx->decoder_dev_handle = st22_decoder_register(st, &d_dev);
  if (!ctx->decoder_dev_handle) {
    err("%s, decoder register fail\n", __func__);
    return -EIO;
  }

  struct st22_encoder_dev e_dev = {};
  e_dev.name = "st22_test_encoder";
  e_dev.priv = ctx;
  e_dev.target_device = ST_PLUGIN_DEVICE_TEST;
  e_dev.input_fmt_caps = ST_FMT_CAP_YUV422PLANAR10LE | ST_FMT_CAP_YUV422PLANAR8;
  e_dev.output_fmt_caps = ST_FMT_CAP_JPEGXS_CODESTREAM | ST_FMT_CAP_H264_CBR_CODESTREAM;
  e_dev.create_session = St22MockEncoder::create_session;
  e_dev.free_session = St22MockEncoder::free_session;
  e_dev.notify_frame_available = St22MockEncoder::notify_frame_available;
  ctx->encoder_dev_handle = st22_encoder_register(st, &e_dev);
  if (!ctx->encoder_dev_handle) {
    err("%s, encoder register fail\n", __func__);
    st_test_st22_plugin_unregister(ctx);
    return -EIO;
  }

  info("%s, succ\n", __func__);
  return 0;
}

template <typename Dev, typename ScopedDev, typename CreateFn, typename FreeFn,
          typename RegFn>
void verify_codec_plugin_reg(mtl_handle st, Dev dev, CreateFn noop_create,
                             FreeFn noop_free, RegFn reg_fn) {
  dev.create_session = nullptr;
  dev.free_session = noop_free;
  EXPECT_EQ(reg_fn(st, &dev), nullptr);

  dev.create_session = noop_create;
  dev.free_session = nullptr;
  EXPECT_EQ(reg_fn(st, &dev), nullptr);

  dev.free_session = noop_free;
  /* Exceed the 8-slot plugin table so a no-op unregister fails cleanly. */
  constexpr int kRegUnregCycles = 10;
  for (int i = 0; i < kRegUnregCycles; ++i) {
    ScopedDev handle(reg_fn(st, &dev));
    ASSERT_TRUE(static_cast<bool>(handle)) << "plugin register failed on cycle " << i;
    handle.reset();
  }
}

static void st22p_tx_ops_init(tests_context* st22, struct st22p_tx_ops* ops_tx);
static void st22p_rx_ops_init(tests_context* st22, struct st22p_rx_ops* ops_rx);

MTL_MARK(St22p, codec_plugin_register_unregister, "st22_codec,st22p_tx,st22p_rx",
         "ST22P_BASE,CODEC_PLUGIN", "api_contract,negative,lifecycle",
         "Validate ST22 encoder and decoder plugin registration, null callbacks, 10 "
         "register/unregister cycles, and -EBUSY while in use.");
TEST(St22p, codec_plugin_register_unregister) {
  auto st = st_test_ctx()->handle;

  struct st22_encoder_dev edev = {};
  edev.name = "st22_test_enc_reg";
  edev.target_device = ST_PLUGIN_DEVICE_TEST_INTERNAL;
  edev.input_fmt_caps = ST_FMT_CAP_YUV422PLANAR10LE;
  edev.output_fmt_caps = ST_FMT_CAP_JPEGXS_CODESTREAM;
  verify_codec_plugin_reg<struct st22_encoder_dev, ScopedSt22EncoderDev>(
      st, edev,
      +[](void*, st22p_encode_session,
          struct st22_encoder_create_req*) -> st22_encode_priv { return nullptr; },
      +[](void*, st22_encode_priv) -> int { return 0; }, st22_encoder_register);

  struct st22_decoder_dev ddev = {};
  ddev.name = "st22_test_dec_reg";
  ddev.target_device = ST_PLUGIN_DEVICE_TEST_INTERNAL;
  ddev.input_fmt_caps = ST_FMT_CAP_JPEGXS_CODESTREAM;
  ddev.output_fmt_caps = ST_FMT_CAP_YUV422PLANAR10LE;
  verify_codec_plugin_reg<struct st22_decoder_dev, ScopedSt22DecoderDev>(
      st, ddev,
      +[](void*, st22p_decode_session,
          struct st22_decoder_create_req*) -> st22_decode_priv { return nullptr; },
      +[](void*, st22_decode_priv) -> int { return 0; }, st22_decoder_register);

  /* Active session must hold a plugin ref_cnt so unregister fails with -EBUSY. */
  auto* ctx = st_test_ctx();
  {
    struct st22_encoder_dev busy_edev = edev;
    busy_edev.name = "st22_test_enc_busy";
    busy_edev.create_session = +[](void*, st22p_encode_session,
                                   struct st22_encoder_create_req*) -> st22_encode_priv {
      return reinterpret_cast<st22_encode_priv>(static_cast<uintptr_t>(0x1));
    };
    busy_edev.free_session = +[](void*, st22_encode_priv) -> int { return 0; };
    ScopedSt22EncoderDev enc_dev(st22_encoder_register(st, &busy_edev));
    ASSERT_TRUE(static_cast<bool>(enc_dev));

    auto tx_ctx = make_st22p_context(ctx, 0, 2);
    struct st22p_tx_ops ops_tx;
    st22p_tx_ops_init(tx_ctx.get(), &ops_tx);
    ops_tx.device = ST_PLUGIN_DEVICE_TEST_INTERNAL;
    ScopedSt22pTx tx_h(st22p_tx_create(st, &ops_tx));
    ASSERT_TRUE(static_cast<bool>(tx_h));
    const int unreg_ret = st22_encoder_unregister(enc_dev.get());
    EXPECT_EQ(unreg_ret, -EBUSY);
    if (unreg_ret == 0) {
      /* Avoid double-free if a broken implementation ignored ref_cnt. */
      (void)enc_dev.release();
    }
    tx_h.reset();
  }
  {
    struct st22_decoder_dev busy_ddev = ddev;
    busy_ddev.name = "st22_test_dec_busy";
    busy_ddev.create_session = +[](void*, st22p_decode_session,
                                   struct st22_decoder_create_req*) -> st22_decode_priv {
      return reinterpret_cast<st22_decode_priv>(static_cast<uintptr_t>(0x1));
    };
    busy_ddev.free_session = +[](void*, st22_decode_priv) -> int { return 0; };
    ScopedSt22DecoderDev dec_dev(st22_decoder_register(st, &busy_ddev));
    ASSERT_TRUE(static_cast<bool>(dec_dev));

    auto rx_ctx = make_st22p_context(ctx, 0, 2);
    struct st22p_rx_ops ops_rx;
    st22p_rx_ops_init(rx_ctx.get(), &ops_rx);
    ops_rx.device = ST_PLUGIN_DEVICE_TEST_INTERNAL;
    ScopedSt22pRx rx_h(st22p_rx_create(st, &ops_rx));
    ASSERT_TRUE(static_cast<bool>(rx_h));
    const int unreg_ret = st22_decoder_unregister(dec_dev.get());
    EXPECT_EQ(unreg_ret, -EBUSY);
    if (unreg_ret == 0) {
      (void)dec_dev.release();
    }
    rx_h.reset();
  }
}

static int test_st22p_frame_available(void* priv) {
  auto* s = static_cast<tests_context*>(priv);
  std::lock_guard<std::mutex> lck(s->mtx);
  s->cv.notify_all();
  return 0;
}

static int test_st22p_tx_frame_done(void* priv, struct st_frame* frame) {
  auto* s = static_cast<St22pContext*>(priv);
  if (!get_handle(s)) return -EIO;

  atomic_inc(s->fb_send_done);
  if (!(frame->flags & ST_FRAME_FLAG_EXT_BUF)) return 0;

  const size_t n = s->ext_frames.count();
  for (size_t i = 0; i < n; ++i) {
    if (frame->addr[0] == s->ext_frames.frames()[i].addr[0]) {
      s->ext_frames.release_slot(i);
      dbg("%s(%zu), frame done at %d\n", __func__, i, s->idx);
      return 0;
    }
  }

  err("%s(%d), unknown frame_addr %p\n", __func__, s->idx, frame->addr[0]);
  return 0;
}

static int test_st22p_rx_query_ext_frame(void* priv, st_ext_frame* ext_frame,
                                         struct st22_rx_frame_meta* /*meta*/) {
  auto* s = static_cast<St22pContext*>(priv);
  if (!get_handle(s)) return -EIO;

  const size_t n = s->ext_frames.count();
  if (n == 0) return -EIO;

  const size_t start = static_cast<size_t>(s->ext_idx) % n;
  for (size_t attempt = 0; attempt < n; ++attempt) {
    const size_t i = (start + attempt) % n;
    if (!s->ext_frames.try_acquire_slot(i)) continue;

    *ext_frame = s->ext_frames.frames()[i];
    ext_frame->opaque = s->ext_frames.in_use_slot(i);
    dbg("%s(%d), set ext frame %zu(%p) to use\n", __func__, s->idx, i,
        ext_frame->addr[0]);
    s->ext_idx = static_cast<int>((i + 1) % n);
    return 0;
  }

  err("%s(%d), all %zu ext frames in use\n", __func__, s->idx, n);
  return -EIO;
}

static void st22p_tx_ops_init(tests_context* st22, struct st22p_tx_ops* ops_tx) {
  auto ctx = st22->ctx;

  memset(ops_tx, 0, sizeof(*ops_tx));
  ops_tx->name = "st22p_test";
  ops_tx->priv = st22;
  ops_tx->port.num_port = 1;
  memcpy(ops_tx->port.dip_addr[MTL_SESSION_PORT_P], ctx->mcast_ip_addr[MTL_PORT_P],
         MTL_IP_ADDR_LEN);
  snprintf(ops_tx->port.port[MTL_SESSION_PORT_P], MTL_PORT_MAX_LEN, "%s",
           ctx->para.port[MTL_PORT_P]);
  ops_tx->port.udp_port[MTL_SESSION_PORT_P] = ST22P_TEST_UDP_PORT + st22->idx;
  ops_tx->port.payload_type = ST22P_TEST_PAYLOAD_TYPE;
  ops_tx->width = 1920;
  ops_tx->height = 1080;
  ops_tx->fps = ST_FPS_P59_94;
  ops_tx->input_fmt = ST_FRAME_FMT_YUV422PLANAR10LE;
  ops_tx->pack_type = ST22_PACK_CODESTREAM;
  ops_tx->codec = ST22_CODEC_JPEGXS;
  ops_tx->device = ST_PLUGIN_DEVICE_TEST;
  ops_tx->quality = ST22_QUALITY_MODE_QUALITY;
  ops_tx->framebuff_cnt = st22->fb_cnt;
  ops_tx->notify_frame_available = test_st22p_frame_available;
  st22->frame_size =
      st_frame_size(ops_tx->input_fmt, ops_tx->width, ops_tx->height, false);
  ops_tx->codestream_size = st22->frame_size / 8;
  ops_tx->notify_event = test_ctx_notify_event;
}

static void st22p_rx_ops_init(tests_context* st22, struct st22p_rx_ops* ops_rx) {
  auto ctx = st22->ctx;

  memset(ops_rx, 0, sizeof(*ops_rx));
  ops_rx->name = "st22p_test";
  ops_rx->priv = st22;
  ops_rx->port.num_port = 1;
  memcpy(ops_rx->port.ip_addr[MTL_SESSION_PORT_P], ctx->mcast_ip_addr[MTL_PORT_P],
         MTL_IP_ADDR_LEN);
  snprintf(ops_rx->port.port[MTL_SESSION_PORT_P], MTL_PORT_MAX_LEN, "%s",
           ctx->para.port[MTL_PORT_R]);
  ops_rx->port.udp_port[MTL_SESSION_PORT_P] = ST22P_TEST_UDP_PORT + st22->idx;
  ops_rx->port.payload_type = ST22P_TEST_PAYLOAD_TYPE;
  ops_rx->width = 1920;
  ops_rx->height = 1080;
  ops_rx->fps = ST_FPS_P59_94;
  ops_rx->output_fmt = ST_FRAME_FMT_YUV422PLANAR10LE;
  ops_rx->pack_type = ST22_PACK_CODESTREAM;
  ops_rx->codec = ST22_CODEC_JPEGXS;
  ops_rx->device = ST_PLUGIN_DEVICE_TEST;
  ops_rx->framebuff_cnt = st22->fb_cnt;
  ops_rx->notify_frame_available = test_st22p_frame_available;
  st22->frame_size =
      st_frame_size(ops_rx->output_fmt, ops_rx->width, ops_rx->height, false);
  ops_rx->notify_event = test_ctx_notify_event;
}

/* A session on a plugin's device keeps the plugin registered until it is freed */
static void plugin_unregister_busy_test(bool tx) {
  auto ctx = (struct st_tests_context*)st_test_ctx();
  auto st = ctx->handle;
  const char* so_name = "libst_plugin_st22_sample.so";
  st22p_tx_handle tx_handle = nullptr;
  st22p_rx_handle rx_handle = nullptr;

  if (!tx && ctx->para.num_ports < 2) {
    info("%s, dual port should be enabled\n", __func__);
    return;
  }

  /* sessions take the first capable device, so only this plugin may be loaded */
  std::vector<std::string> preloaded = st_test_plugins_unload(st);
  EXPECT_EQ(st_plugin_register(st, so_name), 0);
  int plugins_nb = st_get_plugins_nb(st);

  auto st22 = std::make_unique<tests_context>();
  st22->ctx = ctx;
  st22->fb_cnt = 3;
  if (tx) {
    struct st22p_tx_ops ops_tx;
    st22p_tx_ops_init(st22.get(), &ops_tx);
    ops_tx.device = ST_PLUGIN_DEVICE_CPU;
    tx_handle = st22p_tx_create(st, &ops_tx);
    EXPECT_NE(tx_handle, nullptr);
  } else {
    struct st22p_rx_ops ops_rx;
    st22p_rx_ops_init(st22.get(), &ops_rx);
    ops_rx.device = ST_PLUGIN_DEVICE_CPU;
    rx_handle = st22p_rx_create(st, &ops_rx);
    EXPECT_NE(rx_handle, nullptr);
  }

  if (tx_handle || rx_handle) {
    EXPECT_EQ(st_plugin_unregister(st, so_name), -EBUSY);
    EXPECT_EQ(st_get_plugins_nb(st), plugins_nb);
    EXPECT_EQ(tx ? st22p_tx_free(tx_handle) : st22p_rx_free(rx_handle), 0);
  }
  EXPECT_EQ(st_plugin_unregister(st, so_name), 0);
  EXPECT_EQ(st_get_plugins_nb(st), plugins_nb - 1);
  st_test_plugins_reload(st, preloaded);
}

MTL_MARK(St22p, plugin_unregister_busy_tx, "st_plugin,st22p_tx", "PLUGIN",
         "lifecycle,negative,api_contract",
         "Open a st22p TX session on an encoder plugin and verify st_plugin_unregister "
         "returns -EBUSY until the session is freed.");
TEST(St22p, plugin_unregister_busy_tx) {
  plugin_unregister_busy_test(true);
}
MTL_MARK(St22p, plugin_unregister_busy_rx, "st_plugin,st22p_rx", "PLUGIN",
         "lifecycle,negative,api_contract",
         "Open a st22p RX session on a decoder plugin and verify st_plugin_unregister "
         "returns -EBUSY until the session is freed.");
TEST(St22p, plugin_unregister_busy_rx) {
  plugin_unregister_busy_test(false);
}

static void st22p_tx_assert_cnt(int expect_s22_tx_cnt) {
  auto ctx = st_test_ctx();
  struct st_var_info var;
  EXPECT_GE(st_get_var_info(ctx->handle, &var), 0);
  EXPECT_EQ(var.st22_tx_sessions_cnt, expect_s22_tx_cnt);
}

static void st22p_rx_assert_cnt(int expect_s22_rx_cnt) {
  auto ctx = st_test_ctx();
  struct st_var_info var;
  EXPECT_GE(st_get_var_info(ctx->handle, &var), 0);
  EXPECT_EQ(var.st22_rx_sessions_cnt, expect_s22_rx_cnt);
}

MTL_MARK(St22p, tx_create_free_mix, "st22p_tx", "ST22P_BASE", "lifecycle",
         "Create and free ST22p TX sessions in mixed batches and verify session and "
         "scheduler counts return to baseline.");
TEST(St22p, tx_create_free_mix) {
  mtl_test::verify_create_free<struct st22p_tx_ops, st22p_tx_handle, st22p_tx_create,
                               st22p_tx_free>(st22p_tx_ops_init, st22p_tx_assert_cnt, 2,
                                              3, 4);
}
MTL_MARK(St22p, rx_create_free_mix, "st22p_rx", "ST22P_BASE", "lifecycle",
         "Create and free ST22p RX sessions in mixed batches and verify session and "
         "scheduler counts return to baseline.");
TEST(St22p, rx_create_free_mix) {
  mtl_test::verify_create_free<struct st22p_rx_ops, st22p_rx_handle, st22p_rx_create,
                               st22p_rx_free>(st22p_rx_ops_init, st22p_rx_assert_cnt, 2,
                                              3, 4);
}
MTL_MARK(St22p, tx_create_free_max, "st22p_tx", "ST22P_BASE", "lifecycle",
         "Allocate ST22p TX sessions to maximum capacity, free all handles, and verify "
         "scheduler count and resource reclamation.");
TEST(St22p, tx_create_free_max) {
  mtl_test::verify_create_free_max<struct st22p_tx_ops, st22p_tx_handle, st22p_tx_create,
                                   st22p_tx_free>(st22p_tx_ops_init, st22p_tx_assert_cnt,
                                                  TEST_CREATE_FREE_MAX);
}
MTL_MARK(St22p, rx_create_free_max, "st22p_rx", "ST22P_BASE", "lifecycle",
         "Allocate ST22p RX sessions to maximum capacity, free all handles, and verify "
         "scheduler count and resource reclamation.");
TEST(St22p, rx_create_free_max) {
  mtl_test::verify_create_free_max<struct st22p_rx_ops, st22p_rx_handle, st22p_rx_create,
                                   st22p_rx_free>(st22p_rx_ops_init, st22p_rx_assert_cnt,
                                                  TEST_CREATE_FREE_MAX);
}
MTL_MARK(St22p, tx_create_expect_fail, "st22p_tx", "ST22P_BASE", "api_contract,negative",
         "Verify st22p_tx_create rejects invalid num_port values (0, 3, 100, -1, or 2 on "
         "single-port hosts).");
TEST(St22p, tx_create_expect_fail) {
  mtl_test::verify_invalid_ports<struct st22p_tx_ops, st22p_tx_handle, st22p_tx_create,
                                 st22p_tx_free>(st22p_tx_ops_init);
}
MTL_MARK(St22p, rx_create_expect_fail, "st22p_rx", "ST22P_BASE", "api_contract,negative",
         "Verify st22p_rx_create rejects invalid num_port values (0, 3, 100, -1, or 2 on "
         "single-port hosts).");
TEST(St22p, rx_create_expect_fail) {
  mtl_test::verify_invalid_ports<struct st22p_rx_ops, st22p_rx_handle, st22p_rx_create,
                                 st22p_rx_free>(st22p_rx_ops_init);
}
MTL_MARK(St22p, tx_create_expect_fail_fb_cnt, "st22p_tx", "ST22P_BASE",
         "api_contract,negative",
         "Verify st22p_tx_create rejects invalid framebuff_cnt values 1 and "
         "ST22_FB_MAX_COUNT + 1.");
TEST(St22p, tx_create_expect_fail_fb_cnt) {
  mtl_test::verify_invalid_fb_cnt<struct st22p_tx_ops, st22p_tx_handle, st22p_tx_create,
                                  st22p_tx_free>(st22p_tx_ops_init, 1);
  mtl_test::verify_invalid_fb_cnt<struct st22p_tx_ops, st22p_tx_handle, st22p_tx_create,
                                  st22p_tx_free>(st22p_tx_ops_init,
                                                 ST22_FB_MAX_COUNT + 1);
}
MTL_MARK(St22p, rx_create_expect_fail_fb_cnt, "st22p_rx", "ST22P_BASE",
         "api_contract,negative",
         "Verify st22p_rx_create rejects invalid framebuff_cnt values 1 and "
         "ST22_FB_MAX_COUNT + 1.");
TEST(St22p, rx_create_expect_fail_fb_cnt) {
  mtl_test::verify_invalid_fb_cnt<struct st22p_rx_ops, st22p_rx_handle, st22p_rx_create,
                                  st22p_rx_free>(st22p_rx_ops_init, 1);
  mtl_test::verify_invalid_fb_cnt<struct st22p_rx_ops, st22p_rx_handle, st22p_rx_create,
                                  st22p_rx_free>(st22p_rx_ops_init,
                                                 ST22_FB_MAX_COUNT + 1);
}
MTL_MARK(St22p, tx_query_params, "st22p_tx", "ST22P_BASE", "api_contract,negative",
         "Verify st22p_tx_frame_size matches expected size and st22p_tx_get_fb_addr "
         "returns distinct pointers in range and null OOB.");
TEST(St22p, tx_query_params) {
  auto ctx = st_test_ctx();
  constexpr uint16_t kFbCnt = 3;
  auto test_ctx = mtl_test::make_context(ctx, 0, kFbCnt);

  struct st22p_tx_ops ops;
  st22p_tx_ops_init(test_ctx.get(), &ops);
  ScopedSt22pTx handle(st22p_tx_create(ctx->handle, &ops));
  ASSERT_TRUE(static_cast<bool>(handle));

  EXPECT_EQ(st22p_tx_frame_size(handle.get()), test_ctx->frame_size);
  void* addrs[kFbCnt] = {};
  for (uint16_t idx = 0; idx < kFbCnt; idx++) {
    addrs[idx] = st22p_tx_get_fb_addr(handle.get(), idx);
    EXPECT_NE(addrs[idx], nullptr);
    for (uint16_t prev = 0; prev < idx; prev++) {
      EXPECT_NE(addrs[idx], addrs[prev]);
    }
  }
  EXPECT_EQ(st22p_tx_get_fb_addr(handle.get(), kFbCnt), nullptr);
  EXPECT_EQ(st22p_tx_get_fb_addr(handle.get(), kFbCnt * 2), nullptr);
}
MTL_MARK(St22p, rx_query_params, "st22p_rx", "ST22P_BASE", "api_contract,negative",
         "Verify st22p_rx_frame_size matches expected size and st22p_rx_get_fb_addr "
         "returns distinct pointers in range and null OOB.");
TEST(St22p, rx_query_params) {
  auto ctx = st_test_ctx();
  constexpr uint16_t kFbCnt = 3;
  auto test_ctx = mtl_test::make_context(ctx, 0, kFbCnt);

  struct st22p_rx_ops ops;
  st22p_rx_ops_init(test_ctx.get(), &ops);
  ScopedSt22pRx handle(st22p_rx_create(ctx->handle, &ops));
  ASSERT_TRUE(static_cast<bool>(handle));

  EXPECT_EQ(st22p_rx_frame_size(handle.get()), test_ctx->frame_size);
  void* addrs[kFbCnt] = {};
  for (uint16_t idx = 0; idx < kFbCnt; idx++) {
    addrs[idx] = st22p_rx_get_fb_addr(handle.get(), idx);
    EXPECT_NE(addrs[idx], nullptr);
    for (uint16_t prev = 0; prev < idx; prev++) {
      EXPECT_NE(addrs[idx], addrs[prev]);
    }
  }
  EXPECT_EQ(st22p_rx_get_fb_addr(handle.get(), kFbCnt), nullptr);
  EXPECT_EQ(st22p_rx_get_fb_addr(handle.get(), kFbCnt * 2), nullptr);
}

template <typename GetFn>
static struct st_frame* st22p_get_frame_or_wait(St22pContext* s, GetFn&& get_fn) {
  struct st_frame* frame = get_fn();
  if (frame || s->block_get) return frame;
  std::unique_lock<std::mutex> lck(s->mtx);
  frame = get_fn();
  if (!frame && !s->stop) s->cv.wait(lck);
  return frame;
}

static void populate_st22p_tx_sha(St22pContext* ctx, st22p_tx_handle handle,
                                  bool tx_ext) {
  const size_t frame_size = ctx->frame_size;
  for (int frame = 0; frame < ST22_TEST_SHA_HIST_NUM; frame++) {
    uint8_t* fb = tx_ext ? (ctx->ext_frames.data() + frame * frame_size)
                         : (uint8_t*)st22p_tx_get_fb_addr(handle, frame);
    ASSERT_NE(fb, nullptr);
    st_test_rand_data(fb, frame_size,
                      static_cast<uint8_t>(ctx->idx * ST22_TEST_SHA_HIST_NUM + frame));
    SHA256((unsigned char*)fb, frame_size, ctx->shas[frame]);
    test_sha_dump("st22p_tx", ctx->shas[frame]);
    memcpy(fb + frame_size - SHA256_DIGEST_LENGTH, ctx->shas[frame],
           SHA256_DIGEST_LENGTH);
  }
}

static void test_st22p_tx_frame_thread(St22pContext* s) {
  auto handle = static_cast<st22p_tx_handle>(get_handle(s));

  dbg("%s(%d), start\n", __func__, s->idx);
  while (!s->stop) {
    struct st_frame* frame =
        st22p_get_frame_or_wait(s, [handle]() { return st22p_tx_get_frame(handle); });
    if (!frame) continue;
    if (frame->data_size != s->frame_size || frame->buffer_size != s->frame_size ||
        frame->width != s->width || frame->height != s->height || frame->fmt != s->fmt) {
      atomic_inc(s->incomplete_frame_cnt);
    }
    if (s->user_timestamp) {
      const int sent = mtl_test::tx_frames(s);
      frame->tfmt = ST10_TIMESTAMP_FMT_MEDIA_CLK;
      frame->timestamp = sent + 1; /* add one to avoid zero timestamp */
      dbg("%s(%d), timestamp %d\n", __func__, s->idx, sent);
    }
    if (s->ext_frames.count() > 0) {
      const size_t n = s->ext_frames.count();
      size_t slot = static_cast<size_t>(s->ext_idx) % n;
      bool acquired = false;
      while (!s->stop) {
        for (size_t attempt = 0; attempt < n; ++attempt) {
          const size_t cand = (slot + attempt) % n;
          if (s->ext_frames.try_acquire_slot(cand)) {
            slot = cand;
            acquired = true;
            break;
          }
        }
        if (acquired) break;
        std::this_thread::yield();
      }
      if (!acquired) {
        st22p_tx_put_frame_abort(handle, frame);
        break;
      }
      int ret = st22p_tx_put_ext_frame(handle, frame, &s->ext_frames.frames()[slot]);
      if (ret < 0) {
        s->ext_frames.release_slot(slot);
        st22p_tx_put_frame_abort(handle, frame);
        err("%s, put ext framebuffer fail %d fb_idx %zu\n", __func__, ret, slot);
        continue;
      }
      s->ext_idx = static_cast<int>((slot + 1) % n);
    } else {
      st22p_tx_put_frame(handle, frame);
    }
    atomic_inc(s->fb_send);
  }
  dbg("%s(%d), stop\n", __func__, s->idx);
}

static void test_st22p_rx_frame_thread(St22pContext* s) {
  auto handle = static_cast<st22p_rx_handle>(get_handle(s));

  dbg("%s(%d), start\n", __func__, s->idx);
  while (!s->stop) {
    struct st_frame* frame =
        st22p_get_frame_or_wait(s, [handle]() { return st22p_rx_get_frame(handle); });
    if (!frame) continue;

    auto* in_use = static_cast<std::atomic<bool>*>(frame->opaque);

    if (!(s->expect_incomplete && frame->status == ST_FRAME_STATUS_CORRUPTED) &&
        (frame->data_size != s->frame_size || frame->buffer_size < s->frame_size ||
         frame->width != s->width || frame->height != s->height || frame->fmt != s->fmt ||
         frame->timestamp == 0)) {
      atomic_inc(s->incomplete_frame_cnt);
    }
    dbg("%s(%d), timestamp %" PRIu64 "\n", __func__, s->idx, frame->timestamp);

    if (s->expect_incomplete && frame->status == ST_FRAME_STATUS_CORRUPTED) {
      std::lock_guard<std::mutex> lock(s->incomplete_mtx);
      if (s->incomplete_data_size == 0) {
        s->incomplete_data_size = frame->data_size;
        s->incomplete_total_size = s->frame_size;
        s->incomplete_pkts_recv = frame->pkts_recv[MTL_SESSION_PORT_P];
        s->incomplete_status = frame->status;
        s->incomplete_rtp_timestamp = frame->rtp_timestamp;
        const auto* bytes = static_cast<const uint8_t*>(frame->addr[0]);
        s->incomplete_payload.assign(bytes, bytes + frame->data_size);
      }
    }

    if (s->user_timestamp && !s->user_pacing) {
      if (s->pre_timestamp && ((uint32_t)frame->timestamp - s->pre_timestamp) > 4) {
        atomic_inc(s->incomplete_frame_cnt);
        err("%s(%d), frame user timestamp %" PRIu64 " pre_timestamp %u\n", __func__,
            s->idx, frame->timestamp, s->pre_timestamp);
      }
      s->pre_timestamp = (uint32_t)frame->timestamp;
    }

    if (s->expect_interlaced) {
      if (!frame->interlaced) {
        s->interlace_meta_fail_cnt.fetch_add(1, std::memory_order_relaxed);
      } else if (frame->second_field) {
        s->second_field_cnt.fetch_add(1, std::memory_order_relaxed);
      } else {
        s->first_field_cnt.fetch_add(1, std::memory_order_relaxed);
      }
    }

    unsigned char* sha = nullptr;
    if (frame->data_size >= SHA256_DIGEST_LENGTH) {
      sha = static_cast<unsigned char*>(frame->addr[0]) + frame->data_size -
            SHA256_DIGEST_LENGTH;
    }
    bool matched = s->expect_incomplete && frame->status == ST_FRAME_STATUS_CORRUPTED;
    for (int i = 0; sha && i < ST22_TEST_SHA_HIST_NUM; i++) {
      if (!memcmp(sha, s->shas[i], SHA256_DIGEST_LENGTH)) {
        s->matched_tx0.fetch_add(1, std::memory_order_relaxed);
        matched = true;
        break;
      }
    }
    if (!matched && s->check_dual_sha && sha) {
      for (int i = 0; i < ST22_TEST_SHA_HIST_NUM; i++) {
        if (!memcmp(sha, s->alt_shas[i], SHA256_DIGEST_LENGTH)) {
          s->matched_tx1.fetch_add(1, std::memory_order_relaxed);
          matched = true;
          break;
        }
      }
    }
    if (!matched && sha) {
      test_sha_dump("st22p_rx_error_sha", sha);
      atomic_inc(s->sha_fail_cnt);
    }
    st22p_rx_put_frame(handle, frame);
    if (in_use && !in_use->exchange(false, std::memory_order_acq_rel)) {
      atomic_inc(s->incomplete_frame_cnt);
    }
    atomic_inc(s->fb_rec);
  }
  dbg("%s(%d), stop\n", __func__, s->idx);
}

static void st22p_rx_digest_test(const St22pDigestScenario& sc) {
  auto ctx = st_test_ctx();
  auto st = ctx->handle;

  /* All GTEST_SKIP() precondition checks MUST precede plugin state mutation. */
  MTL_TEST_REQUIRE_PORTS(ctx, 2);
  if (sc.tx_ext || sc.rx_ext) MTL_TEST_REQUIRE_IOVA_VA(ctx);
  uint64_t tx_bps = 0;
  for (const auto& s : sc.streams) {
    const size_t frame = sc.derive
                             ? static_cast<size_t>(s.width) * s.height
                             : st_frame_size(s.fmt, s.width, s.height, sc.interlace);
    tx_bps += mtl_test::codestream_bps(frame / s.compress_ratio, s.fps);
  }
  MTL_TEST_REQUIRE_LINK_BPS(tx_bps);

  mtl_test::ScopedPluginFaults plugin_cfg(ctx, sc.fail_interval, sc.timeout_interval,
                                          sc.timeout_ms, sc.rand_ratio,
                                          sc.codec_block_get);
  if (sc.rand_ratio > 0) g_rand_size_tracker.reset();

  const size_t sessions = sc.streams.size();
  std::vector<St22pTxSession> tx;
  std::vector<St22pRxSession> rx;
  mtl_test::ScopedMtlStart mtl_guard(st);
  std::vector<mtl_test::ScopedWorker> workers;
  std::vector<double> expect_framerate_tx(sessions);
  std::vector<double> expect_framerate_rx(sessions);
  tx.reserve(sessions);
  rx.reserve(sessions);

  for (size_t i = 0; i < sessions; i++) {
    const auto& stream = sc.streams[i];
    const uint16_t udp_port = ST22P_TEST_UDP_PORT + static_cast<uint16_t>(i * 2);

    expect_framerate_tx[i] = st_frame_rate(stream.fps);
    if (sc.timeout_interval) {
      expect_framerate_tx[i] =
          expect_framerate_tx[i] * (sc.timeout_interval - 1) / sc.timeout_interval;
    }

    tx.emplace_back();
    auto& s = tx.back();
    s.ctx = make_st22p_context(ctx, static_cast<int>(i), ST22_TEST_SHA_HIST_NUM);
    s.ctx->width = stream.width;
    s.ctx->height = stream.height;
    s.ctx->fmt = stream.fmt;
    s.ctx->user_timestamp = sc.user_timestamp;
    s.ctx->block_get = sc.block_get;

    struct st22p_tx_ops ops_tx;
    st22p_tx_ops_init(s.ctx.get(), &ops_tx);
    mtl_test::fill_tx_port(ops_tx.port, ctx, udp_port, ST22P_TEST_PAYLOAD_TYPE, sc.ssrc);
    ops_tx.width = stream.width;
    ops_tx.height = stream.height;
    ops_tx.fps = stream.fps;
    ops_tx.interlaced = sc.interlace;
    ops_tx.input_fmt = stream.fmt;
    ops_tx.codec = stream.codec;
    ops_tx.notify_frame_done = test_st22p_tx_frame_done;
    if (sc.block_get) {
      ops_tx.notify_frame_available = nullptr;
      ops_tx.flags |= ST22P_TX_FLAG_BLOCK_GET;
    }
    if (sc.user_timestamp) ops_tx.flags |= ST22P_TX_FLAG_USER_TIMESTAMP;
    if (sc.vsync) ops_tx.flags |= ST22P_TX_FLAG_ENABLE_VSYNC;
    if (sc.tx_ext) ops_tx.flags |= ST22P_TX_FLAG_EXT_FRAME;
    if (sc.rtcp) {
      if (!sc.receive_incomplete) ops_tx.flags |= ST22P_TX_FLAG_ENABLE_RTCP;
      ops_tx.rtcp.buffer_size = 512;
    }

    if (sc.derive) {
      ops_tx.codestream_size = ops_tx.width * ops_tx.height / stream.compress_ratio;
      s.ctx->frame_size = ops_tx.codestream_size;
    } else {
      s.ctx->frame_size =
          st_frame_size(ops_tx.input_fmt, ops_tx.width, ops_tx.height, ops_tx.interlaced);
      ops_tx.codestream_size = s.ctx->frame_size / stream.compress_ratio;
    }

    s.handle.reset(st22p_tx_create(st, &ops_tx));
    ASSERT_TRUE(static_cast<bool>(s.handle));
    EXPECT_EQ(s.ctx->frame_size, st22p_tx_frame_size(s.handle.get()));
    if (sc.block_get) {
      EXPECT_EQ(st22p_tx_set_block_timeout(s.handle.get(), NS_PER_S), 0);
    }

    if (sc.tx_ext) {
      ASSERT_TRUE(s.ctx->ext_frames.init(st, stream.fmt, stream.width, stream.height,
                                         sc.interlace, s.ctx->fb_cnt));
      info("%s, session %zu tx ext_frames %p\n", __func__, i, s.ctx->ext_frames.data());
    }

    populate_st22p_tx_sha(s.ctx.get(), s.handle.get(), sc.tx_ext);
    if (sc.receive_incomplete) {
      for (int fb = 0; fb < ST22_TEST_SHA_HIST_NUM; fb++) {
        const auto* bytes =
            static_cast<const uint8_t*>(st22p_tx_get_fb_addr(s.handle.get(), fb));
        ASSERT_NE(bytes, nullptr);
        memcpy(s.ctx->tx_prefix[fb], bytes, SHA256_DIGEST_LENGTH);
      }
    }
    if (::testing::Test::HasFatalFailure()) return;

    set_handle(s.ctx.get(), s.handle.get());
    st22p_tx_handle raw_h = s.handle.get();
    workers.emplace_back(
        s.ctx.get(), std::thread(test_st22p_tx_frame_thread, s.ctx.get()),
        sc.block_get ? std::function<void()>([raw_h]() { st22p_tx_wake_block(raw_h); })
                     : nullptr);
  }

  for (size_t i = 0; i < sessions; i++) {
    const auto& stream = sc.streams[i];
    const uint16_t udp_port = ST22P_TEST_UDP_PORT + static_cast<uint16_t>(i * 2);

    if (sc.fail_interval) {
      expect_framerate_tx[i] =
          expect_framerate_tx[i] * (sc.fail_interval - 1) / sc.fail_interval;
    }
    expect_framerate_rx[i] = expect_framerate_tx[i];

    rx.emplace_back();
    auto& s = rx.back();
    s.ctx = make_st22p_context(ctx, static_cast<int>(i), ST22_TEST_SHA_HIST_NUM);
    s.ctx->width = stream.width;
    s.ctx->height = stream.height;
    s.ctx->fmt = stream.fmt;
    s.ctx->user_timestamp = sc.user_timestamp;
    s.ctx->block_get = sc.block_get;
    s.ctx->expect_interlaced = sc.interlace;
    s.ctx->expect_incomplete = sc.receive_incomplete;
    memcpy(s.ctx->shas, tx[i].ctx->shas,
           static_cast<size_t>(ST22_TEST_SHA_HIST_NUM) * SHA256_DIGEST_LENGTH);

    if (sc.rx_ext) {
      /* Allocate extra ext slots above fb_cnt so query_ext_frame never hits a
       * brief drop window between st22p_rx_put_frame() and slot release. */
      ASSERT_TRUE(s.ctx->ext_frames.init(st, stream.fmt, stream.width, stream.height,
                                         sc.interlace, s.ctx->fb_cnt + 2));
      info("%s, session %zu rx ext_frames %p\n", __func__, i, s.ctx->ext_frames.data());
    }

    struct st22p_rx_ops ops_rx;
    st22p_rx_ops_init(s.ctx.get(), &ops_rx);
    mtl_test::fill_rx_port(ops_rx.port, ctx, udp_port, ST22P_TEST_PAYLOAD_TYPE, sc.ssrc);
    ops_rx.width = stream.width;
    ops_rx.height = stream.height;
    ops_rx.fps = stream.fps;
    ops_rx.interlaced = sc.interlace;
    ops_rx.output_fmt = stream.fmt;
    ops_rx.codec = stream.codec;
    if (sc.block_get) {
      ops_rx.notify_frame_available = nullptr;
      ops_rx.flags |= ST22P_RX_FLAG_BLOCK_GET;
    }
    if (sc.vsync) ops_rx.flags |= ST22P_RX_FLAG_ENABLE_VSYNC;
    if (sc.rx_ext) {
      ops_rx.flags |= ST22P_RX_FLAG_EXT_FRAME;
      ops_rx.query_ext_frame = test_st22p_rx_query_ext_frame;
    }
    if (sc.receive_incomplete) ops_rx.flags |= ST22P_RX_FLAG_RECEIVE_INCOMPLETE_FRAME;
    if (sc.rtcp) {
      ops_rx.flags |= ST22P_RX_FLAG_ENABLE_RTCP | ST22P_RX_FLAG_SIMULATE_PKT_LOSS;
      ops_rx.rtcp.nack_interval_us = 100;
      ops_rx.rtcp.seq_skip_window = 0;
      ops_rx.rtcp.burst_loss_max = sc.rtcp_burst;
      ops_rx.rtcp.sim_loss_rate = sc.rtcp_loss;
    }

    if (sc.derive) {
      s.ctx->frame_size = tx[i].ctx->frame_size;
      /* Leave max_codestream_size == 0 on session 0 so the library's 1 MiB default
       * branch (st22_pipeline_rx.c) executes; set explicit size on session 1+. */
      if (i > 0) ops_rx.max_codestream_size = s.ctx->frame_size;
    } else {
      s.ctx->frame_size = st_frame_size(ops_rx.output_fmt, ops_rx.width, ops_rx.height,
                                        ops_rx.interlaced);
    }

    s.handle.reset(st22p_rx_create(st, &ops_rx));
    ASSERT_TRUE(static_cast<bool>(s.handle));
    const size_t expect_rx_buf_sz =
        (sc.derive && ops_rx.max_codestream_size == 0) ? 0x100000u : s.ctx->frame_size;
    EXPECT_EQ(expect_rx_buf_sz, st22p_rx_frame_size(s.handle.get()));
    if (sc.block_get) {
      EXPECT_EQ(st22p_rx_set_block_timeout(s.handle.get(), NS_PER_S), 0);
    }

    set_handle(s.ctx.get(), s.handle.get());
    st22p_rx_handle raw_h = s.handle.get();
    workers.emplace_back(
        s.ctx.get(), std::thread(test_st22p_rx_frame_thread, s.ctx.get()),
        sc.block_get ? std::function<void()>([raw_h]() { st22p_rx_wake_block(raw_h); })
                     : nullptr);

    struct st_queue_meta meta = {};
    EXPECT_GE(st22p_rx_get_queue_meta(s.handle.get(), &meta), 0);
    EXPECT_EQ(meta.num_port, 1);
  }

  EXPECT_GE(mtl_guard.start(), 0);

  /* Capture steady-state FPS and vsync rates BEFORE teardown (--auto_start_stop safe). */
  auto tx_ctxs = collect_ctxs(tx);
  auto rx_ctxs = collect_ctxs(rx);
  auto win =
      mtl_test::measure_pipeline_window(tx_ctxs, rx_ctxs, kSt22pRateWarmupFrames,
                                        kSt22pRateMinDeltaFrames, kSt22pRateMinWindowMs);
  EXPECT_TRUE(win.warmed_up);
  EXPECT_TRUE(win.complete);

  for (auto& w : workers) w.stop();
  EXPECT_GE(mtl_guard.stop(), 0);

  for (size_t i = 0; i < sessions; i++) {
    const double nominal_fps = st_frame_rate(sc.streams[i].fps);
    const int tx_vsync = mtl_test::vsync_count(tx[i].ctx.get());
    const int rx_vsync = mtl_test::vsync_count(rx[i].ctx.get());
    const int tx_fb_send = mtl_test::tx_frames(tx[i].ctx.get());
    const int rx_fb_rec = mtl_test::rx_frames(rx[i].ctx.get());

    if (sc.vsync) {
      EXPECT_GT(tx_vsync, 0);
      EXPECT_NEAR(win.tx_vsync[i], nominal_fps, nominal_fps * 0.1);
      EXPECT_GT(rx_vsync, 0);
      EXPECT_NEAR(win.rx_vsync[i], nominal_fps, nominal_fps * 0.1);
    }

    info("%s, session %zu fb_send %d framerate %f:%f\n", __func__, i, tx_fb_send,
         win.tx_fps[i], expect_framerate_tx[i]);
    info("%s, session %zu fb_rec %d framerate %f:%f\n", __func__, i, rx_fb_rec,
         win.rx_fps[i], expect_framerate_rx[i]);
    EXPECT_GT(tx_fb_send, 0);
    EXPECT_EQ(mtl_test::relaxed_load(&tx[i].ctx->incomplete_frame_cnt), 0);
    EXPECT_GT(rx_fb_rec, 0);
    EXPECT_EQ(mtl_test::relaxed_load(&rx[i].ctx->incomplete_frame_cnt), 0);
    EXPECT_EQ(mtl_test::relaxed_load(&rx[i].ctx->sha_fail_cnt), 0);
    if (sc.interlace) {
      EXPECT_EQ(rx[i].ctx->interlace_meta_fail_cnt.load(std::memory_order_relaxed), 0);
      EXPECT_GT(rx[i].ctx->first_field_cnt.load(std::memory_order_relaxed), 0);
      EXPECT_GT(rx[i].ctx->second_field_cnt.load(std::memory_order_relaxed), 0);
    }
    if (sc.check_fps) {
      const double tol = (sc.fail_interval || sc.timeout_interval) ? 0.5 : 0.1;
      EXPECT_NEAR(win.rx_fps[i], expect_framerate_rx[i], expect_framerate_rx[i] * tol);
    }
  }
  if (sc.receive_incomplete) {
    ASSERT_EQ(sessions, 1u);
    auto& rx_ctx = rx[0].ctx;
    std::lock_guard<std::mutex> lock(rx_ctx->incomplete_mtx);
    ASSERT_GT(rx_ctx->incomplete_data_size, 0u);
    EXPECT_LT(rx_ctx->incomplete_data_size, rx_ctx->incomplete_total_size);
    EXPECT_EQ(rx_ctx->incomplete_status, ST_FRAME_STATUS_CORRUPTED);
    const auto& payload = rx_ctx->incomplete_payload;
    ASSERT_GE(payload.size(), SHA256_DIGEST_LENGTH);
    const std::vector<uint8_t> zero(SHA256_DIGEST_LENGTH, 0);
    const bool zero_gap = std::equal(zero.begin(), zero.end(), payload.begin());
    bool source_prefix = false;
    for (int fb = 0; fb < ST22_TEST_SHA_HIST_NUM; fb++) {
      if (memcmp(payload.data(), tx[0].ctx->tx_prefix[fb], SHA256_DIGEST_LENGTH) == 0)
        source_prefix = true;
    }
    EXPECT_TRUE(zero_gap || source_prefix);
    EXPECT_GT(rx_ctx->incomplete_pkts_recv, 0u);
    EXPECT_NE(rx_ctx->incomplete_rtp_timestamp, 0u);
  }
  if (sc.rand_ratio > 0) {
    std::lock_guard<std::mutex> lk(g_rand_size_tracker.mtx);
    EXPECT_GT(g_rand_size_tracker.checked_frames, 0);
    EXPECT_EQ(g_rand_size_tracker.mismatch_cnt, 0);
    EXPECT_GE(g_rand_size_tracker.distinct_sizes_below_buf.size(),
              static_cast<size_t>(2));
  }
}

MTL_MARK(St22p, digest_st22_1080i, "st22p_tx,st22p_rx,st22_codec",
         "ST22P_BASE,CODEC_PLUGIN,INTERLACED,BLOCK_GET,VSYNC",
         "fps,integrity,timing,api_contract",
         "Run 1080i59.94 JPEGXS mock-codec loopback with BLOCK_GET and verify SHA-256, "
         "FPS, vsync, and interlaced field metadata.");
TEST(St22p, digest_st22_1080i) {
  St22pDigestScenario sc;
  sc.streams = {
      {ST_FPS_P59_94, 1920, 1080, ST_FRAME_FMT_YUV422PLANAR10LE, ST22_CODEC_JPEGXS, 10},
  };
  sc.interlace = true;
  sc.block_get = true;
  st22p_rx_digest_test(sc);
}

MTL_MARK(St22p, digest_st22_4k_s1, "st22p_tx,st22p_rx,st22_codec",
         "ST22P_BASE,CODEC_PLUGIN,VSYNC", "fps,integrity,timing,api_contract",
         "Run 4K 59.94 fps YUV422P10LE JPEGXS mock-codec loopback and verify SHA-256 "
         "integrity, RX FPS, and TX/RX vsync rates.");
TEST(St22p, digest_st22_4k_s1) {
  St22pDigestScenario sc;
  sc.streams = {
      {ST_FPS_P59_94, 1920 * 2, 1080 * 2, ST_FRAME_FMT_YUV422PLANAR10LE,
       ST22_CODEC_JPEGXS, 20},
  };
  st22p_rx_digest_test(sc);
}

MTL_MARK(St22p, digest_st22_s2, "st22p_tx,st22p_rx,st22_codec",
         "ST22P_BASE,CODEC_PLUGIN,USER_TIMESTAMP,BLOCK_GET,VSYNC",
         "fps,integrity,timing,api_contract",
         "Run two 1080p JPEGXS sessions with USER_TIMESTAMP, custom SSRC, and codec "
         "BLOCK_GET and verify SHA-256, FPS, and vsync.");
TEST(St22p, digest_st22_s2) {
  St22pDigestScenario sc;
  sc.streams = {
      {ST_FPS_P59_94, 1920, 1080, ST_FRAME_FMT_YUV422PLANAR10LE, ST22_CODEC_JPEGXS, 10},
      {ST_FPS_P50, 1920, 1080, ST_FRAME_FMT_YUV422PLANAR10LE, ST22_CODEC_JPEGXS, 16},
  };
  sc.user_timestamp = true;
  sc.ssrc = 778899;
  sc.codec_block_get = true;
  st22p_rx_digest_test(sc);
}

MTL_MARK(St22p, digest_st22_1080p_fail_interval, "st22p_tx,st22p_rx,st22_codec",
         "ST22P_BASE,CODEC_PLUGIN,FAULT_INJECTION,BLOCK_GET,VSYNC",
         "fps,integrity,timing",
         "Inject periodic codec errors (fail_interval=3) on 1080p59.94 JPEGXS with "
         "BLOCK_GET and verify clean drops, SHA-256, and FPS.");
TEST(St22p, digest_st22_1080p_fail_interval) {
  St22pDigestScenario sc;
  sc.streams = {
      {ST_FPS_P59_94, 1920, 1080, ST_FRAME_FMT_YUV422PLANAR10LE, ST22_CODEC_JPEGXS, 10},
  };
  sc.fail_interval = 3;
  sc.block_get = true;
  st22p_rx_digest_test(sc);
}

MTL_MARK(St22p, digest_st22_1080p_timeout_interval, "st22p_tx,st22p_rx,st22_codec",
         "ST22P_BASE,CODEC_PLUGIN,FAULT_INJECTION,BLOCK_GET,VSYNC",
         "fps,integrity,timing",
         "Inject 20 ms codec stalls every 3 frames with codec BLOCK_GET on 1080p59.94 "
         "JPEGXS and verify SHA-256, FPS, and vsync.");
TEST(St22p, digest_st22_1080p_timeout_interval) {
  St22pDigestScenario sc;
  sc.streams = {
      {ST_FPS_P59_94, 1920, 1080, ST_FRAME_FMT_YUV422PLANAR10LE, ST22_CODEC_JPEGXS, 10},
  };
  sc.timeout_interval = 3;
  sc.timeout_ms = 20;
  sc.codec_block_get = true;
  st22p_rx_digest_test(sc);
}

MTL_MARK(St22p, digest_st22_1080p_rand_size, "st22p_tx,st22p_rx,st22_codec",
         "ST22P_BASE,CODEC_PLUGIN,RAND_SIZE,VSYNC", "fps,integrity,timing",
         "Run 1080p50 H264_CBR loopback with randomized codestream sizes (rand_ratio=30) "
         "and verify exact RX sizes, SHA-256, and FPS.");
TEST(St22p, digest_st22_1080p_rand_size) {
  St22pDigestScenario sc;
  sc.streams = {
      {ST_FPS_P50, 1920, 1080, ST_FRAME_FMT_YUV422PLANAR8, ST22_CODEC_H264_CBR, 5},
  };
  sc.rand_ratio = 30;
  st22p_rx_digest_test(sc);
}

MTL_MARK(St22p, digest_st22_s2_rtcp, "st22p_tx,st22p_rx,st22_codec",
         "ST22P_BASE,CODEC_PLUGIN,RTCP,VSYNC", "fps,integrity,rtcp,timing",
         "Verify RTCP NACK recovery on two 1080p JPEGXS pipeline sessions under 0.2% "
         "loss, checking SHA-256, FPS, and vsync.");
TEST(St22p, digest_st22_s2_rtcp) {
  St22pDigestScenario sc;
  sc.streams = {
      {ST_FPS_P59_94, 1920, 1080, ST_FRAME_FMT_YUV422PLANAR10LE, ST22_CODEC_JPEGXS, 10},
      {ST_FPS_P50, 1920, 1080, ST_FRAME_FMT_YUV422PLANAR10LE, ST22_CODEC_JPEGXS, 16},
  };
  sc.check_fps = true;
  sc.rtcp = true;
  st22p_rx_digest_test(sc);
}

/* The St22pRtcp cases show 2 RTCP bugs. Their own suite gives them a process of their
 * own, so a freed queue of an St22p case does not change them. */
MTL_MARK(St22pRtcp, digest_s2_2pct_burst_loss, "st22p_tx,st22p_rx,st22_codec",
         "ST22P_BASE,CODEC_PLUGIN,RTCP", "fps,integrity,rtcp",
         "Verify RTCP NACK recovery on two 1080p JPEGXS pipeline sessions under 2% "
         "loss in bursts of up to 4 packets, checking SHA-256 and FPS.");
MTL_KNOWN_BUG(St22pRtcp, digest_s2_2pct_burst_loss,
              "SDBQ-4489: st22 RX with RTCP gets 0 frames at 5% packet loss");
TEST(St22pRtcp, digest_s2_2pct_burst_loss) {
  St22pDigestScenario sc;
  sc.streams = {
      {ST_FPS_P59_94, 1920, 1080, ST_FRAME_FMT_YUV422PLANAR10LE, ST22_CODEC_JPEGXS, 10},
      {ST_FPS_P50, 1920, 1080, ST_FRAME_FMT_YUV422PLANAR10LE, ST22_CODEC_JPEGXS, 16},
  };
  sc.rtcp = true;
  sc.rtcp_loss = 0.02f;
  sc.rtcp_burst = 4;
  st22p_rx_digest_test(sc);
}

MTL_MARK(St22pRtcp, digest_s2_after_two_tx_sessions_freed, "st22p_tx,st22p_rx,st22_codec",
         "ST22P_BASE,CODEC_PLUGIN,RTCP", "fps,integrity,rtcp",
         "Free two ST22p TX sessions, then verify RTCP NACK recovery on two 1080p "
         "JPEGXS pipeline sessions under 2% loss, checking SHA-256 and FPS.");
MTL_KNOWN_BUG(St22pRtcp, digest_s2_after_two_tx_sessions_freed,
              "SDBQ-4490: the RTCP TX queue keeps the RL rate of a freed session");
TEST(St22pRtcp, digest_s2_after_two_tx_sessions_freed) {
  /* the queues that the RTCP sessions get next keep the RL rate of these sessions:
   * about 2 Mb/s, far below the retransmits of 2% loss */
  mtl_test::verify_create_free<struct st22p_tx_ops, st22p_tx_handle, st22p_tx_create,
                               st22p_tx_free>(
      [](tests_context* st22, struct st22p_tx_ops* ops) {
        st22p_tx_ops_init(st22, ops);
        ops->codestream_size = 4096;
      },
      st22p_tx_assert_cnt, 2, 3, 4);
  St22pDigestScenario sc;
  sc.streams = {
      {ST_FPS_P59_94, 1920, 1080, ST_FRAME_FMT_YUV422PLANAR10LE, ST22_CODEC_JPEGXS, 10},
      {ST_FPS_P50, 1920, 1080, ST_FRAME_FMT_YUV422PLANAR10LE, ST22_CODEC_JPEGXS, 16},
  };
  sc.rtcp = true;
  sc.rtcp_loss = 0.02f; /* 2% of single packets: a fresh process recovers it */
  st22p_rx_digest_test(sc);
}

MTL_MARK(St22p, digest_st22_s2_ext, "st22p_tx,st22p_rx,st22_codec",
         "ST22P_BASE,CODEC_PLUGIN,EXT_FRAME,BLOCK_GET,VSYNC", "fps,integrity,timing",
         "Run two 1080p JPEGXS sessions with TX and RX EXT_FRAME buffers and codec "
         "BLOCK_GET and verify SHA-256, FPS, and vsync.");
TEST(St22p, digest_st22_s2_ext) {
  St22pDigestScenario sc;
  sc.streams = {
      {ST_FPS_P59_94, 1920, 1080, ST_FRAME_FMT_YUV422PLANAR10LE, ST22_CODEC_JPEGXS, 10},
      {ST_FPS_P50, 1920, 1080, ST_FRAME_FMT_YUV422PLANAR10LE, ST22_CODEC_JPEGXS, 16},
  };
  sc.tx_ext = true;
  sc.rx_ext = true;
  sc.codec_block_get = true;
  st22p_rx_digest_test(sc);
}

MTL_MARK(St22p, receive_incomplete_derive, "st22p_tx,st22p_rx",
         "ST22P_BASE,DERIVE,RECEIVE_INCOMPLETE_FRAME", "integrity,stats,api_contract",
         "Deliver a truncated ST22p codestream with CORRUPTED status and verify its "
         "length and received content.");
TEST(St22p, receive_incomplete_derive) {
  St22pDigestScenario sc;
  sc.streams = {
      {ST_FPS_P59_94, 1920, 1080, ST_FRAME_FMT_JPEGXS_CODESTREAM, ST22_CODEC_JPEGXS, 5},
  };
  sc.derive = true;
  sc.receive_incomplete = true;
  sc.rtcp = true;
  sc.rtcp_loss = 0.1f;
  sc.rtcp_burst = 4;
  sc.check_fps = false;
  st22p_rx_digest_test(sc);
}

MTL_MARK(St22p, digest_derive_s2, "st22p_tx,st22p_rx", "ST22P_BASE,DERIVE,VSYNC",
         "fps,integrity,timing,api_contract",
         "Run 1080p JPEGXS and H264_CBR codestream-derive sessions and verify default 1 "
         "MiB vs explicit RX size, SHA-256, and FPS.");
TEST(St22p, digest_derive_s2) {
  St22pDigestScenario sc;
  sc.streams = {
      {ST_FPS_P59_94, 1920, 1080, ST_FRAME_FMT_JPEGXS_CODESTREAM, ST22_CODEC_JPEGXS, 5},
      {ST_FPS_P50, 1920, 1080, ST_FRAME_FMT_H264_CBR_CODESTREAM, ST22_CODEC_H264_CBR, 8},
  };
  sc.derive = true;
  st22p_rx_digest_test(sc);
}

namespace {

/* Compact RAII ST22p loopback fixture reused by update_src_dst, pcapng, and abort tests.
 */
struct St22pLoopback {
  struct Opts {
    int tx_sessions = 1;
    uint16_t fb_cnt = ST22_TEST_SHA_HIST_NUM;
    bool block_get = true;
    bool populate_sha = false;
    bool custom_mcast_tx = false;
    bool start_tx_workers = true;
    bool start_rx_worker = true;
    bool start_mtl = true;
  };

  std::vector<St22pTxSession> tx;
  std::vector<St22pRxSession> rx;
  mtl_test::ScopedMtlStart mtl_guard;
  std::vector<mtl_test::ScopedWorker> workers;

  explicit St22pLoopback(mtl_handle st) : mtl_guard(st) {
  }

  void init(struct st_tests_context* ctx, const Opts& opts) {
    auto st = ctx->handle;
    const St22pStreamSpec stream;
    tx.reserve(static_cast<size_t>(opts.tx_sessions));
    rx.reserve(1);

    for (int i = 0; i < opts.tx_sessions; i++) {
      tx.emplace_back();
      auto& s = tx.back();
      s.ctx = make_st22p_context(ctx, i, opts.fb_cnt);
      s.ctx->width = stream.width;
      s.ctx->height = stream.height;
      s.ctx->fmt = stream.fmt;
      s.ctx->block_get = opts.block_get;

      struct st22p_tx_ops ops_tx;
      st22p_tx_ops_init(s.ctx.get(), &ops_tx);
      mtl_test::fill_tx_port(ops_tx.port, ctx,
                             ST22P_TEST_UDP_PORT + static_cast<uint16_t>(i * 2),
                             ST22P_TEST_PAYLOAD_TYPE);
      if (opts.custom_mcast_tx && i == 1) {
        memcpy(ops_tx.port.dip_addr[MTL_SESSION_PORT_P], ctx->mcast_ip_addr[MTL_PORT_P],
               MTL_IP_ADDR_LEN);
      }
      ops_tx.codestream_size = s.ctx->frame_size / stream.compress_ratio;
      if (opts.block_get) {
        ops_tx.notify_frame_available = nullptr;
        ops_tx.notify_event = nullptr;
        ops_tx.flags |= ST22P_TX_FLAG_BLOCK_GET;
      }

      s.handle.reset(st22p_tx_create(st, &ops_tx));
      ASSERT_TRUE(static_cast<bool>(s.handle));
      if (opts.block_get) {
        EXPECT_EQ(st22p_tx_set_block_timeout(s.handle.get(), NS_PER_S), 0);
      }

      if (opts.populate_sha) {
        populate_st22p_tx_sha(s.ctx.get(), s.handle.get(), false);
        if (::testing::Test::HasFatalFailure()) return;
      }
      set_handle(s.ctx.get(), s.handle.get());
      if (opts.start_tx_workers) start_tx_worker(static_cast<size_t>(i), opts.block_get);
    }

    rx.emplace_back();
    auto& r = rx.back();
    r.ctx = make_st22p_context(ctx, 0, opts.fb_cnt);
    r.ctx->width = stream.width;
    r.ctx->height = stream.height;
    r.ctx->fmt = stream.fmt;
    r.ctx->block_get = opts.block_get;
    if (opts.populate_sha) {
      memcpy(r.ctx->shas, tx[0].ctx->shas,
             static_cast<size_t>(ST22_TEST_SHA_HIST_NUM) * SHA256_DIGEST_LENGTH);
      if (opts.tx_sessions > 1) {
        for (int f0 = 0; f0 < ST22_TEST_SHA_HIST_NUM; ++f0) {
          for (int f1 = 0; f1 < ST22_TEST_SHA_HIST_NUM; ++f1) {
            ASSERT_NE(
                memcmp(tx[0].ctx->shas[f0], tx[1].ctx->shas[f1], SHA256_DIGEST_LENGTH), 0)
                << "tx[0] and tx[1] SHA tables must be distinct";
          }
        }
        memcpy(r.ctx->alt_shas, tx[1].ctx->shas,
               static_cast<size_t>(ST22_TEST_SHA_HIST_NUM) * SHA256_DIGEST_LENGTH);
        r.ctx->check_dual_sha = true;
      }
    }

    struct st22p_rx_ops ops_rx;
    st22p_rx_ops_init(r.ctx.get(), &ops_rx);
    mtl_test::fill_rx_port(ops_rx.port, ctx, ST22P_TEST_UDP_PORT,
                           ST22P_TEST_PAYLOAD_TYPE);
    if (opts.block_get) {
      ops_rx.notify_frame_available = nullptr;
      ops_rx.notify_event = nullptr;
      ops_rx.flags |= ST22P_RX_FLAG_BLOCK_GET;
    }

    r.handle.reset(st22p_rx_create(st, &ops_rx));
    ASSERT_TRUE(static_cast<bool>(r.handle));
    if (opts.block_get) {
      EXPECT_EQ(st22p_rx_set_block_timeout(r.handle.get(), NS_PER_S), 0);
    }
    set_handle(r.ctx.get(), r.handle.get());

    if (opts.start_rx_worker) {
      st22p_rx_handle raw_rx = r.handle.get();
      auto wake = opts.block_get
                      ? std::function<void()>([raw_rx]() { st22p_rx_wake_block(raw_rx); })
                      : nullptr;
      if (opts.populate_sha) {
        workers.emplace_back(r.ctx.get(),
                             std::thread(test_st22p_rx_frame_thread, r.ctx.get()), wake);
      } else {
        workers.emplace_back(r.ctx.get(),
                             std::thread(
                                 [](tests_context* s) {
                                   auto h = (st22p_rx_handle)get_handle(s);
                                   while (!s->stop) {
                                     auto* frame = st22p_rx_get_frame(h);
                                     if (!frame) continue;
                                     st22p_rx_put_frame(h, frame);
                                     atomic_inc(s->fb_rec);
                                   }
                                 },
                                 r.ctx.get()),
                             wake);
      }
    }

    if (opts.start_mtl) {
      EXPECT_GE(mtl_guard.start(), 0);
    }
  }

  void start_tx_worker(size_t idx, bool block_get) {
    st22p_tx_handle raw_tx = tx[idx].handle.get();
    workers.emplace_back(
        tx[idx].ctx.get(), std::thread(test_st22p_tx_frame_thread, tx[idx].ctx.get()),
        block_get ? std::function<void()>([raw_tx]() { st22p_tx_wake_block(raw_tx); })
                  : nullptr);
  }

  void stop_all() {
    for (auto& w : workers) w.stop();
    EXPECT_GE(mtl_guard.stop(), 0);
  }
};

}  // namespace

static void st22p_update_src_dst_test(bool tx_update_dst) {
  auto ctx = st_test_ctx();
  MTL_TEST_REQUIRE_PORTS(ctx, 2);

  const double expect_fps = st_frame_rate(ST_FPS_P59_94);

  St22pLoopback lb(ctx->handle);
  St22pLoopback::Opts opts;
  opts.tx_sessions = tx_update_dst ? 1 : 2;
  opts.block_get = false;
  opts.populate_sha = true;
  opts.custom_mcast_tx = true;
  lb.init(ctx, opts);
  if (::testing::Test::HasFatalFailure()) return;

  auto rx_ctxs = collect_ctxs(lb.rx);
  EXPECT_TRUE(
      mtl_test::wait_for_all(rx_ctxs, mtl_test::rx_frames, kSt22pRateWarmupFrames, 6000));
  if (!tx_update_dst) {
    EXPECT_GT(lb.rx[0].ctx->matched_tx0.load(std::memory_order_relaxed), 0);
    EXPECT_EQ(lb.rx[0].ctx->matched_tx1.load(std::memory_order_relaxed), 0);
  }

  auto verify_switch = [&](const char* label, const uint8_t* tx_dst_ip,
                           const uint8_t* rx_src_ip, uint16_t udp_port,
                           int target_tx_idx) {
    if (tx_update_dst) {
      struct st_tx_dest_info dst = {};
      dst.udp_port[MTL_SESSION_PORT_P] = udp_port;
      memcpy(dst.dip_addr[MTL_SESSION_PORT_P], tx_dst_ip, MTL_IP_ADDR_LEN);
      EXPECT_GE(st22p_tx_update_destination(lb.tx[0].handle.get(), &dst), 0);
    }

    struct st_rx_source_info src = {};
    src.udp_port[MTL_SESSION_PORT_P] = udp_port;
    memcpy(src.ip_addr[MTL_SESSION_PORT_P], rx_src_ip, MTL_IP_ADDR_LEN);
    EXPECT_GE(st22p_rx_update_source(lb.rx[0].handle.get(), &src), 0);

    /* Allow in-flight frames from the old source to drain before counting. */
    st_usleep(150 * 1000);
    lb.rx[0].ctx->matched_tx0.store(0, std::memory_order_relaxed);
    lb.rx[0].ctx->matched_tx1.store(0, std::memory_order_relaxed);

    const int base_rec = mtl_test::rx_frames(lb.rx[0].ctx.get());
    auto delta_rec = [&](const tests_context* c) {
      return mtl_test::rx_frames(c) - base_rec;
    };
    auto rate_res =
        mtl_test::measure_rate_window(rx_ctxs, delta_rec, kSt22pRateWarmupFrames,
                                      kSt22pRateMinDeltaFrames, kSt22pRateMinWindowMs);
    EXPECT_TRUE(rate_res.warmed_up);
    EXPECT_TRUE(rate_res.complete);
    const int fb_rec = mtl_test::rx_frames(lb.rx[0].ctx.get()) - base_rec;
    EXPECT_GT(fb_rec, 0);
    info("%s, %s fb_rec %d framerate %f\n", __func__, label, fb_rec, rate_res.rate[0]);
    EXPECT_NEAR(rate_res.rate[0], expect_fps, expect_fps * 0.1);

    const int m0 = lb.rx[0].ctx->matched_tx0.load(std::memory_order_relaxed);
    const int m1 = lb.rx[0].ctx->matched_tx1.load(std::memory_order_relaxed);
    if (!tx_update_dst) {
      if (target_tx_idx == 1) {
        EXPECT_GT(m1, 5) << label << " did not receive frames from tx[1]";
        EXPECT_EQ(m0, 0) << label << " still received frames from stale tx[0]";
      } else {
        EXPECT_GT(m0, 5) << label << " did not receive frames from tx[0]";
        EXPECT_EQ(m1, 0) << label << " still received frames from stale tx[1]";
      }
    } else {
      EXPECT_GT(m0, 5) << label << " did not receive frames from tx[0]";
    }
  };

  verify_switch("mcast 1", ctx->mcast_ip_addr[MTL_PORT_P], ctx->mcast_ip_addr[MTL_PORT_P],
                ST22P_TEST_UDP_PORT + 2, tx_update_dst ? 0 : 1);
  verify_switch("unicast 0", ctx->para.sip_addr[MTL_PORT_R],
                ctx->para.sip_addr[MTL_PORT_P], ST22P_TEST_UDP_PORT, 0);

  lb.stop_all();
  EXPECT_EQ(mtl_test::relaxed_load(&lb.rx[0].ctx->incomplete_frame_cnt), 0);
  EXPECT_EQ(mtl_test::relaxed_load(&lb.rx[0].ctx->sha_fail_cnt), 0);
}

MTL_MARK(St22p, rx_update_source, "st22p_tx,st22p_rx,st22_codec",
         "ST22P_BASE,CODEC_PLUGIN,UPDATE_SOURCE", "fps,integrity",
         "Switch 1080p59.94 ST22p RX between unicast and multicast TX sources with "
         "st22p_rx_update_source and verify FPS and SHA-256.");
TEST(St22p, rx_update_source) {
  st22p_update_src_dst_test(/*tx_update_dst=*/false);
}

MTL_MARK(St22p, tx_update_destination, "st22p_tx,st22p_rx,st22_codec",
         "ST22P_BASE,CODEC_PLUGIN,UPDATE_DESTINATION,UPDATE_SOURCE", "fps,integrity",
         "Retarget 1080p59.94 ST22p TX destination and RX source between unicast and "
         "multicast and verify FPS and SHA-256.");
TEST(St22p, tx_update_destination) {
  st22p_update_src_dst_test(/*tx_update_dst=*/true);
}

MTL_MARK(St22p, rx_pcapng_dump, "st22p_tx,st22p_rx,st22_codec",
         "ST22P_BASE,CODEC_PLUGIN,BLOCK_GET,PCAP_DUMP", "pcap",
         "Capture 100 packets from a 1080p59.94 ST22p RX session with "
         "st22p_rx_pcapng_dump and validate the output pcapng file.");
TEST(St22p, rx_pcapng_dump) {
  auto ctx = st_test_ctx();
  MTL_TEST_REQUIRE_PORTS(ctx, 2);
  if (!mtl_pmd_is_dpdk_based(ctx->handle, MTL_PORT_R)) {
    MTL_TEST_NA("dpdk_pmd", "MTL_PORT_R is not a DPDK-based PMD");
  }

  St22pLoopback lb(ctx->handle);
  St22pLoopback::Opts opts;
  lb.init(ctx, opts);
  if (::testing::Test::HasFatalFailure()) return;

  auto rx_ctxs = collect_ctxs(lb.rx);
  EXPECT_TRUE(
      mtl_test::wait_for_all(rx_ctxs, mtl_test::rx_frames, kSt22pRateWarmupFrames, 6000));

  constexpr uint32_t kMaxDumpPackets = 100;
  struct st_pcap_dump_meta meta = {};
  int ret = st22p_rx_pcapng_dump(lb.rx[0].handle.get(), kMaxDumpPackets, true, &meta);
  UnlinkGuard unlink_guard{meta.file_name[MTL_SESSION_PORT_P]};
  EXPECT_GE(ret, 0);
  if (ret >= 0) {
    EXPECT_EQ(meta.dumped_packets[MTL_SESSION_PORT_P], kMaxDumpPackets);
    dbg("%s, file_name %s\n", __func__, meta.file_name[MTL_SESSION_PORT_P]);
    struct stat st_buf = {};
    EXPECT_EQ(stat(meta.file_name[MTL_SESSION_PORT_P], &st_buf), 0);
    EXPECT_GT(st_buf.st_size, 0);
    mtl_test::verify_pcapng_file(meta.file_name[MTL_SESSION_PORT_P], kMaxDumpPackets);
  }

  lb.stop_all();
}

MTL_MARK(St22p, put_frame_abort, "st22p_tx,st22p_rx,st22_codec",
         "ST22P_BASE,CODEC_PLUGIN,BLOCK_GET,PUT_FRAME_ABORT",
         "api_contract,negative,lifecycle",
         "Exercise TX and RX put_frame_abort past fb_cnt, reject double aborts, and "
         "confirm normal ST22p frame delivery resumes.");
TEST(St22p, put_frame_abort) {
  auto ctx = st_test_ctx();
  MTL_TEST_REQUIRE_PORTS(ctx, 2);

  constexpr uint16_t kFbCnt = 3;
  St22pLoopback lb(ctx->handle);
  St22pLoopback::Opts opts;
  opts.fb_cnt = kFbCnt;
  opts.start_tx_workers = false;
  opts.start_rx_worker = false;
  opts.start_mtl = false;
  lb.init(ctx, opts);
  if (::testing::Test::HasFatalFailure()) return;

  /* Exceed fb_cnt to verify each TX abort returns the slot to the free pool. */
  for (int i = 0; i < kFbCnt + 2; ++i) {
    struct st_frame* frame = st22p_tx_get_frame(lb.tx[0].handle.get());
    ASSERT_NE(frame, nullptr) << "no frame available on st22p TX abort cycle " << i;
    EXPECT_GE(st22p_tx_put_frame_abort(lb.tx[0].handle.get(), frame), 0);
    if (i == 0) {
      EXPECT_LT(st22p_tx_put_frame_abort(lb.tx[0].handle.get(), frame), 0);
    }
  }

  lb.start_tx_worker(0, /*block_get=*/true);
  EXPECT_GE(lb.mtl_guard.start(), 0);

  auto get_rx_frame = [&]() -> struct st_frame* {
    struct st_frame* frame = nullptr;
    mtl_test::wait_until(
        [&]() {
          frame = st22p_rx_get_frame(lb.rx[0].handle.get());
          return frame != nullptr;
        },
        /*timeout_ms=*/3000, /*poll_ms=*/1);
    return frame;
  };

  /* Exceed fb_cnt to verify each RX abort returns the slot to the RX pool. */
  for (int i = 0; i < kFbCnt + 1; ++i) {
    struct st_frame* frame = get_rx_frame();
    ASSERT_NE(frame, nullptr) << "no rx frame available on st22p abort cycle " << i;
    EXPECT_GE(st22p_rx_put_frame_abort(lb.rx[0].handle.get(), frame), 0);
    if (i == 0) {
      EXPECT_LT(st22p_rx_put_frame_abort(lb.rx[0].handle.get(), frame), 0);
    }
  }

  /* Verify normal frame delivery continues after repeated aborts. */
  struct st_frame* clean_frame = get_rx_frame();
  ASSERT_NE(clean_frame, nullptr) << "no clean rx frame available after aborts";
  EXPECT_GE(st22p_rx_put_frame(lb.rx[0].handle.get(), clean_frame), 0);

  lb.stop_all();
}

/* Written on the pipeline scheduler thread, read from the test's main thread. */
struct st22p_tx_drop_late_ctx {
  std::atomic<int> dropped_done_calls{0};
  std::atomic<int> complete_done_calls{0};
  std::atomic<int> late_calls{0};
  std::atomic<uint64_t> last_complete_ts{0};
  int done_total() const {
    return dropped_done_calls.load() + complete_done_calls.load();
  }
};

static int test_st22p_tx_drop_late_frame_done(void* priv, struct st_frame* frame) {
  auto* s = static_cast<st22p_tx_drop_late_ctx*>(priv);
  if (frame->status == ST_FRAME_STATUS_DROPPED) {
    s->dropped_done_calls++;
  } else if (frame->status == ST_FRAME_STATUS_COMPLETE) {
    s->last_complete_ts.store(frame->timestamp, std::memory_order_release);
    s->complete_done_calls++;
  }
  return 0;
}

static int test_st22p_tx_drop_late_frame_late(void* priv, uint64_t /*epoch_skipped*/) {
  static_cast<st22p_tx_drop_late_ctx*>(priv)->late_calls++;
  return 0;
}

/*
 * Regression test for ST22P_TX_FLAG_DROP_WHEN_LATE end-to-end: a stale TAI
 * timestamp forces tx_st22p_if_frame_late() to drop the frame (notify_frame_done
 * DROPPED + notify_frame_late) and free its slot, while on-time frames transmit
 * normally with no late notification.
 */
MTL_MARK(St22p, tx_drop_when_late, "st22p_tx,st22_codec",
         "ST22P_BASE,CODEC_PLUGIN,BLOCK_GET,USER_PACING,DROP_WHEN_LATE",
         "pacing,timing,lifecycle",
         "Verify DROP_WHEN_LATE drops stale TAI frames with DROPPED and "
         "notify_frame_late without leaking slots while on-time frames send.");
TEST(St22p, tx_drop_when_late) {
  auto ctx = st_test_ctx();
  auto st = ctx->handle;

  constexpr int kFbCnt = 4;
  constexpr enum st_fps kFps = ST_FPS_P25;

  st22p_tx_drop_late_ctx dctx;
  auto dummy_ctx = make_st22p_context(ctx, 0, kFbCnt);

  struct st22p_tx_ops ops_tx;
  st22p_tx_ops_init(dummy_ctx.get(), &ops_tx);
  ops_tx.name = "st22p_tx_drop_when_late_test";
  ops_tx.priv = &dctx;
  ops_tx.fps = kFps;
  ops_tx.notify_frame_available = nullptr;
  ops_tx.notify_event = nullptr;
  ops_tx.flags =
      ST22P_TX_FLAG_BLOCK_GET | ST22P_TX_FLAG_USER_PACING | ST22P_TX_FLAG_DROP_WHEN_LATE;
  ops_tx.notify_frame_done = test_st22p_tx_drop_late_frame_done;
  ops_tx.notify_frame_late = test_st22p_tx_drop_late_frame_late;

  ScopedSt22pTx tx_handle(st22p_tx_create(st, &ops_tx));
  ASSERT_TRUE(static_cast<bool>(tx_handle));
  EXPECT_EQ(st22p_tx_set_block_timeout(tx_handle.get(), (uint64_t)NS_PER_S * 3), 0);

  mtl_test::ScopedMtlStart mtl_guard(st);
  EXPECT_GE(mtl_guard.start(), 0);

  uint64_t frame_period_ns = (uint64_t)((double)NS_PER_S / st_frame_rate(kFps));

  /* Keep a single frame in flight so tx_st22p_next_frame() drop count is deterministic.
   */
  auto put_one_and_drain = [&](uint64_t timestamp) -> bool {
    int done_before = dctx.done_total();
    struct st_frame* frame = st22p_tx_get_frame(tx_handle.get());
    if (!frame) return false;
    frame->tfmt = ST10_TIMESTAMP_FMT_TAI;
    frame->timestamp = timestamp;
    if (st22p_tx_put_frame(tx_handle.get(), frame) < 0) return false;
    return mtl_test::wait_until([&]() { return dctx.done_total() > done_before; }, 3000,
                                1);
  };

  /* Warm-up until one on-time frame transmits, proving datapath/link is live. */
  bool link_up = false;
  auto warm_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
  while (std::chrono::steady_clock::now() < warm_deadline) {
    put_one_and_drain(mtl_ptp_read_time(st) + NS_PER_S / 2);
    if (dctx.complete_done_calls.load() > 0) {
      link_up = true;
      break;
    }
  }
  ASSERT_TRUE(link_up) << "datapath never came up (no frame transmitted)";

  int base_dropped = dctx.dropped_done_calls.load();
  int base_complete = dctx.complete_done_calls.load();
  int base_late = dctx.late_calls.load();

  constexpr int kOnTimeCnt = 3;
  for (int i = 0; i < kOnTimeCnt; i++) {
    const uint64_t target_tai = mtl_ptp_read_time(st) + frame_period_ns * 4;
    EXPECT_TRUE(put_one_and_drain(target_tai))
        << "on-time frame " << i << " never completed";
    EXPECT_GE(dctx.last_complete_ts.load(std::memory_order_acquire),
              target_tai - frame_period_ns);
  }

  /* Exceed kFbCnt stale frames so leaking DROPPED slots exhausts the pool. */
  constexpr int kStaleCnt = kFbCnt + 2;
  for (int i = 0; i < kStaleCnt; i++) {
    int late_before = dctx.late_calls.load();
    EXPECT_TRUE(put_one_and_drain(mtl_ptp_read_time(st) - NS_PER_S))
        << "stale frame " << i << " never left the pipeline";
    EXPECT_TRUE(mtl_test::wait_until(
        [&]() { return dctx.late_calls.load() > late_before; }, 3000, 1))
        << "stale frame " << i << " never triggered notify_frame_late";
  }

  /* Confirm an on-time frame still succeeds after > kFbCnt drops. */
  EXPECT_TRUE(put_one_and_drain(mtl_ptp_read_time(st) + frame_period_ns * 4))
      << "post-drop on-time frame never completed";

  EXPECT_EQ(dctx.dropped_done_calls.load() - base_dropped, kStaleCnt);
  EXPECT_EQ(dctx.complete_done_calls.load() - base_complete, kOnTimeCnt + 1);
  EXPECT_EQ(dctx.late_calls.load() - base_late, kStaleCnt);

  EXPECT_GE(mtl_guard.stop(), 0);
}
