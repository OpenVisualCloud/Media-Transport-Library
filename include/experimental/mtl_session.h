/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/**
 * @file mtl_session.h
 *
 * EXPERIMENTAL: calls and structs can change in each release. So build your program
 * again with each release of MTL.
 *
 * A SESSION is one stream in one direction. A FRAME is one piece of it.
 *
 *   send:     acquire(tx) -> fill it -> submit(tx, frame, time) -> release
 *   receive:  acquire(rx) -> read it                            -> release
 *   finish:   stop -> join your threads -> drain -> free
 *   at once:  stop -> join your threads -> free
 *
 * The whole of a sender, but for the errors. app/sample/session/tx_video.c has them,
 * start with a copy of it. mtl_session_stop(tx), for example in a signal handler, ends
 * the loop:
 *
 *   mtl_handle mt;
 *   mtl_session_handle tx;
 *   struct mtl_frame* frame;
 *   struct mtl_session_config config =
 *       mtl_session_config_of(MTL_SESSION_TX, MTL_SESSION_VIDEO);
 *   config.leg[0].ip = "239.168.85.20";
 *   config.video.width = 1920;
 *   config.video.height = 1080;
 *   config.video.fps = mtl_rate_of(50, 1);
 *   mtl_open("kernel:lo", &mt);
 *   mtl_session_create(mt, &config, &tx);
 *   while (mtl_frame_acquire(tx, &frame, MTL_FOREVER) == 0) {
 *     draw(frame->addr[0], frame->data_size);
 *     mtl_frame_submit(tx, frame, 0);
 *     mtl_frame_release(frame);
 *   }
 *   mtl_session_drain(tx, MTL_MS(1500));
 *   mtl_session_free(tx);
 *   mtl_close(mt);
 *
 * 1. Every frame you acquire, you release exactly once, also if a submit failed.
 * 2. Write into a frame only before you submit it. Read it until you release it. Its
 *    memory belongs to MTL, until mtl_session_free().
 * 3. Any thread may call, also many at once, but for one frame only one at a time. MTL
 *    never calls your code.
 * 4. A session that is freed stays invalid: a call with its old handle gives -EINVAL.
 *    NULL is safe in every call, and to stop, drain, free, close or release it is no
 *    error.
 * 5. Times are ns since 1970, of the clock of MTL: take them from mtl_ptp_read_time(),
 *    and calculate with mtl_time.h. Another clock can differ: with PTP this one is TAI,
 *    37 s ahead of UTC. Timeouts are ns: MTL_MS(20). 0 does not wait.
 * 6. After fork() the child cannot use MTL: each call gives -EINVAL. Do not write into
 *    frames there.
 * 7. For settings that mtl_open() does not have, such as DMA engines or the PTP of MTL,
 *    call mtl_init() instead. All calls below take its handle too.
 *
 * Calls return 0, or one of these. mtl_last_error() says it in words.
 *
 *   -EINVAL     The call is wrong: a field, a handle or a frame. Correct the program.
 *   -ENOTSUP    The call is right, but this MTL or this port cannot do it.
 *   -EBUSY      Something is still in use, for example a frame that you hold.
 *   -ETIMEDOUT  It did not happen in time. Nothing is broken, try again.
 *   -ECANCELED  mtl_session_stop() was called.
 *   -ERANGE     The media time is too far ahead. Submit the frame later.
 *   -EIO        It has failed. A session: free it, and create a new one.
 */

#ifndef _MTL_SESSION_H_
#define _MTL_SESSION_H_

#include <errno.h>
#include <string.h>

#include "../st_types.h"
#include "mtl_time.h"

