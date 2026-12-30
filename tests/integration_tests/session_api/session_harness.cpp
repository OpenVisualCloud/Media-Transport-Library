/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include "session_harness.hpp"

#include <arpa/inet.h>
#include <linux/sock_diag.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <utility>

namespace session_test {

namespace {

/* A frame must come in this time, also if the link of a network card starts first. */
constexpr int kFrameTimeoutMs = 8000;
/* The rate is not measured over the first frames. */
constexpr int kWarmUp = 6;
/* A frame number is searched in the frames after this many before the last one. */
constexpr int kLookBack = 8;
/* One tick of the 90 kHz of the RTP time. */
constexpr uint64_t kTickNs = 11112;
/* No pause between two frames may be so long, if the kernel dropped nothing. */
constexpr uint64_t kPauseNs = MTL_MS(500);
/* A lost packet of video. */
constexpr size_t kGap = MTL_PKT_MAX_RTP_BYTES;

/* ---- content ---- */

/* Random bytes, with 0 in the bits that a pixel format does not have. */
std::vector<uint8_t> Noise(size_t size, uint64_t mask = UINT64_MAX) {
  std::vector<uint8_t> noise((size + 7) / 8 * 8);
  st_test_rand_data(noise.data(), noise.size(), 0);
  if (mask == UINT64_MAX) return noise;
  for (size_t i = 0; i < noise.size(); i += 8) {
    uint64_t v;
    memcpy(&v, &noise[i], 8);
    v &= mask;
    memcpy(&noise[i], &v, 8);
  }
  return noise;
}

/* True if the bytes are the same, but for one gap of at most `gap` bytes. */
bool SameButForAGap(const uint8_t* a, const uint8_t* b, size_t size, size_t gap) {
  if (!memcmp(a, b, size)) return true;
  if (!gap) return false;
  size_t first = 0, last = size - 1;
  while (a[first] == b[first]) first++;
  while (a[last] == b[last]) last--;
  return last - first < gap;
}

/* Frame n is the noise from byte n * kStep on. */
class NoiseContent : public Content {
 public:
  static constexpr size_t kStep = 64;
  explicit NoiseContent(size_t size, uint64_t mask = UINT64_MAX)
      : noise_(Noise(size + kNumbers * kStep, mask)) {
  }

 protected:
  const uint8_t* Of(int n) const {
    return &noise_[n % kNumbers * kStep];
  }
  /* The number of the frame that starts with these bytes, or -1. */
  int Find(const void* start) const {
    for (int n = 0; n < kNumbers; n++)
      if (!memcmp(start, Of(n), kStep)) return n;
    return -1;
  }

 private:
  std::vector<uint8_t> noise_;
};

uint64_t PixelMask(st_frame_fmt fmt) {
  switch (fmt) {
    case ST_FRAME_FMT_YUV422PLANAR10LE:
    case ST_FRAME_FMT_YUV444PLANAR10LE:
    case ST_FRAME_FMT_GBRPLANAR10LE:
      return 0x03ff03ff03ff03ff;
    case ST_FRAME_FMT_YUV422PLANAR12LE:
    case ST_FRAME_FMT_YUV444PLANAR12LE:
    case ST_FRAME_FMT_GBRPLANAR12LE:
      return 0x0fff0fff0fff0fff;
    case ST_FRAME_FMT_Y210:
    case ST_FRAME_FMT_YUV422PLANAR16LE: /* 10 bits on the network */
      return 0xffc0ffc0ffc0ffc0;
    case ST_FRAME_FMT_V210:
      return 0x3fffffff3fffffff;
    default:
      return UINT64_MAX;
  }
}

/* Pixels, plane by plane and line by line. */
class PictureContent : public NoiseContent {
 public:
  explicit PictureContent(const mtl_session_video& v)
      : NoiseContent(st_frame_size(v.frame_fmt, v.width, v.height, v.interlaced),
                     PixelMask(v.frame_fmt)) {
    const size_t rows = v.interlaced ? v.height / 2 : v.height;
    for (uint8_t i = 0; i < st_frame_fmt_planes(v.frame_fmt); i++) {
      const size_t line = st_frame_least_linesize(v.frame_fmt, v.width, i);
      const bool half = i && v.frame_fmt == ST_FRAME_FMT_YUV420PLANAR8;
      planes_.push_back({line, half ? rows / 2 : rows, size_});
      size_ += line * planes_.back().rows;
    }
    EXPECT_EQ(size_, st_frame_size(v.frame_fmt, v.width, v.height, v.interlaced));
  }
  void Write(mtl_frame* f, int n) const override {
    for (size_t p = 0; p < planes_.size(); p++) {
      const Plane& plane = planes_[p];
      auto* to = static_cast<uint8_t*>(f->addr[p]);
      ASSERT_GE(f->linesize[p], plane.line);
      for (size_t y = 0; y < plane.rows; y++)
        memcpy(to + y * f->linesize[p], Of(n) + plane.start + y * plane.line, plane.line);
    }
  }
  int Read(const mtl_frame* f, bool damaged) const override {
    const int n = Find(f->addr[0]);
    if (n < 0 || f->data_size != f->buffer_size) return -1;
    std::vector<uint8_t> got(damaged ? size_ : 0);
    for (size_t p = 0; p < planes_.size(); p++) {
      const Plane& plane = planes_[p];
      const auto* from = static_cast<const uint8_t*>(f->addr[p]);
      if (f->linesize[p] < plane.line) return -1;
      for (size_t y = 0; y < plane.rows; y++) {
        const uint8_t* line = from + y * f->linesize[p];
        const size_t at = plane.start + y * plane.line;
        if (damaged)
          memcpy(&got[at], line, plane.line);
        else if (memcmp(line, Of(n) + at, plane.line))
          return -1;
      }
    }
    return !damaged || SameButForAGap(got.data(), Of(n), size_, kGap) ? n : -1;
  }

