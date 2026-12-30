/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/**
 * @file mtl_session.h
 *
 * EXPERIMENTAL: calls and structs can change in each release. So build your program
 * again with each release of MTL.
 *
 * Two things: a SESSION is one stream in one direction, a FRAME is one piece of it.
 *
 *   send:     acquire(tx) -> fill it -> submit(tx, frame, time) -> release
 *   receive:  acquire(rx) -> read it                            -> release
 *
 * 1. Calls return 0 or a negative errno value. mtl_last_error() says it in words.
 * 2. A wait ends after its timeout in ns. 0 does not wait, except in mtl_session_free().
 * 3. Every frame you acquire, you release exactly once, also if a submit failed. Do not
 *    release it twice, and do not use a freed session: MTL finds this only sometimes.
 * 4. Write into a frame only before you submit it. Read it until you release it.
 * 5. The memory of the frames belongs to MTL, until mtl_session_free().
 * 6. Any thread may call, also two at once, but for one frame only one at a time.
 *    mtl_session_free() must be the last call of its session. MTL never calls your code.
 * 7. All times are in ns of TAI since 1970. Read the clock with mtl_ptp_read_time(), and
 *    calculate with mtl_time.h. Start ptp4l or phc2sys before the program: if the clock
 *    jumps, calculate the frame number again. See doc/experimental/session_api.md.
 */

#ifndef _MTL_SESSION_H_
#define _MTL_SESSION_H_

#include <errno.h>

#include "../st30_pipeline_api.h"
#include "../st40_pipeline_api.h"
#include "../st_pipeline_api.h"
#include "mtl_time.h"