#if defined(__cplusplus)
extern "C" {
#endif

/** A timeout: wait until something happens. */
#define MTL_FOREVER (UINT64_MAX)

/* ---- Start ----------------------------------------------------------------------- */

/**
 * Open the network ports and start MTL. Every part of a process may call it: the first
 * call starts MTL, later ones join, if they name some or all of its ports. Each needs one
 * mtl_close(). The log has only warnings and errors, see mtl_set_log_level().
 *
 * @param ports
 *   One or more, with commas between them:
 *   "kernel:lo"                      this computer only, to try things out
 *   "kernel:eth0"                    any network card, but the packet timing is poor
 *   "0000:af:01.0=192.168.85.60/24"  a card that is set up for MTL, and its address. No
 *                                    "/24": 24. "=dhcp" asks the network for one
 *   NULL: any port will do. The ports of the MTL that runs in this process, else those of
 *   the environment variable MTL_PORTS.
 * @param mt
 *   The handle, also for the calls of mtl_api.h, but not mtl_uninit(). NULL after an
 *   error.
 * @return
 *   0. -EINVAL: no such port, and mtl_last_error() lists those of this computer. -EBUSY:
 *   MTL runs already with other ports, or from mtl_init(). -EIO: it did not start.
 */
int mtl_open(const char* ports, mtl_handle* mt);

/**
 * The end of one mtl_open(). MTL keeps the ports until the process ends.
 *
 * @return 0. -EBUSY: a session is still there, and mtl_last_error() names it.
 */
int mtl_close(mtl_handle mt);

/** Why the last call that did not return 0 in this thread did so, in one sentence: the
 * field, its value, and what is right. A call that returns 0 does not change it. Never
 * NULL. */
const char* mtl_last_error(void);

/* ---- What to send or receive ----------------------------------------------------- */
/* You must set leg[0].ip, and for VIDEO and COMPRESSED width, height and fps, for AUDIO
 * fmt and channels, for ANC of TX fps, for COMPRESSED codestream_size. All other fields
 * can stay 0: that is the default. A field that this media or direction does not use must
 * stay 0.
 */

typedef struct mtl_session_impl* mtl_session_handle;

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
  const char* ip; /**< IPv4. TX: destination. RX: group, or the sender. NULL: there
                       is no such leg, and the rest of it must be 0 */
  const char*
      source_ip;     /**< RX: join the group only for this sender. A DPDK port does not
                          check it: what the network delivers from others comes too */
  const char* port;  /**< a port of mtl_open(). NULL: the first one for leg 0, the
                          second one for leg 1. Each leg needs its own */
  uint16_t udp_port; /**< 0: 20000 */
  uint64_t reserved[2];
};

/**
 * COMPRESSED uses the fields up to frame_fmt.
 *
 * VIDEO, frame_fmt with wire_fmt 0: YUV422PLANAR10LE, YUV422PLANAR16LE, V210, Y210, for
 * RX also UYVY, YUV422PLANAR8, YUV420PLANAR8. To send UYVY: wire_fmt
 * ST20_FMT_YUV_422_8BIT. For others create gives -ENOTSUP, and mtl_last_error() lists
 * what fits.
 */
struct mtl_session_video {
  uint32_t width;      /**< in whole groups of pixels: 4:2:2 even, 4:2:0 a multiple
                            of 4. create tells the step for the others */
  uint32_t height;     /**< of the whole picture, also if interlaced */
  struct mtl_rate fps; /**< 50/1 or 60000/1001. Interlaced: fields */
  bool interlaced;     /**< a frame is one field, and fps counts them: 1080i50 is 50/1 */
  enum st_frame_fmt frame_fmt; /**< in memory. 0: planar 4:2:2, 10 bit. COMPRESSED: the
                                    format of the codec if your program has the codec, and
                                    one of pixels if a codec plugin of MTL does it */
  enum st20_fmt wire_fmt;      /**< on the network. 0: 4:2:2, 10 bit, also if frame_fmt is
                                    another one: then MTL converts */
  enum st21_pacing pacing;     /**< TX: narrow or wide. 0: narrow */
  enum st20_packing packing;   /**< TX. 0: BPM, for V210 on the network GPM */
  uint32_t reserved[4];
};

struct mtl_session_codec {
  enum st22_codec codec;          /**< 0: JPEG XS */
  enum st22_quality_mode quality; /**< TX with a codec plugin. 0: speed */
  /** The most bytes of one compressed frame, or field: this is the bit rate. A codec
   * plugin aims at it. You must set it, but for RX with pixels. */
  size_t codestream_size;
  uint32_t threads; /**< with a codec plugin. 0: it chooses */
  bool no_boxes;    /**< JPEG XS without the boxes of ST 2110-22. Both sides must agree */
  uint32_t reserved[2];
};

/** The samples in memory and on the network, big-endian. There is no default: the other
 * side must have the same, most have PCM24. */
enum mtl_audio_fmt {
  MTL_AUDIO_PCM24 = 1, /**< 3 bytes */
  MTL_AUDIO_PCM16 = 2, /**< 2 bytes */
  MTL_AUDIO_AM824 = 3, /**< 4 bytes, ST 2110-31 */
  MTL_AUDIO_PCM8 = 4,  /**< 1 byte */
};