 private:
  struct Plane {
    size_t line, rows, start;
  };
  std::vector<Plane> planes_;
  size_t size_ = 0;
};

class CodestreamContent : public NoiseContent {
 public:
  explicit CodestreamContent(size_t most) : NoiseContent(most), most_(most) {
  }
  void Write(mtl_frame* f, int n) const override {
    f->data_size = Size(n);
    memcpy(f->addr[0], Of(n), f->data_size);
  }
  int Read(const mtl_frame* f, bool damaged) const override {
    const size_t gap = damaged ? kGap : 0;
    const int n = f->data_size < kStep ? -1 : Find(f->addr[0]);
    if (n < 0) return -1;
    /* a frame with lost packets has only the bytes that arrived as its size */
    const size_t size = Size(n);
    if (gap ? f->data_size >= size || f->data_size + gap < size : f->data_size != size)
      return -1;
    const auto* got = static_cast<const uint8_t*>(f->addr[0]);
    return SameButForAGap(got, Of(n), f->data_size, gap) ? n : -1;
  }

 private:
  size_t Size(int n) const {
    return most_ - n % 10 * most_ / 20;
  }
  size_t most_;
};

/* A picture of which a CodecPlugin keeps only the first bytes. */
class CodedPictureContent : public NoiseContent {
 public:
  CodedPictureContent(size_t size, size_t most) : NoiseContent(size), most_(most) {
  }
  void Write(mtl_frame* f, int n) const override {
    memcpy(f->addr[0], Of(n), f->buffer_size);
  }
  int Read(const mtl_frame* f, bool /*damaged*/) const override {
    const int n = Find(f->addr[0]);
    const size_t size = CodecPlugin::CodestreamSize(f);
    if (f->data_size != f->buffer_size || size < kStep || size > most_) return -1;
    return n >= 0 && !memcmp(f->addr[0], Of(n), size) ? n : -1;
  }

 private:
  size_t most_;
};

/* One stream of samples without an end. A receiver starts at any packet, so its frames
 * can be cut at other places than those of the sender. */
class AudioContent : public Content {
 public:
  AudioContent(size_t packet, size_t frame, int numbers)
      : packet_(packet),
        frame_(frame),
        numbers_(numbers),
        noise_(Noise(frame * (static_cast<size_t>(numbers) + 1))) {
    memcpy(&noise_[frame * numbers], noise_.data(), frame);
  }
  int numbers() const override {
    return numbers_;
  }
  void Write(mtl_frame* f, int n) const override {
    ASSERT_EQ(f->data_size, frame_);
    memcpy(f->addr[0], &noise_[n % numbers_ * frame_], frame_);
  }
  int Read(const mtl_frame* f, bool damaged) const override {
    const auto* got = static_cast<const uint8_t*>(f->addr[0]);
    if (f->data_size != frame_) return -1;
    const auto* found = static_cast<const uint8_t*>(
        memmem(noise_.data(), frame_ * numbers_ + kKey - 1, got, kKey));
    if (!found) return -1;
    if (!SameButForAGap(got, found, frame_, damaged ? packet_ : 0)) return -1;
    /* what is missing is silence */
    for (size_t i = 0; i < frame_; i++)
      if (got[i] != found[i] && got[i]) return -1;
    return static_cast<int>((found - noise_.data()) / frame_);
  }

