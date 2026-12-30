/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/* A codec and a converter that carry the content, so that a test sees each byte. */

#include <algorithm>
#include <cstring>

#include "harness/mock_plugin.hpp"
#include "session_harness.hpp"

namespace session_test {

namespace {

/* Half of a frame time. */
int WorkTimeUs(st_fps fps) {
  return static_cast<int>(1000 * 1000 / st_frame_rate(fps) / 2);
}

size_t* SizeAtTheEnd(const st_frame* f) {
  return reinterpret_cast<size_t*>(static_cast<uint8_t*>(f->addr[0]) + f->data_size -
                                   sizeof(size_t));
}

struct EncoderTraits {
  using SessionHandle = st22p_encode_session;
  using PrivHandle = st22_encode_priv;
  using CreateReq = st22_encoder_create_req;
  using FrameMeta = st22_encode_frame_meta;
  static bool use_block_get(st_tests_context* ctx) {
    return ctx->encoder_use_block_get;
  }
  static void on_create_req(st_tests_context* ctx, CreateReq* req, int& sleep_time_us) {
    req->max_codestream_size = req->codestream_size;
    if (ctx->encoder_use_block_get) req->resp_flag |= ST22_ENCODER_RESP_FLAG_BLOCK_GET;
    sleep_time_us = WorkTimeUs(req->fps);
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
  static int process_frame(const CreateReq& req, FrameMeta* f, int sleep_time_us,
                           int change_size, int& frame_cnt) {
    size_t size = req.max_codestream_size;
    if (change_size) size -= size / 20 * (frame_cnt % 7);
    memcpy(f->dst->addr[0], f->src->addr[0], size);
    f->dst->data_size = size;
    st_usleep(static_cast<unsigned int>(sleep_time_us));
    frame_cnt++;
    return 0;
  }
};

struct DecoderTraits {
  using SessionHandle = st22p_decode_session;
  using PrivHandle = st22_decode_priv;
  using CreateReq = st22_decoder_create_req;
  using FrameMeta = st22_decode_frame_meta;
  /* not in step with an encoder that fails too */
  static constexpr int kFailIntervalDelta = 1;
  static bool use_block_get(st_tests_context* ctx) {
    return ctx->decoder_use_block_get;
  }
  static void on_create_req(st_tests_context* ctx, CreateReq* req, int& sleep_time_us) {
    if (ctx->decoder_use_block_get) req->resp_flag |= ST22_DECODER_RESP_FLAG_BLOCK_GET;
    sleep_time_us = WorkTimeUs(req->fps);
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
  static int process_frame(const CreateReq& /*req*/, FrameMeta* f, int sleep_time_us,
                           int /*change_size*/, int& frame_cnt) {
    if (f->src->data_size + sizeof(size_t) > f->dst->data_size) return -EIO;
    memcpy(f->dst->addr[0], f->src->addr[0], f->src->data_size);
    *SizeAtTheEnd(f->dst) = f->src->data_size;
    st_usleep(static_cast<unsigned int>(sleep_time_us));
    frame_cnt++;
    return 0;
  }
};

std::atomic<int> g_converted{0};

struct ConverterTraits {
  using SessionHandle = st20p_convert_session;
  using PrivHandle = st20_convert_priv;
  using CreateReq = st20_converter_create_req;
  using FrameMeta = st20_convert_frame_meta;
  static bool use_block_get(st_tests_context* /*ctx*/) {
    return false;
  }
  static void on_create_req(st_tests_context* /*ctx*/, CreateReq* req,
                            int& sleep_time_us) {
    sleep_time_us = WorkTimeUs(req->fps) / 2;
  }
  static void set_block_timeout(SessionHandle /*s*/, uint64_t /*ns*/) {
  }
  static void wake_block(SessionHandle /*s*/) {
  }
  static FrameMeta* get_frame(SessionHandle s) {
    return st20_converter_get_frame(s);
  }
  static int put_frame(SessionHandle s, FrameMeta* f, int result) {
    return st20_converter_put_frame(s, f, result);
  }
  static int process_frame(const CreateReq& /*req*/, FrameMeta* f, int sleep_time_us,
                           int /*rand_ratio*/, int& frame_cnt) {
    const int ret = st_frame_convert(f->src, f->dst);
    st_usleep(static_cast<unsigned int>(sleep_time_us));
    if (ret < 0) return ret;
    frame_cnt++;
    g_converted++;
    return 0;
  }
};

using EncoderPool = mtl_test::MockPluginPool<EncoderTraits>;
using DecoderPool = mtl_test::MockPluginPool<DecoderTraits>;
using ConverterPool = mtl_test::MockPluginPool<ConverterTraits>;

/* The plugin of kahawai.json that SetUpTestSuite() took away. */
std::vector<std::string> g_unloaded;

}  // namespace

CodecPlugin::CodecPlugin(const PluginFaults& faults)
    : faults_(st_test_ctx(), faults.fail_interval, faults.timeout_interval,
              faults.timeout_ms, faults.change_size, faults.block_get) {
  auto* ctx = st_test_ctx();
  st22_encoder_dev e = {};
  e.name = "session_encoder";
  e.priv = ctx;
  e.target_device = ST_PLUGIN_DEVICE_CPU;
  e.input_fmt_caps = ST_FMT_CAP_YUV422PLANAR10LE | ST_FMT_CAP_YUV422PLANAR8;
  e.output_fmt_caps = ST_FMT_CAP_JPEGXS_CODESTREAM | ST_FMT_CAP_H264_CBR_CODESTREAM;
  e.create_session = EncoderPool::create_session;
  e.free_session = EncoderPool::free_session;
  e.notify_frame_available = EncoderPool::notify_frame_available;
  encoder_ = st22_encoder_register(ctx->handle, &e);
  EXPECT_NE(encoder_, nullptr);

  st22_decoder_dev d = {};
  d.name = "session_decoder";
  d.priv = ctx;
  d.target_device = ST_PLUGIN_DEVICE_CPU;
  d.input_fmt_caps = e.output_fmt_caps;
  d.output_fmt_caps = e.input_fmt_caps;
  d.create_session = DecoderPool::create_session;
  d.free_session = DecoderPool::free_session;
  d.notify_frame_available = DecoderPool::notify_frame_available;
  decoder_ = st22_decoder_register(ctx->handle, &d);
  EXPECT_NE(decoder_, nullptr);
}

CodecPlugin::~CodecPlugin() {
  if (decoder_) {
    EXPECT_EQ(st22_decoder_unregister(decoder_), 0);
  }
  if (encoder_) {
    EXPECT_EQ(st22_encoder_unregister(encoder_), 0);
  }
}

size_t CodecPlugin::CodestreamSize(const mtl_frame* f) {
  size_t size;
  memcpy(&size, static_cast<const uint8_t*>(f->addr[0]) + f->data_size - sizeof(size),
         sizeof(size));
  return size;
}

ConverterPlugin::ConverterPlugin(const PluginFaults& faults)
    : faults_(st_test_ctx(), faults.fail_interval, faults.timeout_interval,
              faults.timeout_ms) {
  auto* ctx = st_test_ctx();
  st20_converter_dev c = {};
  c.name = "session_converter";
  c.priv = ctx;
  c.target_device = ST_PLUGIN_DEVICE_CPU;
  c.input_fmt_caps = ST_FMT_CAP_YUV422PLANAR10LE | ST_FMT_CAP_YUV422RFC4175PG2BE10;
  c.output_fmt_caps = c.input_fmt_caps;
  c.create_session = ConverterPool::create_session;
  c.free_session = ConverterPool::free_session;
  c.notify_frame_available = ConverterPool::notify_frame_available;
  g_converted = 0;
  converter_ = st20_converter_register(ctx->handle, &c);
  EXPECT_NE(converter_, nullptr);
}

ConverterPlugin::~ConverterPlugin() {
  if (converter_) {
    EXPECT_EQ(st20_converter_unregister(converter_), 0);
  }
}

int ConverterPlugin::frames() {
  return g_converted;
}

void SessionTest::SetUpTestSuite() {
  auto* ctx = st_test_ctx();
  g_unloaded = st_test_plugins_unload(ctx->handle);
  EXPECT_EQ(st_test_convert_plugin_unregister(ctx), 0);
  EXPECT_EQ(st_test_st22_plugin_unregister(ctx), 0);
}

void SessionTest::TearDownTestSuite() {
  auto* ctx = st_test_ctx();
  EXPECT_EQ(st_test_st22_plugin_register(ctx), 0);
  EXPECT_EQ(st_test_convert_plugin_register(ctx), 0);
  st_test_plugins_reload(ctx->handle, g_unloaded);
}

}  // namespace session_test