struct mtl_session_audio {
  enum mtl_audio_fmt fmt;
  uint32_t channels;       /**< as many as fit in a packet of 1440 bytes */
  uint32_t sample_rate;    /**< 48000, 96000 or 44100. 0: 48000 */
  uint32_t packet_samples; /**< of each channel. 0: 1 ms. 125 us: 6, with 96 kHz 12 */
  uint32_t frame_samples;  /**< of each channel, whole packets. 0: about 10 ms */
  uint32_t reserved[3];
};

struct mtl_session_anc {
  struct mtl_rate fps; /**< of the video it belongs to, fields if interlaced. RX: only for
                          media_index and missing_before, 0: they stay 0 */
  bool interlaced;     /**< TX. RX: MTL finds it out */
  uint32_t max_size;   /**< bytes of data in one frame, at most 65535. 0: enough */
  uint32_t reserved[4];
};

/** RX: give me frames with lost packets too, see mtl_frame.cause. Audio that is missing
 * is silence. */
#define MTL_SESSION_FLAG_INCOMPLETE (MTL_BIT32(0))
/** RX of VIDEO: measure the packet timing of the sender, see mtl_frame.timing. Only
 * 640x480, 1280x720, 1920x1080, 3840x2160 and 7680x4320. You do not get the first frames.
 */
#define MTL_SESSION_FLAG_TIMING_PARSER (MTL_BIT32(1))
/** VIDEO and COMPRESSED, both sides: the receiver asks for lost packets, and the sender
 * sends them again. Both must be MTL. */
#define MTL_SESSION_FLAG_RETRANSMIT (MTL_BIT32(2))

/** For delay_ns: as soon as possible. The media time makes the RTP timestamp only, and
 * MTL does not check it. */
#define MTL_DELAY_ANY (UINT64_MAX)

/** Start with mtl_session_config_of(). MTL copies all of it, also the text. */
struct mtl_session_config {
  size_t size; /**< of this struct in your program */
  enum mtl_session_dir dir;
  enum mtl_session_media media;
  const char* name;      /**< for messages, up to 31 characters. NULL: "video tx 0" */
  uint32_t flags;        /**< MTL_SESSION_FLAG_* */
  uint32_t payload_type; /**< 0: TX: 96. RX: any */
  struct mtl_session_leg leg[MTL_SESSION_PORT_MAX];

  struct mtl_session_video video;
  struct mtl_session_codec codec;
  struct mtl_session_audio audio;
  struct mtl_session_anc anc;

  uint32_t frame_count; /**< 0: 3. VIDEO and COMPRESSED: 2 to 8. AUDIO and ANC: 2 to
                             65535 */
  /**
   * An eventfd of yours, made with EFD_NONBLOCK, for programs that wait with poll(). MTL
   * adds 1 at the create, when acquire has something new to say, and when a problem of
   * mtl_session_check() comes or goes. Read it first, then acquire with timeout 0 until
   * -ETIMEDOUT. Many sessions can share one, but only one thread may read it. It is
   * above 0, else dup() it. 0: none.
   */
  int wake_fd;
  /**
   * TX: a frame leaves this long after its media time, at most 0.5 s: MTL_MS(40). A
   * file: 0. A camera: two frame times, one until its picture is ready and one for your
   * program. To send on what you receive: the delay of its sender, a frame time, and the
   * time of your work. If you do not know it: MTL_DELAY_ANY. It is rounded up to whole
   * frames, except for AUDIO.
   */
  uint64_t delay_ns;
  uint64_t arp_timeout_ns; /**< TX to a unicast address: how long create and update wait
                                for its receiver to answer. 0: 5 s */
};

static inline struct mtl_session_config mtl_session_config_of(
    enum mtl_session_dir dir, enum mtl_session_media media) {
  struct mtl_session_config config;
  memset(&config, 0, sizeof(config));
  config.size = sizeof(config);
  config.dir = dir;
  config.media = media;
  return config;
}

/* ---- Session --------------------------------------------------------------------- */

/**
 * @param session  NULL after an error.
 * @return
 *   0. -ETIMEDOUT: the receiver at a unicast address does not answer. -EIO: MTL could not
 *   create it, for example because no queue or descriptor is free.
 */
int mtl_session_create(mtl_handle mt, const struct mtl_session_config* config,
                       mtl_session_handle* session);

struct mtl_frame;