 private:
  static constexpr size_t kKey = 32;
  size_t packet_, frame_;
  int numbers_;
  std::vector<uint8_t> noise_;
};

class AncContent : public NoiseContent {
 public:
  AncContent() : NoiseContent(kMostPackets * 255) {
  }
  void Write(mtl_frame* f, int n) const override {
    auto* data = static_cast<uint8_t*>(f->addr[0]);
    n %= kNumbers;
    EXPECT_EQ(f->data_size, 0u);
    EXPECT_EQ(f->anc_meta_num, 0u);
    f->anc_meta_num = Packets(n);
    for (uint32_t i = 0; i < f->anc_meta_num; i++) {
      f->anc_meta[i] = Meta(n, i);
      f->anc_meta[i].udw_offset = static_cast<uint16_t>(f->data_size);
      f->data_size += f->anc_meta[i].udw_size;
    }
    memcpy(data, Of(n), f->data_size);
    data[0] = static_cast<uint8_t>(n >> 8);
    data[1] = static_cast<uint8_t>(n);
  }
  int Read(const mtl_frame* f, bool /*damaged*/) const override {
    const auto* data = static_cast<const uint8_t*>(f->addr[0]);
    if (f->data_size < 2) return -1;
    const int n = data[0] << 8 | data[1];
    if (n >= kNumbers || f->anc_meta_num != Packets(n)) return -1;
    size_t at = 0;
    for (uint32_t i = 0; i < f->anc_meta_num; i++) {
      const st40_meta &got = f->anc_meta[i], right = Meta(n, i);
      if (got.c != right.c || got.line_number != right.line_number ||
          got.hori_offset != right.hori_offset || got.s != right.s ||
          got.stream_num != right.stream_num || got.did != right.did ||
          got.sdid != right.sdid || got.udw_size != right.udw_size ||
          size_t{got.udw_offset} + got.udw_size > f->data_size)
        return -1;
      const size_t skip = i ? 0 : 2;
      if (memcmp(data + got.udw_offset + skip, Of(n) + at + skip, got.udw_size - skip))
        return -1;
      at += got.udw_size;
    }
    return at == f->data_size ? n : -1;
  }

