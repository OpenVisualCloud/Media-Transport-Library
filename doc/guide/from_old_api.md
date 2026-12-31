# From the Old API

After this page you can move a program of the old API to the session API, and you know what has to wait.

**The old API will be deprecated in the next release.** It is all calls that begin with `st20p_`, `st22p_`, `st30p_`, `st40p_`
(the [pipeline API](../old_api/pipeline.md)), and with `st20_`, `st22_`, `st30_`, `st40_` (the [session-level API](../old_api/session_level.md)).

- Deprecated is not removed. Your program goes on working. No date for a removal is set.
- Write new programs with the session API, and plan to move the old ones.
- The session API is still marked experimental: build your program again with each release of MTL.

Old and new sessions work in one process, on the same `mtl_handle`. So you can move one session at a time. Begin with a receiver.
On the network both are the same: an old sender works with a new receiver, and the other way round. Look only at the
[default numbers](#what-compiles-and-still-behaves-differently).

## First: Do You Need Something That Is Not There?

If a session uses one of these, keep it on the old API for now, and only that session. Know that this API will be deprecated.
What to do instead is in [Limits](limits.md#not-there-yet).

| Old API | In the session API |
| --- | --- |
| `*_FLAG_EXT_FRAME`, `st20p_tx_put_ext_frame()`: frames in your own memory | no |
| `ST20P_RX_FLAG_USE_GPU_DIRECT_FRAMEBUFFERS`, `gpu_context` | no |
| `*_FLAG_EXACT_USER_PACING`: send at exactly this ns | no. MTL takes the nearest frame time |
| `ST20P_RX_FLAG_AUTO_DETECT`: find the size and rate of the stream | no |
| `user_meta`: data of your own beside the picture | no |
| `*_FLAG_ENABLE_VSYNC`: an event for each frame time | no. Calculate the time with `mtl_media_time()` |
| `*_FLAG_USER_P_MAC`, `tx_dst_mac`: give the hardware address yourself | no |
| `*_FLAG_SIMULATE_PKT_LOSS` | no |
| `ST40P_TX_FLAG_SPLIT_ANC_BY_PKT` | no |
| `port.ssrc` | no. MTL chooses it, and a receiver takes all |
| `transport_linesize`, `rtp_timestamp`, `receive_timestamp` | no |
| Slices, `ST20_TYPE_SLICE_LEVEL` | no |
| Your own RTP packets, `*_TYPE_RTP_LEVEL` | no |
| Fast metadata, ST 2110-41 | no |
| `*_FLAG_DISABLE_*`, `*_FORCE_NUMA`, `*_DEDICATE_QUEUE`, `rx_burst_size`, `start_vrx` and other settings of the engine | no. MTL chooses |

## The Loop of the Pipeline API

![get_frame and put_frame become acquire, submit and release.](../png/guide/moving.svg)

```c
/* old */
struct st_frame* frame = st20p_tx_get_frame(old_tx);
if (!frame) continue;
draw(frame->addr[0]);
st20p_tx_put_frame(old_tx, frame);

/* new */
struct mtl_frame* frame;
if (mtl_frame_acquire(tx, &frame, MTL_FOREVER) < 0) break; /* stopped, or failed */
draw(frame->addr[0]);
mtl_frame_submit(tx, frame, 0);
mtl_frame_release(frame);
```

## Calls

`st*p` stands for all four pipelines.

| Old | New |
| --- | --- |
| `st*p_tx_create()`, `st*p_rx_create()` | `mtl_session_create()`. The reason of a failure is in `mtl_last_error()` |
| `st*p_tx_free()`, `st*p_rx_free()` | `mtl_session_stop()`, `mtl_session_drain()`, `mtl_session_free()`: see [The end](threads.md#the-end) |
| `st*p_tx_get_frame()`, `st*p_rx_get_frame()` | `mtl_frame_acquire()` |
| `*_FLAG_BLOCK_GET`, `st*p_*_set_block_timeout()` | the timeout of `mtl_frame_acquire()` |
| `st*p_*_wake_block()` | `mtl_session_stop()`, and `mtl_session_resume()` to go on |
| `st*p_tx_put_frame()` | `mtl_frame_submit()` and `mtl_frame_release()` |
| `st*p_rx_put_frame()` | `mtl_frame_release()` |
| `st*p_*_put_frame_abort()` | `mtl_frame_release()` without a submit |
| `st*p_tx_update_destination()`, `st*p_rx_update_source()` | `mtl_session_update()` |
| `st*p_*_frame_size()` | `frame->buffer_size`, or `buffer_size` of `mtl_session_get_info()` |
| `st*p_*_get_session_stats()` | `mtl_session_check()`: it also says if all is well |
| `st*p_*_reset_session_stats()` | none: keep the old value and subtract |

## Callbacks

There are none. MTL never calls your code.

| Old | New |
| --- | --- |
| `notify_frame_available` | a waiting `mtl_frame_acquire()`, or `wake_fd` |
| `notify_frame_done` | `cause` and `opaque`, when acquire gives you this frame again |
| `notify_frame_late` | `cause` is `MTL_CAUSE_LATE` |
| `notify_event` | [`mtl_session_check()`](errors.md#is-all-well). After a fatal error acquire and submit return `-EIO` |

## Session-Level Calls

`st20_*`, `st22_*`, `st30_*` and `st40_*` with whole frames move in the same way. The callbacks go away, and your thread does the work:

| Old | New |
| --- | --- |
| `st20_tx_create()`, `st20_rx_create()` and the others | `mtl_session_create()` |
| `get_next_frame` | `mtl_frame_acquire()`, fill, `mtl_frame_submit()`, `mtl_frame_release()` |
| `st20_tx_get_framebuffer()` | `frame->addr[]` |
| `notify_frame_ready`, `st20_rx_put_framebuff()` | `mtl_frame_acquire()`, `mtl_frame_release()` |
| `notify_frame_done` | `cause` and `opaque`, when acquire gives you this frame again |
| The table of your own that says which frame is free | not needed: MTL has it |
| Your own conversion of the pixels | set `video.frame_fmt`, and MTL converts |

## Settings

| Old, in the ops | New, in `struct mtl_session_config` |
| --- | --- |
| `port.num_port`, `port.port[i]` | `leg[i].port`. A leg with an `ip` is there, without a number |
| `port.dip_addr[i]`, `port.ip_addr[i]` | `leg[i].ip`, as text |
| `port.mcast_sip_addr[i]` | `leg[i].source_ip` |
| `port.udp_port[i]`, `port.payload_type` | `leg[i].udp_port`, `payload_type` |
| `fps`, an `enum st_fps` | `video.fps = mtl_rate_of(60000, 1001)`. There is no default |
| `fmt`, `sampling`, `ptime` of audio | `audio.fmt`, an `MTL_AUDIO_*`, `audio.sample_rate` in Hz, `audio.packet_samples` |
| `input_fmt`, `output_fmt` | `video.frame_fmt` |
| `transport_fmt`, `transport_pacing`, `transport_packing` | `video.wire_fmt`, `video.pacing`, `video.packing` |
| `codestream_size`, `max_codestream_size` | `codec.codestream_size` |
| `channel`, `framebuff_size` of audio | `audio.channels`, `audio.frame_samples`: **samples of each channel, not bytes** |
| `max_udw_buff_size` | `anc.max_size` |
| `framebuff_cnt` | `frame_count` |
| `*_FLAG_USER_PACING` | the third argument of `mtl_frame_submit()` |
| `*_FLAG_USER_TIMESTAMP` alone: only the RTP timestamp | the same, and `delay_ns = MTL_DELAY_ANY`. MTL rounds the time to a frame, or to an audio sample |
| `*_FLAG_DROP_WHEN_LATE` | always on, if you give a media time |
| `*_FLAG_RECEIVE_INCOMPLETE_FRAME` | `MTL_SESSION_FLAG_INCOMPLETE` |
| `*_FLAG_ENABLE_RTCP`, `rtcp` | `MTL_SESSION_FLAG_RETRANSMIT` |
| `ST20P_RX_FLAG_TIMING_PARSER_META` | `MTL_SESSION_FLAG_TIMING_PARSER` |

## Fields of a Frame

| Old | New |
| --- | --- |
| `timestamp`, `tfmt` of a sender | the third argument of `mtl_frame_submit()`, in ns |
| `timestamp`, `tfmt` of a receiver | `media_time`, always in ns |
| `epoch` | `media_index` |
| `status` | `cause`. 0 is complete, also for `RECONSTRUCTED`: see `leg[i].pkts_missing` of the status |
| `addr` of `st30_frame`, `udw_buff_addr` | `addr[0]` |
| `udw_buffer_fill`, `meta`, `meta_num` | `data_size`, `anc_meta`, `anc_meta_num` |
| `tp[]` | `timing[]` |

## What Compiles and Still Behaves Differently

- **A forgotten release stops the stream.** `put_frame` was the end of your use. A submit is not.
- **A release alone sends nothing.** You also need the submit.
- **Late frames are not sent.** The pipeline sends them late, if you do not set `DROP_WHEN_LATE`. See [Late frames](time.md#late-frames).
- **Your own times that jitter lose frames.** Two times can fall on the same frame number: `SAME_TIME`.
  If this happens, count the frames yourself, and take the time from `mtl_media_time()`.
- **A free does not wait.** What still waits is dropped. Call `mtl_session_drain()` before, if the last frames matter.
- **The formats** are in `st_types.h` now. `mtl_session.h` does not bring in the old headers: for a function of them, such as
  `st_frame_fmt_name()`, include `st_pipeline_api.h` yourself.
- **The default numbers differ.** Set them if the other side expects them:

  | If you give 0 | Old API | Session API |
  | --- | --- | --- |
  | `payload_type` of a sender | 112 video, 111 audio, 113 ANC | 96 |
  | `udp_port` | another one for each session | 20000 |

- **Interlaced video and ANC.** You must set `second_field` for each frame. The pipeline changes it by itself.
- **Damaged ANC frames** come only with `MTL_SESSION_FLAG_INCOMPLETE`. `st40p` gives you all.
- **A free can fail.** It returns `-EBUSY` while you hold a frame. The session is then stopped, but still there.
- **The CPU.** A callback runs on the CPU of MTL. Your thread runs when Linux lets it.

**Next:** [Limits](limits.md)