/**
 * RX: the next received frame. TX: a frame to fill.
 *
 * @param frame  NULL after an error.
 * @return
 *   0. -ETIMEDOUT: nothing in time. If there is a reason, mtl_last_error() names it, for
 *   example that you hold all frames. -ECANCELED: the session is stopped. -EIO: it has
 *   failed, also if it is stopped.
 */
int mtl_frame_acquire(mtl_session_handle session, struct mtl_frame** frame,
                      uint64_t timeout_ns);

/**
 * Send this frame. Does not wait. MTL gets the frame with your release. Release
 * in the order of the acquires: a frame that you release behind a later one can leave
 * behind it, or be too late.
 *
 * @param media_time
 *   0: the next free moment. Never late, but if you are too slow the frame rate falls.
 *   Else the moment that the content belongs to. MTL takes the nearest frame number, for
 *   AUDIO the nearest sample. This makes the RTP timestamp, and the frame leaves delay_ns
 *   later. With delay_ns 0 the time of now is too late already. A frame that is too late
 *   is not sent: you get 0 here, and mtl_frame.cause tells it.
 * @return
 *   0. -ERANGE: it would leave more than 0.9 s from now. The frame is still yours: submit
 *   it again when it is time. -EINVAL: not your frame, a frame of another session, a
 *   second submit, or its content or its time cannot be sent. -EIO: tx has failed.
 */
int mtl_frame_submit(mtl_session_handle tx, struct mtl_frame* frame, uint64_t media_time);

/** You are done with it. A frame of TX without a submit is not sent.
 * @return 0. -EINVAL: not your frame, for example a second release. */
int mtl_frame_release(struct mtl_frame* frame);

/**
 * From now on each acquire returns -ECANCELED, at once, and all threads that wait in one
 * wake up. wake_fd is written. What you hold, you can still submit and release. This call
 * may be used in a signal handler, as the only one of MTL.
 */
int mtl_session_stop(mtl_session_handle session);

/**
 * TX: wait until no submitted frame is under way: the port has it, or it was dropped, see
 * mtl_session_status.frames_bad. The last video frame, which a card keeps, counts as
 * sent. A frame leaves at its time, so allow 1.5 s. RX: returns 0 at once.
 *
 * @return 0. -ETIMEDOUT: not yet. Call it again, or free. -EIO: the session has failed.
 *   -ECANCELED: another thread frees it. A stop does not end the wait.
 */
int mtl_session_drain(mtl_session_handle session, uint64_t timeout_ns);

/**
 * Stops the session and frees it. Threads that wait in a call get -ECANCELED
 * first. Frames that have not begun to leave are dropped, and the log says how many. A
 * frame that is just leaving has 0.1 s for the rest.
 *
 * @return
 *   0: the session is gone. -EBUSY: you still hold a frame. The session is there, but
 *   stopped: release the frame, and free again.
 */
int mtl_session_free(mtl_session_handle session);

/* ---- Frames ---------------------------------------------------------------------- */

/** What is wrong with a frame. Later versions can have more. */
enum mtl_cause {
  MTL_CAUSE_NONE = 0, /**< RX: complete. TX: the port has taken it */
  MTL_CAUSE_LATE = 1, /**< TX: you were too late, or its time is before the last one */
  MTL_CAUSE_SAME_TIME = 2,   /**< TX: its time is that of the last frame, or in it */
  MTL_CAUSE_OVERLOAD = 3,    /**< TX: you were in time, but MTL was too late */
  MTL_CAUSE_NOT_SENT = 4,    /**< TX: no leg sent all of it: no link, or an error */
  MTL_CAUSE_NO_BUFFER = 5,   /**< RX: you held all frames. You do not get this frame */
  MTL_CAUSE_PACKET_LOSS = 6, /**< RX: packets are missing, on all legs */
  MTL_CAUSE_BAD_DATA = 7,    /**< RX of ANC: wrong, or more than max_size */
  MTL_CAUSE_CODEC = 8,       /**< a codec or converter plugin did not take it */

  MTL_CAUSE_SLOTS = 16, /**< length of frames_by_cause, also in later versions */
};
/** In a few words. Never NULL. */
const char* mtl_cause_text(enum mtl_cause cause);