 private:
  static constexpr size_t kMostPackets = 5;
  static uint32_t Packets(int n) {
    return 1 + n % kMostPackets;
  }
  static st40_meta Meta(int n, uint32_t i) {
    st40_meta m = {};
    m.c = i % 2;
    m.line_number = static_cast<uint16_t>(9 + i);
    m.hori_offset = static_cast<uint16_t>(n + i);
    m.s = i % 2;
    m.stream_num = static_cast<uint16_t>(i);
    m.did = 0x43;
    m.sdid = static_cast<uint16_t>(2 + i);
    m.udw_size = static_cast<uint16_t>(10 + (n * 7 + i * 50) % 190);
    return m;
  }
};

/* ---- waiting ---- */

/* mtl_frame_acquire(), or with a wake_fd as its header says. */
int AcquireFrame(mtl_session_handle h, int wake_fd, mtl_frame** f, int timeout_ms) {
  if (!wake_fd) return mtl_frame_acquire(h, f, MTL_MS(timeout_ms));
  while (true) {
    int ret = mtl_frame_acquire(h, f, 0);
    if (ret != -ETIMEDOUT) return ret;
    pollfd p = {wake_fd, POLLIN, 0};
    if (poll(&p, 1, timeout_ms) <= 0) {
      ret = mtl_frame_acquire(h, f, 0);
      if (ret) return ret;
      ADD_FAILURE() << "wake_fd did not tell of this frame";
      SESSION_OK(mtl_frame_release(*f));
      return -ETIMEDOUT;
    }
    uint64_t news = 0;
    EXPECT_EQ(read(wake_fd, &news, sizeof(news)), static_cast<ssize_t>(sizeof(news)));
  }
}

void PutIp(char* text, const uint8_t* ip) {
  ASSERT_NE(inet_ntop(AF_INET, ip, text, MTL_IP_TEXT_LEN), nullptr);
}

Stream Common(mtl_session_media media, const char* name) {
  Stream s;
  s.c.size = sizeof(s.c);
  s.c.media = media;
  s.c.name = name;
  s.c.payload_type = 112;
  s.c.leg[0].udp_port = NextUdpPort();
  return s;
}

}  // namespace

/* ---- streams ---- */

uint64_t Stream::MediaIndex(const mtl_frame* f) const {
  /* the time of ANC is rounded down, by less than a frame */
  return c.media == MTL_SESSION_ANC ? st_frame_index_at(c.anc.fps, f->media_time)
                                    : f->media_index;
}

uint64_t Stream::MediaTime(uint64_t index) const {
  if (c.media == MTL_SESSION_AUDIO)
    return st_sample_media_time(st30_get_sample_rate(c.audio.sampling), index);
  return st_frame_media_time(c.media == MTL_SESSION_ANC ? c.anc.fps : c.video.fps, index);
}

uint64_t Stream::RtpTime(uint64_t index) const {
  if (c.media == MTL_SESSION_AUDIO) return index;
  uint32_t num = 0, den = 0;
  st_fps_rational(c.media == MTL_SESSION_ANC ? c.anc.fps : c.video.fps, &num, &den);
  return static_cast<uint64_t>(static_cast<unsigned __int128>(index) * den * 90000 / num);
}

static bool IsFree(uint16_t port) {
  const int fd = socket(AF_INET, SOCK_DGRAM, 0);
  sockaddr_in a = {};
  a.sin_family = AF_INET;
  a.sin_port = htons(port);
  const int ret = bind(fd, reinterpret_cast<const sockaddr*>(&a), sizeof(a));
  close(fd);
  return !ret;
}

/* Below the ports that Linux gives away. A session with RETRANSMIT also uses the next
 * one, and a run of all cases needs less than 1000. */
uint16_t NextUdpPort() {
  static uint16_t port = 10000 + getpid() % 22 * 1000;
  do {
    port += 2;
    if (port >= 32000) port = 10000;
  } while (!IsFree(port) || !IsFree(port + 1));
  return port;
}

mtl_session_config Stream::Config(mtl_session_dir dir) const {
  const auto* ctx = st_test_ctx();
  const bool tx = dir == MTL_SESSION_TX;
  mtl_session_config r = c;
  r.dir = dir;
  if (!tx) r.flags |= rx_flags;
  r.wake_fd = tx ? tx_wake_fd : rx_wake_fd;
  if (!tx) {
    r.video.pacing = ST21_PACING_NARROW;
    r.video.packing = ST20_PACKING_BPM;
    r.codec.quality = ST22_QUALITY_MODE_SPEED;
    r.delay_ns = 0;
    if (rx_udp_port) r.leg[0].udp_port = rx_udp_port;
  }
  const int legs = two_legs ? 2 : 1;
  for (int i = 0; i < legs; i++) {
    const int tx_port = i;
    const int rx_port = two_legs && ctx->para.num_ports < 4 ? i : i + legs;
    (void)snprintf(r.leg[i].port, sizeof(r.leg[i].port), "%s",
                   ctx->para.port[tx ? tx_port : rx_port]);
    PutIp(r.leg[i].ip,
          multicast ? ctx->mcast_ip_addr[i] : ctx->para.sip_addr[tx ? rx_port : tx_port]);
    r.leg[i].udp_port = r.leg[0].udp_port;
  }
  return r;
}

Stream Video(st_frame_fmt frame_fmt, st20_fmt wire_fmt, uint32_t width, uint32_t height,
             st_fps fps, bool interlaced, size_t linesize) {
  Stream s = Common(MTL_SESSION_VIDEO, "session_video");
  s.c.video.width = width;
  s.c.video.height = height;
  s.c.video.fps = fps;
  s.c.video.interlaced = interlaced;
  s.c.video.frame_fmt = frame_fmt;
  s.c.video.wire_fmt = wire_fmt;
  s.c.video.linesize = linesize;
  s.content = std::make_shared<PictureContent>(s.c.video);
  s.rate = st_frame_rate(fps);
  return s;
}

Stream Compressed(size_t codestream_size, st22_codec codec, uint32_t width,
                  uint32_t height, st_fps fps, bool interlaced) {
  Stream s = Common(MTL_SESSION_COMPRESSED, "session_compressed");
  s.c.video.width = width;
  s.c.video.height = height;
  s.c.video.fps = fps;
  s.c.video.interlaced = interlaced;
  s.c.video.frame_fmt = codec == ST22_CODEC_JPEGXS ? ST_FRAME_FMT_JPEGXS_CODESTREAM
                                                   : ST_FRAME_FMT_H264_CBR_CODESTREAM;
  s.c.codec.codec = codec;
  s.c.codec.codestream_size = codestream_size;
  s.content = std::make_shared<CodestreamContent>(codestream_size);
  s.rate = st_frame_rate(fps);
  return s;
}

Stream CompressedPixels(size_t codestream_size, st22_codec codec, st_frame_fmt fmt,
                        uint32_t width, uint32_t height, st_fps fps, bool interlaced) {
  Stream s = Compressed(codestream_size, codec, width, height, fps, interlaced);
  s.c.video.frame_fmt = fmt;
  s.c.codec.quality = ST22_QUALITY_MODE_QUALITY;
  s.content = std::make_shared<CodedPictureContent>(
      st_frame_size(fmt, width, height, interlaced), codestream_size);
  s.can_swap = true;
  return s;
}

Stream Audio(st30_fmt fmt, uint16_t channels, st30_sampling sampling, st30_ptime ptime,
             int numbers, int frame_ms) {
  Stream s = Common(MTL_SESSION_AUDIO, "session_audio");
  s.c.audio.fmt = fmt;
  s.c.audio.channels = channels;
  s.c.audio.sampling = sampling;
  s.c.audio.ptime = ptime;
  /* whole packets, as the default of about 10 ms */
  const int packet = st30_get_packet_size(fmt, ptime, sampling, channels);
  const int samples = st30_get_sample_num(ptime, sampling);
  const int rate = st30_get_sample_rate(sampling);
  const int packets = std::max(rate / 1000 * frame_ms / samples, 1);
  if (frame_ms != 10) s.c.audio.frame_samples = samples * packets;
  s.content = std::make_shared<AudioContent>(
      packet, static_cast<size_t>(packet) * packets, numbers);
  s.step = samples * packets;
  s.rate = static_cast<double>(rate) / (samples * packets);
  return s;
}

Stream Anc(st_fps fps, bool interlaced) {
  Stream s = Common(MTL_SESSION_ANC, "session_anc");
  s.c.anc.fps = fps;
  s.c.anc.interlaced = interlaced;
  s.content = std::make_shared<AncContent>();
  s.rate = st_frame_rate(fps);
  return s;
}

uint64_t LinkBps(const std::vector<Stream>& streams) {
  uint64_t bps = 0;
  for (const Stream& s : streams) {
    const auto& v = s.c.video;
    if (s.c.media == MTL_SESSION_VIDEO)
      bps += mtl_test::st20_bps(static_cast<int>(v.width), static_cast<int>(v.height),
                                v.wire_fmt, v.fps, v.interlaced);
    if (s.c.media == MTL_SESSION_COMPRESSED)
      bps += mtl_test::codestream_bps(s.c.codec.codestream_size, v.fps);
  }
  return bps;
}

/* ---- sessions ---- */

namespace {

mtl_session_handle Create(const mtl_session_config& c) {
  mtl_session_handle h = nullptr;
  SESSION_OK(mtl_session_create(st_test_ctx()->handle, &c, &h));
  EXPECT_NE(h, nullptr);
  return h;
}

}  // namespace

Session::Session(const mtl_session_config& c) : Session(Create(c), c) {
}

Session::Session(mtl_session_handle h, const mtl_session_config& c)
    : h_(h),
      may_keep_a_frame_(
          c.dir == MTL_SESSION_TX && !mtl_test::is_kernel_loopback(st_test_ctx()) &&
          (c.media == MTL_SESSION_VIDEO || c.media == MTL_SESSION_COMPRESSED)) {
}

Session::Session(Session&& o) noexcept
    : h_(std::exchange(o.h_, nullptr)), may_keep_a_frame_(o.may_keep_a_frame_) {
}

void Session::Free() {
  Free(may_keep_a_frame_ ? 100 : 1000);
}

void Session::Free(int timeout_ms) {
  mtl_session_handle h = std::exchange(h_, nullptr);
  if (!h) return;
  const int ret = mtl_session_free(h, MTL_MS(timeout_ms));
  if (ret == -ETIMEDOUT && may_keep_a_frame_) return;
  EXPECT_EQ(ret, 0) << mtl_last_error();
}

void Session::Update(const mtl_session_config& c) {
  SESSION_OK(mtl_session_update(h_, &c));
}

mtl_session_info Session::Info() const {
  mtl_session_info info = {};
  SESSION_OK(mtl_session_get_info(h_, &info, sizeof(info)));
  return info;
}

mtl_session_status Session::Status() const {
  mtl_session_status status = {};
  SESSION_OK(mtl_session_get_status(h_, &status, sizeof(status)));
  uint64_t sum = status.frames_ok + status.frames_damaged + status.frames_under_way;
  for (uint64_t lost : status.frames_lost) sum += lost;
  EXPECT_EQ(sum, status.frames_total);
  return status;
}

/* ---- the sender ---- */

/* opaque is the number of the frame + 1, so that 0 is none. */
static void TakeResult(const mtl_frame* f, Results* results) {
  const auto number = static_cast<int>(reinterpret_cast<intptr_t>(f->opaque));
  if (!number) return;
  Result& r = (*results)[number - 1];
  r = {r.submitted, true, f->cause, f->media_index, f->margin_ns};
}

bool SendOne(const Session& tx, const Stream& s, int n, uint64_t media_time,
             Results* results) {
  mtl_frame* f = nullptr;
  int ret = AcquireFrame(tx.get(), s.tx_wake_fd, &f, kFrameTimeoutMs);
  EXPECT_EQ(ret, 0) << "no free frame for number " << n << ": " << mtl_last_error();
  if (ret < 0) return false;
  if (results) TakeResult(f, results);
  f->opaque = reinterpret_cast<void*>(intptr_t{n} + 1);
  if (s.c.media != MTL_SESSION_ANC) {
    EXPECT_EQ(f->data_size, f->buffer_size);
  }
  if (s.c.video.interlaced) f->second_field = n % 2;
  s.content->Write(f, n);
  if (results)
    (*results)[n] = {mtl_ptp_read_time(st_test_ctx()->handle), false, MTL_CAUSE_NONE, 0,
                     0};
  ret = mtl_frame_submit(tx.get(), f, media_time);
  EXPECT_EQ(ret, 0) << mtl_last_error();
  const int released = mtl_frame_release(f);
  EXPECT_EQ(released, 0) << mtl_last_error();
  return !ret && !released;
}

Sender::Sender(const Session& tx, const Stream& s, int first, const Times& time)
    : tx_(tx) {
  thread_ = std::thread([this, &tx, &s, first, time] {
    for (int n = first; !stop_ && SendOne(tx, s, n, time ? time(n) : 0, &results_); n++)
      sent_++;
  });
}

void Sender::Stop() {
  stop_ = true;
  if (thread_.joinable()) thread_.join();
}

Results Sender::Finish() {
  Stop();
  std::vector<mtl_frame*> all;
  mtl_frame* f = nullptr;
  /* 8 frames take 160 ms at 50 fps. A network card makes this wait each time. */
  while (all.size() < tx_.Info().frame_count &&
         !mtl_frame_acquire(tx_.get(), &f, MTL_MS(400))) {
    TakeResult(f, &results_);
    f->opaque = nullptr;
    all.push_back(f);
  }
  for (mtl_frame* held : all) SESSION_OK(mtl_frame_release(held));
  for (size_t i = 0; i < all.size(); i++) {
    SESSION_OK(mtl_frame_acquire(tx_.get(), &f, MTL_MS(400)));
    if (!f) break;
    EXPECT_TRUE(!f->cause && !f->media_index && !f->margin_ns) << "told twice";
    SESSION_OK(mtl_frame_release(f));
  }
  for (auto r = results_.begin(); r != results_.end();)
    r = r->second.told ? std::next(r) : results_.erase(r);
  return results_;
}

/* ---- the receiver ---- */

/* The packets that the kernel dropped at a UDP port of this process, on all legs. Only
 * the kernel sockets of MTL have such a port, so it is 0 on a network card. */
static uint64_t KernelDrops(uint16_t port) {
  uint64_t drops = 0;
  std::error_code error;
  for (const auto& entry : std::filesystem::directory_iterator("/proc/self/fd", error)) {
    const int fd = std::stoi(entry.path().filename());
    sockaddr_in a = {};
    socklen_t len = sizeof(a);
    if (getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len)) continue;
    if (a.sin_family != AF_INET || a.sin_port != htons(port)) continue;
    uint32_t info[SK_MEMINFO_VARS] = {};
    len = sizeof(info);
    EXPECT_EQ(getsockopt(fd, SOL_SOCKET, SO_MEMINFO, info, &len), 0) << strerror(errno);
    drops += info[SK_MEMINFO_DROPS];
  }
  return drops;
}

