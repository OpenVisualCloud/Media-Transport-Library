# GStreamer plugin on the session API

The elements `mtl_session_video_tx`, `mtl_session_video_rx`, `mtl_session_audio_tx`,
`mtl_session_audio_rx`, `mtl_session_anc_tx` and `mtl_session_anc_rx` send and receive ST 2110-20,
-30 and -40. They use only the experimental
[`mtl_session.h`](../../../include/experimental/mtl_session.h). Most properties are those of
[the older elements in the directory above](../README.md): see [From the older
elements](#from-the-older-elements).

## Build

`script/mtl_build_gstreamer_plugin.sh` builds and installs both plugins, see
[Automated Build](../README.md#12-automated-build). To build only this one, after MTL is installed:

```bash
meson setup build_gst_session ecosystem/gstreamer_plugin/session
sudo ninja -C build_gst_session install
```

Then:

```bash
export GST_PLUGIN_PATH=/usr/local/lib/x86_64-linux-gnu/gstreamer-1.0
gst-inspect-1.0 mtl_session_video_tx

gst-launch-1.0 mtl_session_video_rx dev-port=kernel:lo ip=239.168.85.20 rx-width=1280 \
  rx-height=720 ! videoconvert ! autovideosink
gst-launch-1.0 videotestsrc ! video/x-raw,format=v210,width=1280,height=720,framerate=25/1 ! \
  mtl_session_video_tx dev-port=kernel:lo ip=239.168.85.20
```

Both plugins can be installed together, but the elements of only one of them can run in a program:
MTL starts once in a process, and the older elements start it in their own way. The second one to
start gives an error.

## The ports

All these elements of a program share one MTL. It opens the ports of the first element that starts,
and keeps them until the program ends. Later elements can name only these ports. If a program needs
two, set `dev-port` and `dev-port-red` in each element, and choose with `port`. An element without
`dev-port` takes the ports that are open, or those of the environment variable `MTL_PORTS`.

A `kernel:` port has the address of the system: leave out `dev-ip`.

## The video formats

| Format                             | On the network  |
|------------------------------------|-----------------|
| `I422_10LE`, `v210`, `Y210`        | 4:2:2, 10 bit   |
| `Y42B`, `I420`, only the source    | 4:2:2, 10 bit   |
| `UYVY`                             | 4:2:2, 8 bit    |
| `I422_12LE`                        | 4:2:2, 12 bit   |
| `Y444_10LE`, `Y444_12LE`           | 4:4:4           |
| `GBR_10LE`, `GBR_12LE`, `RGB`      | RGB             |

Both sides must have the same format on the network. Put `videoconvert` in front of the sink for
other formats. For the source, `rx-pixel-format` is one of these names.

`v210` with a width that is no multiple of 6, such as 1280, takes more time of the CPU, because
GStreamer converts it and not MTL.

## Is all well?

The elements tell the bus what `mtl_session_check()` finds: a warning when trouble begins, for
example that no packet comes and from which address, and an info when it is over. The pipeline goes
on. `gst-launch-1.0` prints both. If no frame comes for `timeout` seconds, 60 by default, a
source ends with EOS. With `timeout=0` it waits without end.

## When a sink sends

| Setting                   | Time of a frame                                                   |
|---------------------------|-------------------------------------------------------------------|
| default (`sync=false`)    | the next free moment: MTL sets the speed                          |
| `sync=true`               | the running time plus the latency, on the clock of MTL            |
| `use-pts-for-pacing=true` | the PTS plus `pts-pacing-offset`, in ns on the clock of MTL (TAI) |

- `sync=true` keeps video, audio and ANC of a pipeline together. The frames leave two frame times
  later than their media time. A frame that comes too late is not sent.
- `sync` counts from the moment at which the session begins, with the caps. A later change has no
  effect on the times.
- As in all of GStreamer, a pipeline starts to play when each of its sinks has a first buffer. If one
  pipeline sends and receives, or two programs wait for each other, set `async=false` at the video
  and audio sinks of this plugin: else nobody sends the first frame, and one source that gets nothing
  stops all sending. `udpsrc` and `udpsink` do the same.
- The ANC sink does not wait for a first buffer, because captions can come late. For flushing seeks
  with `sync=true` set `async=true` there too. A sink with `async=false` drops frames after such a
  seek, for as long as it played before.
- At EOS a sink waits until its last frame has left. The audio sink fills it with silence. With
  `sync=true` or `use-pts-for-pacing=true` it does this for a gap in the PTS of more than 5 ms too.
- `interleaved` video with `field-order=bottom-field-first` sends the bottom field first.

## What a source gives

- It is live. The PTS is the media time of the frame on the clock of the pipeline, and follows this
  clock if it is faster or slower than that of MTL. So a lost frame is a gap, and the buffer after it
  has the flag DISCONT. ANC needs `rx-fps` for the flag.
- Each buffer has the media time itself too, in ns of TAI: a `GstReferenceTimestampMeta` with the
  caps `timestamp/x-ptp`.
- A sender without PTP drifts. When its frames arrive more than 10 ms earlier or later than at first,
  the PTS begins to follow them, slowly and without a jump. Else it is the exact media time, and it
  goes back to that if the delay was only for a while.
  All sources in the program whose senders have about the same clock follow together, so sound and
  picture stay together. If the clock of the sender has a step of more than 40 ms, the PTS goes on
  without it after 1 s, with the flag DISCONT.
- Two senders without PTP whose clocks are less than 0.1 s apart look like one. When they are more
  than 40 ms from what the common clock says, they part, with one jump of the PTS.
- If the clock of the sender is more than 1 s away, the first frame counts as now.
- The latency is how late the first frame came, and two frame times. A sender that starts again can
  change it.
- Each frame is copied, so you can hold the buffers as long as you like.
- Interlaced video: each buffer has one field, `interlace-mode=alternate`. The video sink takes this
  and `interleaved`, with both fields in a buffer. `rx-fps` counts fields and the caps count frames.
- ANC with missing packets has the flag CORRUPTED. Video and audio frames with missing packets do not
  come.

## CPUs

MTL polls on a CPU of its own. If the process has only two CPUs, the thread of a source often runs
on the same one, and at 1080p packets get lost. Give the process more CPUs, or keep the other
threads away from that CPU.

## From the older elements

| Older element                  | Here                           |
|--------------------------------|--------------------------------|
| `mtl_st20p_tx`, `mtl_st20p_rx` | `mtl_session_video_tx`, `_rx`  |
| `mtl_st30p_tx`, `mtl_st30p_rx` | `mtl_session_audio_tx`, `_rx`  |
| `mtl_st40p_tx`, `mtl_st40p_rx` | `mtl_session_anc_tx`, `_rx`    |

| Older property                                | Here                                         |
|-----------------------------------------------|----------------------------------------------|
| `tx-queues`, `rx-queues`                      | none: MTL opens 15 of each                   |
| `enable-ptp`                                  | none                                         |
| `dma-dev`, `dma-auto`, `enable-dma-offload`   | none                                         |
| `allow-down-ports`                            | none                                         |
| `split-anc-by-pkt`                            | none: a frame of ANC is one packet           |
| `rtp-ring-size`                               | none: `rx-framebuff-cnt` is the only buffer  |
| `rx-framebuff-num`                            | 6 (video) or 16 (audio) by default, for sinks with `sync=true` |
| `rx-disable-auto-detect`                      | none: the packets always tell the scan       |
| test modes of `mtl_st40p_tx` (debug build)    | none                                         |
| `payload-type=0`                              | sink: 112 (video), 111 (audio) or 113 (ANC), source: any |
| `async-session-create`                        | none: a unicast sink waits at most 5 s for its receiver |
| `frame-info-path`                             | none: the flags and the metadata of the buffers |
| none: `async` was always off                  | `async=true` for video and audio, see [When a sink sends](#when-a-sink-sends) |
| `log-level`                                   | 3 (warning) by default                       |
| `retry` of the video source                   | `timeout`, in seconds                        |
| `retry` of the video sink                     | seconds, at least 3                          |
| `timeout` of the ANC source                   | all sources have it, 0 waits without end     |

All other properties have the same name and meaning. More differences:

- The PTS of a source is the running time of its pipeline. The older sources give the media time in
  ns of TAI. So `source ! sink use-pts-for-pacing=true` sends nothing here: each frame is "too late".
  To send a received stream on, use `source ! sink sync=true`. It keeps all distances between the
  frames, and adds the latency of the pipeline and two frame times.

- A frame rate that ST 2110 does not have is an error.
- A buffer without a `GstVideoMeta` has the line padding of GStreamer, for `v210` a multiple of 128
  bytes, also if it has more bytes behind the picture. The older sink takes lines without padding too.