/** MTL makes it. Later versions can have more fields at the end. */
struct mtl_frame {
  /* The content. TX: write into this memory, and leave the pointers as they are. The
   * planes follow each other without a gap: addr[0] with data_size bytes is the whole
   * picture. */
  void* addr[ST_MAX_PLANES];
  size_t linesize[ST_MAX_PLANES]; /**< bytes from line to line */
  uint32_t lines[ST_MAX_PLANES];  /**< of this frame or field. 0: no such plane */
  size_t buffer_size;             /**< bytes that the frame can hold */
  /** Bytes used. TX: only for a codestream and ANC you set it, the others are always
   * full. */
  size_t data_size;
  /** ANC: the packets of the frame. Their data is in addr[0], in 8 bits. TX: up to
   * ST40_MAX_META, and all of them in one network packet, 1432 bytes with their headers.
   */
  struct st40_meta* anc_meta;
  uint32_t anc_meta_num;
  /** Interlaced: it is the second field. TX: set it for each frame. With a media time it
   * must fit: the second fields have the odd numbers. */
  bool second_field;

  void* opaque; /**< yours. It stays with this memory. NULL at the first acquire */

  /* RX: about this frame. TX: what became of this memory at its last submit. MTL tells it
   * once, when acquire gives it to you again, and in any order. Else 0. */
  enum mtl_cause cause;
  /** The moment of the content. RX: from the RTP timestamp, if the clocks of both sides
   * differ by less than 6 hours. */
  uint64_t media_time;
  /** Its number since 1970, of AUDIO that of the first sample. RX: the nearest one. So a
   * sender without PTP can repeat one or leave one out: count with missing_before. */
  uint64_t media_index;
  /** TX: how long before the last moment the frame was ready. If it gets small, frames
   * will soon be late. LATE: negative. 0 without a media time. */
  int64_t margin_ns;

  /* RX, else 0 */
  /** When MTL had the whole frame, on the clock of mtl_ptp_read_time(): VIDEO and
   * COMPRESSED with the last packet that was missing, AUDIO with the last packet, ANC
   * with the one with the marker. With two legs, as soon as both together had all. With a
   * cause: when MTL gave up waiting, which is later. If a pause cuts an AUDIO frame: when
   * it would have been whole. */
  uint64_t arrival_time;
  /** Frames, for AUDIO samples, that are missing between the last frame and this one, for
   * every cause, also if the sender paused. 0 at a new start. Those behind the very
   * last frame are only in mtl_session_status.frames_bad. With INCOMPLETE a damaged frame
   * can come behind the next one, which counted it. */
  uint64_t missing_before;
  /** The first frame, also after an update, or the clock of the sender is another one, as
   * after its new start: media_time can have jumped, also back. */
  bool new_start;
  uint32_t pkts_missing; /**< of this frame. VIDEO: a guess. COMPRESSED and AUDIO: 0 */
  const struct st20_rx_tp_meta* timing[MTL_SESSION_PORT_MAX]; /**< TIMING_PARSER */
};

/* ---- Is all well? ---------------------------------------------------------------- */

/** What mtl_session_check() can find. Later versions can have more: a bit that you do not
 * know is a problem too, and the text explains it. */
enum mtl_problem {
  /* now */
  MTL_PROBLEM_FAILED = 1 << 0,     /**< calls give -EIO. Free the session */
  MTL_PROBLEM_LINK = 1 << 1,       /**< a port has no link */
  MTL_PROBLEM_NO_PACKETS = 1 << 2, /**< RX: nothing on any leg for 1 s */
  MTL_PROBLEM_ONE_LEG = 1 << 3,    /**< one of two legs has nothing for 1 s. TX: its port
                                        takes no packets */
  MTL_PROBLEM_CLOCK = 1 << 4,      /**< the times are more than 1 s wrong */
  /* since your last look, or in the last second. LOST of RX: not in the first second, as
   * it can begin in the middle of a frame */
  MTL_PROBLEM_LATE = 1 << 5,      /**< your program is too slow, or holds all frames */
  MTL_PROBLEM_OVERLOAD = 1 << 6,  /**< MTL is too slow */
  MTL_PROBLEM_LOST = 1 << 7,      /**< frames were lost or not sent, for another cause.
                                       RX: also if packets come, but no frame for 1 s */
  MTL_PROBLEM_REFUSED = 1 << 8,   /**< RX: packets do not fit the config */
  MTL_PROBLEM_RESTARTED = 1 << 9, /**< RX: the sender began again. TX: MTL replaced a
                                       queue that hung */
};