Receiver::Receiver(const Session& rx, const Stream& s)
    : rx_(rx), s_(s), buffer_size_(rx.Info().buffer_size) {
}

bool Receiver::Acquire(mtl_frame** f, int timeout_ms) {
  const int ret = AcquireFrame(rx_.get(), s_.rx_wake_fd, f, timeout_ms);
  if (ret) {
    EXPECT_EQ(ret, -ETIMEDOUT) << mtl_last_error();
  }
  return !ret;
}

void Receiver::Check(const mtl_frame* f, Received* r) {
  const bool is_anc = s_.c.media == MTL_SESSION_ANC;
  const bool is_audio = s_.c.media == MTL_SESSION_AUDIO;
  const uint64_t index = s_.MediaIndex(f);
  const bool complete = f->cause == MTL_CAUSE_NONE;
  const int n = s_.content->Read(f, !complete);
  auto wrong = [&](const std::string& why) {
    if (!r->wrong++)
      ADD_FAILURE() << s_.c.name << ", after frame " << last_ << ": " << why;
  };

  if (!complete) {
    r->incomplete++;
    if (f->cause == MTL_CAUSE_UNKNOWN)
      r->unknown_cause++;
    else if (f->cause != MTL_CAUSE_PACKET_LOSS)
      wrong("this cause does not exist");
    if (!(s_.rx_flags & MTL_SESSION_FLAG_INCOMPLETE) && !is_anc)
      wrong("it is not complete, but the session did not ask for such frames");
  }
  if (n < 0) return wrong("the content is wrong");

  /* the number that is counted on after numbers() */
  const int64_t numbers = s_.content->numbers();
  const int64_t from = std::max<int64_t>(last_ - kLookBack, 0);
  const int64_t number = from + ((n - from) % numbers + numbers) % numbers;
  if (!seen_.insert(number).second) wrong("it came twice");
  if (number < last_ && !s_.can_swap) wrong("it came too late");
  if (last_ >= 0 && number == last_ + 1 && index == last_index_ + s_.step) r->in_step++;
  last_ = std::max(last_, number);

  const bool interlaced = is_anc ? s_.c.anc.interlaced : s_.c.video.interlaced;
  if (f->second_field != (interlaced && number % 2)) wrong("it is the other field");
  if (f->buffer_size != buffer_size_) wrong("buffer_size");
  if (index <= last_index_ && !s_.can_swap) wrong("media_index does not grow");
  last_index_ = index;

  /* The RTP time is exactly that of a frame, rounded down to a tick, or of the first
   * sample of a packet. So a stream of 60 fps is not taken for one of 59.94. */
  if (f->rtp_timestamp != static_cast<uint32_t>(s_.RtpTime(index)) ||
      (is_audio && !s_.timed &&
       index % st30_get_sample_num(s_.c.audio.ptime, s_.c.audio.sampling)))
    wrong("rtp_timestamp " + std::to_string(f->rtp_timestamp) +
          " is not that of a frame");
  if (s_.MediaTime(index) - f->media_time > (is_anc ? kTickNs : 0)) wrong("media_time");
  const uint64_t now = mtl_ptp_read_time(st_test_ctx()->handle);
  if (s_.c.delay_ns != MTL_DELAY_ANY &&
      std::max(now, f->media_time) - std::min(now, f->media_time) >
          uint64_t{2} * NS_PER_S)
    wrong("media_time is not that of now");
  /* ST 2110-21: the second fields have the odd numbers */
  if (interlaced && f->second_field != (index % 2 != 0))
    wrong("media_index is that of the other field");

  const uint64_t on_legs = uint64_t{f->pkts_recv[0]} + f->pkts_recv[1];
  if (is_audio ? f->pkts_arrived || on_legs
               : !f->pkts_arrived || on_legs < f->pkts_arrived)
    wrong("the packet counts");
  /* two legs, or an answer to a request that came twice: MTL uses only one of the two */
  const bool can_repeat = s_.two_legs || s_.c.flags & MTL_SESSION_FLAG_RETRANSMIT;
  if (!can_repeat && on_legs != f->pkts_arrived) wrong("the packets of the legs");

  const bool timing = s_.rx_flags & MTL_SESSION_FLAG_TIMING_PARSER;
  if (!!f->timing[0] != timing) wrong("timing");
  if (complete) r->complete++;
  if (complete && on_frame) on_frame(f, number);
}