#if defined(__cplusplus)
extern "C" {
#endif

/** A time in ms, for the timeouts in ns */
#define MTL_MS(ms) (UINT64_C(1000000) * (ms))

/* ---- Start ----------------------------------------------------------------------- */

/**
 * Open the network ports and start MTL. Every part of a process may call it: the first
 * call starts MTL, later ones join. Each needs one mtl_close(). The log has only warnings
 * and errors, see mtl_set_log_level().
 *
 * @param ports
 *   One or more, with commas between them. NULL: the environment variable MTL_PORTS.
 *   "kernel:lo"                      this computer only, to try things out
 *   "kernel:eth0"                    any network card, but the packet timing is poor
 *   "0000:af:01.0=192.168.85.60/24"  a card that is set up for MTL, and its address. No
 *                                    "/24": 24. "=dhcp" asks the network for one
 * @param mt
 *   The handle, also for the calls of mtl_api.h, but not mtl_uninit().
 *   NULL after an error.
 * @return
 *   0. If it fails, mtl_last_error() says why, and for an unknown port it lists the ports
 *   of this computer. -EBUSY: MTL runs already in another way, for example with other
 *   ports or from mtl_init(), or it cannot start again in this process.
 *   Programs that need more settings call mtl_init() instead.
 */
int mtl_open(const char* ports, mtl_handle* mt);

/**
 * The end of one mtl_open(). MTL keeps the ports until the process ends, because DPDK
 * starts only once per process.
 *
 * @return
 *   0. -EINVAL: not a handle of mtl_open(), or it is closed already. -EBUSY: it is the
 *   last one, and a session is still there. mtl_last_error() names it.
 */
int mtl_close(mtl_handle mt);

/**
 * Why the last call of this header failed in this thread, in one sentence: the field, its
 * value, and what is right. Never NULL. -ETIMEDOUT is an answer and no failure. Read it
 * before the next call.
 */
const char* mtl_last_error(void);

/* ---- What to send or receive ----------------------------------------------------- */
/* A field that is 0 has its default. You must set: size, dir, media and leg[0].ip. VIDEO
 * and COMPRESSED: width and height. COMPRESSED: codestream_size, only RX with pixels in
 * memory has a default. AUDIO: channels. A field that this media or direction does not
 * use must be 0, else create returns -EINVAL. */

typedef struct mtl_session_impl* mtl_session_handle;

/** Length of an IP address as text, with the 0 at its end. */
#define MTL_IP_TEXT_LEN (46)

enum mtl_session_dir {
  MTL_SESSION_TX = 1,
  MTL_SESSION_RX = 2,
};

enum mtl_session_media {
  MTL_SESSION_VIDEO = 1,      /**< ST 2110-20. Fill in: video */
  MTL_SESSION_COMPRESSED = 2, /**< ST 2110-22. Fill in: video and codec */
  MTL_SESSION_AUDIO = 3,      /**< ST 2110-30 and -31. Fill in: audio */
  MTL_SESSION_ANC = 4,        /**< ST 2110-40. Fill in: anc */
};

/** One network path. Two of them carry the same packets (ST 2022-7). */
struct mtl_session_leg {
  char ip[MTL_IP_TEXT_LEN];        /**< IPv4. TX: destination. RX: group, or the sender.
                                        "": there is no such leg, and the rest of it
                                        must be 0 */
  uint16_t udp_port;               /**< 0: 20000 */
  char source_ip[MTL_IP_TEXT_LEN]; /**< RX: join the group only for this sender. A DPDK
                                        port does not check it: what the network
                                        delivers from other senders comes too */
  char port[MTL_PORT_MAX_LEN];     /**< the card, each leg has its own. "": the first one
                                        for leg 0, the second one for leg 1 */
};

/** COMPRESSED uses the fields up to frame_fmt. */
struct mtl_session_video {
  uint32_t width;              /**< at most 32767, as the height. Only whole groups of
                                    pixels: 4:2:2 even, 4:2:0 a multiple of 4, V210 of 6,
                                    4:4:4 and RGB of 4 with 10 bit and of 2 with 12 bit */
  uint32_t height;             /**< of the whole picture, also if interlaced. 4:2:0: each
                                    frame or field has an even number of lines */
  enum st_fps fps;             /**< interlaced: fields. 0 is 59.94 */
  bool interlaced;             /**< a frame is one field */
  enum st_frame_fmt frame_fmt; /**< in memory. 0: planar 4:2:2, 10 bit. COMPRESSED: the
                                    format of the codec if your program has the codec, and
                                    one of pixels if a codec plugin of MTL does it */
  enum st20_fmt wire_fmt;      /**< on the network. 0: 4:2:2, 10 bit. MTL converts
                                    if it differs. YUV420CUSTOM8 needs YUV_420_8BIT, and
                                    YUV422CUSTOM8 needs YUV_422_8BIT */
  size_t linesize;             /**< bytes from line to line in memory. 0: no gap. Only
                                    with one plane and no conversion. Lines of at least
                                    1352 bytes, except TX with GPM_SL */
  enum st21_pacing pacing;     /**< TX: narrow or wide. 0: narrow */
  enum st20_packing packing;   /**< TX. 0: BPM */
};

struct mtl_session_codec {
  enum st22_codec codec; /**< 0: JPEG XS */
  /** The most bytes of one compressed frame, or field. A codec plugin aims at it. RX with
   * pixels in memory: 0 is the size of the picture. At most 2147483647. */
  size_t codestream_size;
  enum st22_quality_mode quality; /**< TX with a codec plugin. 0: speed */
  uint32_t threads;               /**< with a codec plugin. 0: it chooses */
  bool no_boxes; /**< without the boxes of ST 2110-22. Both sides must agree. Only JPEG XS
                      has them */
};

struct mtl_session_audio {
  enum st30_fmt fmt;           /**< 0: PCM8. Big-endian in memory, as on the network */
  uint16_t channels;           /**< as many as fit in a packet of 1440 bytes */
  enum st30_sampling sampling; /**< 0: 48 kHz */
  enum st30_ptime ptime;       /**< 0: 1 ms. 44.1 kHz: ST31_PTIME_1_09MS and shorter */
  uint32_t frame_samples;      /**< of each channel, whole packets. 0: about 10 ms */
};

struct mtl_session_anc {
  enum st_fps fps; /**< TX: of the video it belongs to. 0: 59.94. RX: does nothing */
  bool interlaced; /**< RX: MTL finds it out from the packets */
  /** Bytes of data in one frame, at most 65535. 0: enough for each frame */
  size_t max_size;
};

/** RX: give me frames with lost packets too, see mtl_frame.cause. Audio that is missing
 * is silence. */
#define MTL_SESSION_FLAG_INCOMPLETE (MTL_BIT32(0))
/** RX video: measure the packet timing of the sender, see mtl_frame.timing. Only 640x480,
 * 1280x720, 1920x1080, 3840x2160 and 7680x4320. You do not get the first frames. */
#define MTL_SESSION_FLAG_TIMING_PARSER (MTL_BIT32(1))
/** VIDEO and COMPRESSED, both sides: the receiver asks for lost packets, and the sender
 * sends them again. Both must be MTL. */
#define MTL_SESSION_FLAG_RETRANSMIT (MTL_BIT32(2))

/** For delay_ns: as soon as possible. The media time makes the RTP timestamp only. */
#define MTL_DELAY_ANY (UINT64_MAX)

struct mtl_session_config {
  size_t size; /**< sizeof(struct mtl_session_config) */
  enum mtl_session_dir dir;
  enum mtl_session_media media;
  const char* name; /**< for the log and the statistics, up to 31 characters */
  uint32_t flags;   /**< MTL_SESSION_FLAG_* */

  struct mtl_session_leg leg[MTL_SESSION_PORT_MAX];
  uint8_t payload_type; /**< 0: TX: 96. RX: any */
  uint32_t ssrc;        /**< 0: TX: MTL chooses. RX: any */

  struct mtl_session_video video;
  struct mtl_session_codec codec;
  struct mtl_session_audio audio;
  struct mtl_session_anc anc;

  /**
   * TX: a frame leaves this long after its media time, at most 0.5 s. The RTP timestamp
   * stays that of the media time. 0: for a file. A camera: two frame times, one until its
   * picture is ready and one for your program. It is rounded up to whole frames, except
   * for AUDIO, and to an even number of fields. Or MTL_DELAY_ANY.
   */
  uint64_t delay_ns;
  uint32_t frame_count; /**< 0: 3. VIDEO and COMPRESSED: 2 to 8. AUDIO and ANC: 2 to
                             65535 */
  /**
   * An eventfd of yours, made with EFD_NONBLOCK. MTL adds 1 when acquire may have a new
   * frame. Read it first, then acquire with timeout 0 until -ETIMEDOUT. Many sessions can
   * share one, but only one thread may read it. You can write to it too, to wake your
   * thread. MTL keeps a duplicate: close yours when you like. 0: none.
   */
  int wake_fd;
};

/* ---- Session --------------------------------------------------------------------- */

/**
 * MTL copies the configuration. On failure *session is NULL. TX to a unicast address
 * waits until the receiver answers ARP: at most 60 s, or arp_timeout_s of mtl_init().
 *
 * @return
 *   0. -EINVAL: a field is wrong. -ENOTSUP: this MTL cannot do that. -EIO: MTL could
 *   not create it, for example because no queue is free. mtl_last_error() tells more.
 */
int mtl_session_create(mtl_handle mt, const struct mtl_session_config* config,
                       mtl_session_handle* session);

/**
 * TX: wait until all submitted frames have come back, at most timeout_ns, then free. The
 * free itself then waits up to 1 s for each frame that MTL has not started, and about
 * 1.1 s plus a frame time for the last packets, also with 0. With a port that sends
 * nothing this can take many seconds.
 * A network card keeps the last video frame, so there this waits for the whole timeout,
 * although the frame is sent.
 *
 * @return
 *   0: the session is gone. -ETIMEDOUT: it is gone too, but not all frames had come back,
 *   and these may be sent or not. -EBUSY: you hold a frame, or another call runs. The
 *   session goes on as before.
 */
int mtl_session_free(mtl_session_handle session, uint64_t timeout_ns);

/**
 * Change the addresses and UDP ports of the legs, at once. The frame that is under way is
 * lost. TX to a unicast address waits for ARP as create does, and meanwhile the session
 * can stop. All other fields must be as for create, but the name is ignored.
 *
 * @return
 *   0. -EINVAL: a field is wrong, and nothing was changed. -ENOTSUP: something else
 *   differs too, and nothing was changed: free the session and create a new one.
 *   mtl_last_error() names the field. Another error: the session went back to its old
 *   addresses. If mtl_last_error() says that this failed too, a leg can have the old or
 *   the new one, until an update returns 0.
 */
int mtl_session_update(mtl_session_handle session,
                       const struct mtl_session_config* config);

/** What MTL chose for you. */
struct mtl_session_info {
  uint32_t frame_count;
  size_t buffer_size; /**< of each frame, see mtl_frame.buffer_size */
  char src_ip[MTL_SESSION_PORT_MAX][MTL_IP_TEXT_LEN]; /**< of the network port */
  bool converts; /**< the CPU changes the pixel format */
  int numa_node; /**< of the card of leg 0 */
};
/** @param size  sizeof(struct mtl_session_info), else -EINVAL */
int mtl_session_get_info(mtl_session_handle session, struct mtl_session_info* info,
                         size_t size);

/* ---- Frames ---------------------------------------------------------------------- */

/** Why a frame is not complete, or was not sent. */
enum mtl_cause {
  MTL_CAUSE_NONE = 0, /**< RX: complete. TX: built, not proof that it was sent */
  MTL_CAUSE_LATE = 1, /**< TX: too late, or its time is before that of the last frame */
  /** TX: its time is already taken: by the last frame, or by a part of it (AUDIO). */
  MTL_CAUSE_SAME_TIME = 2,
  MTL_CAUSE_NO_BUFFER = 5, /**< RX, only in frames_lost: you held all frames */
  /** Packets are missing, also only the last ones: lost on all legs, or not sent.
   * AUDIO and ANC: or they came while you held all frames. */
  MTL_CAUSE_PACKET_LOSS = 12,
  /** A codec or converter plugin did not take the frame. RX: only in frames_lost */
  MTL_CAUSE_CODEC = 19,
  /** ANC: data was wrong or did not fit into max_size. Or no packet is missing, but none
   * had the marker of the end: this frame you get also without INCOMPLETE. TX, only in
   * frames_lost: MTL did not take the frame at the release. */
  MTL_CAUSE_UNKNOWN = 31,

  MTL_CAUSE_SLOTS = 32, /**< length of frames_lost, also in later versions */
};

/** MTL does not count this number here. Do not add it up. */
#define MTL_NOT_COUNTED (UINT64_MAX)

struct mtl_leg_status {
  /** RX: packets that arrived and fit the settings, also if they are not used. TX: given
   * to the card. AUDIO and ANC: built. */
  uint64_t pkts;
  uint64_t bytes; /**< of these, from the Ethernet header on */
  /** RX: on this leg. VIDEO and COMPRESSED: a guess, when a frame ends. AUDIO and ANC: by
   * gaps in the packet numbers. TX: MTL_NOT_COUNTED */
  uint64_t pkts_missing;
};

/**
 * What became of the frames. The numbers start at 0 with the session and grow, so keep
 * the last value and subtract. There is no reset. If frames_total is counted:
 *
 *   frames_total = frames_ok + frames_damaged + all frames_lost[] + frames_under_way
 *
 * With no signal, or a wrong address, payload type or SSRC, nothing grows; for AUDIO also
 * with a wrong format. With a wrong size or format of VIDEO no frame gets complete, or a
 * wrong picture counts as complete. Whole video frames that are missing are in no number:
 * compare the media_index of the frames.
 *
 * RX of VIDEO above about 40 Gb/s, for example 8K at 59.94 fps (8K at 50 fps in 4:2:2 10
 * bit is below): only frames_ok, frames_damaged, frames_yours, frames_under_way and the
 * lost ones of CODEC are counted.
 *
 * The limits of each number: doc/debugging/stats_guide.md.
 */
struct mtl_session_status {
  uint32_t frames_yours; /**< acquired, and not released yet */

  /** TX: released after a submit. RX: arrived, or lost for a cause below. AUDIO and ANC:
   * without the frames that came while you held all, see pkts_no_buffer. */
  uint64_t frames_total;
  uint64_t frames_ok;      /**< cause NONE. RX: you acquired them */
  uint64_t frames_damaged; /**< RX: acquired, with another cause */
  /** By enum mtl_cause: frames that were not sent, or that you did not get. */
  uint64_t frames_lost[MTL_CAUSE_SLOTS];
  /** TX: no result yet. RX: you can acquire them, or a codec works on them. */
  uint64_t frames_under_way;

  /** RX: missing on all legs together. ANC: a late packet makes it smaller again. TX:
   * MTL_NOT_COUNTED */
  uint64_t pkts_unrecovered;
  /** RX of AUDIO and ANC: packets that came while you held all frames. All others:
   * MTL_NOT_COUNTED */
  uint64_t pkts_no_buffer;

  uint32_t num_leg;
  struct mtl_leg_status leg[MTL_SESSION_PORT_MAX];
};
/** Does not wait, and MTL does not wait for it.
 * @param size  sizeof(struct mtl_session_status), else -EINVAL */
int mtl_session_get_status(mtl_session_handle session, struct mtl_session_status* status,
                           size_t size);

/** MTL makes it. */
struct mtl_frame {
  /* The content. Before the submit you write into the memory at addr and anc_meta, and
   * set data_size, second_field and anc_meta_num. MTL sends only its own memory: if addr,
   * linesize, anc_meta or buffer_size differ, the submit fails. The planes follow each
   * other without a gap: addr[0] with data_size bytes is the whole picture. */
  void* addr[ST_MAX_PLANES];
  size_t linesize[ST_MAX_PLANES];
  /** Bytes used. TX: ANC starts with 0. The others start with buffer_size, and pixels and
   * audio need all of it. RX: of pixels always all, also if packets are missing. */
  size_t data_size;
  /** Interlaced: it is the second field. TX of VIDEO and COMPRESSED: set it for each
   * frame. The second fields have the odd frame numbers, and a media time must fit. TX of
   * ANC: not used, MTL knows it from the media time, or takes first and second fields in
   * turn. */
  bool second_field;

  /** ANC: the packets of the frame, and their data in addr[0]. TX: up to ST40_MAX_META,
   * and all of them in one network packet, 1432 bytes with their headers. */
  struct st40_meta* anc_meta;
  uint32_t anc_meta_num;

  void* opaque; /**< yours. It stays with the frame, and MTL never changes it */

  /* TX: what became of the frame after its last submit. MTL tells it once, when acquire
   * gives you this same frame again. Else all of these are 0. The frames come back in any
   * order: opaque or index says which one it is. */
  enum mtl_cause cause; /**< RX: NONE: it is complete */
  /**
   * The moment of the content, that of media_index. RX: from the RTP timestamp, if the
   * clocks of both sides differ by less than 6 hours. ANC, and senders that do not count
   * in frames: rounded down to its tick, up to 11 us.
   */
  uint64_t media_time;
  /** The number of the frame, or of its first audio sample, since 1970. RX of ANC: 0, use
   * st_frame_index_follow(). TX: 0 if the cause is CODEC and you gave no time. */
  uint64_t media_index;
  /** TX: how long before the last moment MTL had the frame ready. If it gets small,
   * frames will soon be late. LATE: negative, too late by so much. 0 without a media time
   * and with MTL_DELAY_ANY. */
  int64_t margin_ns;

  /* RX: about this frame. 0 on TX. */
  uint32_t rtp_timestamp;
  uint32_t pkts_arrived; /**< packets that arrived, each counted once. Audio: 0 */
  uint32_t pkts_recv[MTL_SESSION_PORT_MAX]; /**< and on each leg. Audio: 0 */
  const struct st20_rx_tp_meta* timing[MTL_SESSION_PORT_MAX]; /**< TIMING_PARSER */

  size_t buffer_size; /**< bytes that the frame can hold, with the gaps of linesize */
  uint32_t index;     /**< 0 to frame_count - 1, for tables of yours */
};

/**
 * RX: the next received frame. TX: a frame to fill. If another thread waits for the same
 * session, a call can take up to 20 ms longer than its timeout, also with 0.
 *
 * @return
 *   0. -ETIMEDOUT: nothing in time. -EIO: the session has failed, free it. Only TX of
 *   VIDEO and COMPRESSED finds this out.
 */
int mtl_frame_acquire(mtl_session_handle session, struct mtl_frame** frame,
                      uint64_t timeout_ns);

/**
 * Send a frame of this session. Does not wait. MTL gets the frame with your release.
 * Submit and release in the order of the acquires.
 *
 * @param media_time
 *   The moment that the content belongs to. MTL takes the nearest frame number, for AUDIO
 *   the nearest sample. This makes the RTP timestamp, and the frame leaves delay_ns
 *   later. So give a picture, its sound and its captions times from the same clock.
 *   A frame that is too late, or not behind the last one, is not sent, and the next one
 *   is on time. You learn it from cause, when you acquire this frame again.
 *   0: the next free moment. The frame is never late.
 *
 *   Special cases:
 *   - If media_time plus delay_ns is more than about 1 s from now, you get -ERANGE. Wait
 *     and submit it again. This happens if you read a file and have many frames.
 *   - The clock goes back by less than 1 s: frames are LATE until the old time comes
 *     again.
 *   - MTL_DELAY_ANY: a frame is never late, also with an older time. But a receiver can
 *     drop frames whose time is not behind the last one.
 *   - A codec plugin with more than one thread can change the order of the frames.
 * @return
 *   0. -ERANGE: too early, the frame is still yours. -EINVAL: not your frame, or its
 *   content or its time cannot be sent. -ENOTSUP: a frame of another session, or a second
 *   submit. -EIO: `tx` has failed.
 */
int mtl_frame_submit(mtl_session_handle tx, struct mtl_frame* frame, uint64_t media_time);

/** You are done with it. A frame of TX without a submit is not sent.
 * @return 0. -EINVAL: not your frame, for example a second release. */
int mtl_frame_release(struct mtl_frame* frame);

#if defined(__cplusplus)
}
#endif

#endif