struct mtl_leg_status {
  bool link_up;
  uint64_t pkts;         /**< TX: that the port took. RX: that fit the config */
  uint64_t bytes;        /**< of these, from the Ethernet header on */
  uint64_t pkts_missing; /**< RX. A guess for VIDEO and COMPRESSED. Two legs of AUDIO or
                              ANC: 0 if this one gets nothing, compare pkts */
  uint64_t pkts_refused; /**< RX: that do not fit the config */
  uint64_t reserved[2];
};

/** Set it to 0 before the first check, then leave it as it is. The numbers begin with the
 * session and only grow. */
struct mtl_session_status {
  uint64_t mtl[2]; /**< used by MTL */
  uint64_t time;   /**< of this check */

  /** frames_total = frames_ok + frames_bad + frames_under_way. TX: submitted. RX: also
   * those of which no packet came, as far as the RTP timestamps and the packet numbers
   * tell. */
  uint64_t frames_total;
  uint64_t frames_ok;  /**< RX: and you acquired it */
  uint64_t frames_bad; /**< RX: you did not get it, or its cause says what is wrong */
  uint64_t frames_by_cause[MTL_CAUSE_SLOTS]; /**< the bad ones */
  uint64_t frames_under_way; /**< TX: a card keeps the last video frame, though sent */
  uint32_t restarts;         /**< see MTL_PROBLEM_RESTARTED */
  uint64_t pkts_lost; /**< RX: on all legs together. A guess for two legs of AUDIO */
  /** RX of VIDEO above about 40 Gb/s: MTL cannot count packets, and of the bad frames
   * only CODEC. These numbers are 0. */
  bool uncounted;

  uint32_t num_leg;
  struct mtl_leg_status leg[MTL_SESSION_PORT_MAX];

  /** One line for people: the first problem, with its leg, its value and what to do, else
   * the rate. It can change in each version, so do not read it with a program. */
  char text[256];
};

/**
 * Look at the session: a monitor each second, or when wake_fd was written. Does not wait,
 * and does not disturb the stream. Any number of threads can watch one session, each with
 * a status of its own: "since your last look" is what differs from the numbers in it. A
 * problem stays for at least 1 s, so with each wake you see it come and go once. A sender
 * cannot know if anybody receives.
 *
 * @param size  sizeof(struct mtl_session_status)
 * @return
 *   0: all is well. > 0: one or more bits of enum mtl_problem.
 */
int mtl_session_check(mtl_session_handle session, struct mtl_session_status* status,
                      size_t size);

/* ---- The rest -------------------------------------------------------------------- */

/** After mtl_session_stop(): acquire works again, and wake_fd is written. RX: first the
 * frames that waited meanwhile. To forget what is queued, free and create. */
int mtl_session_resume(mtl_session_handle session);

/**
 * Change ip, source_ip and udp_port of the legs, while the session runs. The frame that
 * is under way is lost. RX: first come the frames of the old address that wait already.
 * The first one of the new address has new_start. All other fields must be as for create,
 * but the name is ignored. It waits for a receiver as create does, and a stop does not
 * end that, but a free does: set arp_timeout_ns.
 *
 * @return
 *   0. -EINVAL: a field is wrong. -ENOTSUP: another field differs too, and
 *   mtl_last_error() names it. -ETIMEDOUT: the new receiver does not answer. After these
 *   the session goes on as before. -EIO: the session has failed. -ECANCELED: another
 *   thread frees it.
 */
int mtl_session_update(mtl_session_handle session,
                       const struct mtl_session_config* config);

/** What MTL chose for you. */
struct mtl_session_info {
  uint32_t frame_count;
  /** The media time of the n-th frame from the index `first`, for all media:
   * mtl_media_time(rate, first + n * index_step). */
  struct mtl_rate
      rate;            /**< of frames, fields or samples. RX of ANC: that of the config */
  uint32_t index_step; /**< AUDIO: samples in a frame. The others: 1 */
  size_t buffer_size;  /**< of each frame */
  uint64_t delay_ns;   /**< after the rounding */
  struct {
    char port[MTL_PORT_MAX_LEN];
    char ip[16]; /**< of this port: the source address of the packets */
    uint64_t reserved[2];
  } leg[MTL_SESSION_PORT_MAX];
};
/** @param size  sizeof(struct mtl_session_info) */
int mtl_session_get_info(mtl_session_handle session, struct mtl_session_info* info,
                         size_t size);

#if defined(__cplusplus)
}
#endif

#endif