Received Receiver::Get(int count) {
  Received r;
  uint64_t start = 0, before = 0;
  seen_.clear();
  while (r.complete + r.incomplete + r.wrong < count) {
    mtl_frame* f = nullptr;
    if (!Acquire(&f, kFrameTimeoutMs)) {
      ADD_FAILURE() << s_.c.name << ": only " << r.complete << " complete and "
                    << r.incomplete << " incomplete of " << count
                    << " frames came, then none for " << kFrameTimeoutMs << " ms";
      break;
    }
    Check(f, &r);
    SESSION_OK(mtl_frame_release(f));
    const uint64_t now = st_test_get_monotonic_time();
    if (before) r.longest_wait_ns = std::max(r.longest_wait_ns, now - before);
    before = now;
    if (r.complete == kWarmUp && !start) start = now;
    if (start && now > start)
      r.rate = static_cast<double>(r.complete - kWarmUp) * NS_PER_S /
               static_cast<double>(now - start);
  }
  r.drops = KernelDrops(s_.rx_udp_port ? s_.rx_udp_port : s_.c.leg[0].udp_port);
  if (seen_.empty()) return r;
  r.first = static_cast<int>(*seen_.begin());
  r.last = static_cast<int>(*seen_.rbegin());
  r.missing = r.last - r.first + 1 - static_cast<int>(seen_.size());
  return r;
}

void Receiver::ExpectQuiet() {
  const uint64_t end = st_test_get_monotonic_time() + NS_PER_S;
  mtl_frame* f = nullptr;
  while (Acquire(&f, 200)) {
    SESSION_OK(mtl_frame_release(f));
    if (st_test_get_monotonic_time() > end) {
      ADD_FAILURE() << s_.c.name << ": frames still come";
      return;
    }
  }
}

/* ---- the loop ---- */

void CheckRate(const Received& r, const Stream& s, double least) {
  info("%s, %s: %d frames, %d missing, %d in step, %" PRIu64
       " drops, longest wait %.1f ms, %.2f fps of %.2f\n",
       __func__, s.c.name, r.complete, r.missing, r.in_step, r.drops,
       static_cast<double>(r.longest_wait_ns) / NS_PER_MS, r.rate, s.rate);
  const bool kernel = mtl_test::is_kernel_loopback(st_test_ctx());
  const double tenth = std::min(least, 0.1);
  EXPECT_LE(r.missing, (r.missing + r.complete) * (1 - (r.drops ? tenth : least)));
  if (!r.drops) {
    EXPECT_GT(r.in_step, 0) << "no two frames follow each other at the rate";
    EXPECT_LT(r.longest_wait_ns, kPauseNs);
  }
  if (kernel) least = tenth;
  /* a busy computer can cost two frame times, which is much in a short test */
  const double measured = r.complete - kWarmUp;
  EXPECT_GE(r.rate, s.rate * least * measured / (measured + 2));
  if (!kernel) {
    EXPECT_LE(r.rate, s.rate * 1.1);
  }
}

/* Both sides say what the test counted, and after no drop nothing is missing. On a
 * network card the link can start in the middle of a frame. */
static void CheckStatus(const Session& tx, const Session& rx, const Stream& s, int sent,
                        const Received& got) {
  const mtl_session_status in = rx.Status(), out = tx.Status();
  EXPECT_EQ(out.frames_total, sent);
  EXPECT_EQ(out.frames_lost[MTL_CAUSE_LATE] + out.frames_lost[MTL_CAUSE_SAME_TIME], 0u);
  EXPECT_EQ(in.frames_ok, got.complete);
  EXPECT_EQ(in.frames_damaged, got.incomplete);
  EXPECT_GT(in.leg[0].pkts, 0u);
  EXPECT_GT(in.leg[0].bytes, in.leg[0].pkts);
  EXPECT_GT(out.leg[0].pkts, 0u);
  EXPECT_GE(out.leg[0].bytes, out.leg[0].pkts); /* both can be MTL_NOT_COUNTED */
  EXPECT_LE(static_cast<double>(in.leg[0].pkts), 1.1 * out.leg[0].pkts);
  if (KernelDrops(s.c.leg[0].udp_port) || !mtl_test::is_kernel_loopback(st_test_ctx()))
    return;
  EXPECT_EQ(in.frames_lost[MTL_CAUSE_PACKET_LOSS], 0u);
  EXPECT_EQ(in.leg[0].pkts_missing, 0u);
  EXPECT_EQ(in.pkts_unrecovered, 0u);
}

void Loop(const std::vector<Stream>& streams, int count, double least,
          const Receiver::OnFrame& on_frame, std::vector<Received>* received) {
  MTL_TEST_REQUIRE_LINK_BPS(LinkBps(streams));
  std::vector<Session> rx, tx;
  for (const Stream& s : streams) {
    rx.emplace_back(s, MTL_SESSION_RX);
    tx.emplace_back(s, MTL_SESSION_TX);
    ASSERT_TRUE(rx.back() && tx.back());
  }

  std::vector<Received> got(streams.size());
  std::vector<std::unique_ptr<Sender>> senders;
  std::vector<std::thread> receivers;
  for (size_t i = 0; i < streams.size(); i++) {
    senders.push_back(std::make_unique<Sender>(tx[i], streams[i]));
    receivers.emplace_back([&, i] {
      Receiver r(rx[i], streams[i]);
      r.on_frame = on_frame;
      got[i] = r.Get(count);
    });
  }
  for (auto& r : receivers) r.join();
  for (auto& s : senders) s->Stop();

  for (size_t i = 0; i < streams.size(); i++) {
    SCOPED_TRACE("stream " + std::to_string(i));
    EXPECT_EQ(got[i].complete, count);
    CheckRate(got[i], streams[i], least);
    CheckStatus(tx[i], rx[i], streams[i], senders[i]->sent(), got[i]);
  }
  if (received) *received = got;
}

/* ---- the relay ---- */

namespace {

sockaddr_in LocalAddress(uint16_t port) {
  sockaddr_in a = {};
  a.sin_family = AF_INET;
  a.sin_port = htons(port);
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  return a;
}

int LocalSocket(uint16_t port) {
  const int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
  const sockaddr_in a = LocalAddress(port);
  EXPECT_EQ(bind(fd, reinterpret_cast<const sockaddr*>(&a), sizeof(a)), 0) << port;
  return fd;
}

void SendLocal(int fd, uint16_t port, const uint8_t* packet, size_t len) {
  const sockaddr_in a = LocalAddress(port);
  EXPECT_EQ(sendto(fd, packet, len, 0, reinterpret_cast<const sockaddr*>(&a), sizeof(a)),
            static_cast<ssize_t>(len));
}

}  // namespace

/* MTL asks for lost packets at the port after that of the stream. */
Relay::Relay(Stream* s, Wire wire)
    : tx_port_(s->c.leg[0].udp_port), rx_port_(NextUdpPort()) {
  s->rx_udp_port = rx_port_;
  data_ = LocalSocket(tx_port_);
  back_ = LocalSocket(rx_port_ + 1);
  thread_ = std::thread([this, wire = std::move(wire)] { Run(wire); });
}

Relay::~Relay() {
  stop_ = true;
  thread_.join();
  close(data_);
  close(back_);
}

void Relay::Run(const Wire& wire) {
  uint8_t p[2048];
  bool started = false;
  uint16_t last_seq = 0;
  uint32_t last_rtp = 0;
  int frame = -1, pkt = 0;

  while (!stop_) {
    pollfd fds[2] = {{data_, POLLIN, 0}, {back_, POLLIN, 0}};
    if (poll(fds, 2, 50) <= 0) continue;
    ssize_t len = recv(back_, p, sizeof(p), 0);
    if (len > 0) {
      requests_++;
      SendLocal(back_, tx_port_ + 1, p, len);
    }
    len = recv(data_, p, sizeof(p), 0);
    if (len < 12) continue;
    const uint16_t seq = static_cast<uint16_t>(p[2] << 8 | p[3]);
    uint32_t rtp;
    memcpy(&rtp, p + 4, sizeof(rtp));
    if (started && static_cast<int16_t>(seq - last_seq) <= 0) {
      again_++;
    } else {
      if (!started || rtp != last_rtp) frame++, pkt = 0;
      started = true;
      last_seq = seq;
      last_rtp = rtp;
      if (!wire(frame, pkt++, p)) {
        lost_++;
        continue;
      }
    }
    SendLocal(data_, rx_port_, p, len);
  }
}

}  // namespace session_test
