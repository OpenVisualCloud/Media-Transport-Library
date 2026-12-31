# Recipes

After this page you have run a whole program for your task, and can copy it.

![The sample programs, and the addresses between them.](../png/guide/recipes.svg)

The programs are in [`app/sample/session/`](../../app/sample/session/). Each is one file of about 100 lines.
If you followed [Your first stream](first_stream.md), they are already in `build/app/`. Start the
receiver first, in its own terminal. The text that MTL itself prints is not shown here.

The [sample README](../../app/sample/README.md) lists all of them.

## A File Player and a Recorder

Make a file with 100 pictures. They are grey and get brighter:

```bash
python3 -c 'import sys
for n in range(100): sys.stdout.buffer.write(bytes([64 + n, 0]) * 230400 + bytes([0, 2]) * 230400)' > in.yuv
```

Or take a real video, if you have FFmpeg:

```bash
ffmpeg -i video.mp4 -vf scale=640:360,fps=25 -pix_fmt yuv422p10le -f rawvideo in.yuv
```

Record in one terminal, and play in the other:

```bash
taskset -c 0,1 ./build/app/RecordFileSessionSample out.yuv
```

```bash
taskset -c 2,3 ./build/app/PlayFileSessionSample in.yuv
```

```text
100 pictures played, 0 not sent
```

The recorder stops when no picture comes for a second. Compare the files:

```text
100 pictures recorded
```

```bash
cmp in.yuv out.yuv && echo same
```

```text
same
```

**What to copy:** the player gives each picture its [media time](time.md), so the speed is right without a timer.
The recorder finds pictures that are missing.

## A Live Source with Sound and ANC

Once a second the picture is white, a sound begins, and the ANC data says "flash".

```bash
taskset -c 0,1 ./build/app/LiveRxSessionSample
```

```bash
taskset -c 2,3 ./build/app/LiveTxSessionSample
```

The receiver measures how far the three are apart:

```text
second 28: sound +0 us, text +0 us from the flash
second 29: sound +0 us, text +0 us from the flash
```

**What to copy:** [one start for all streams](time.md#in-step-video-audio-and-anc) in the sender, and
[one thread for all sessions](threads.md#one-thread-or-many) in the receiver. Replace `fill()` by your camera and microphone.

## One Thread for Video and Audio

It receives the video and the sound of `LiveTxSessionSample` in one thread with `poll()`, and says when a problem comes or goes:

```bash
taskset -c 0,1 ./build/app/RxPollSessionSample
```

```text
video: NO_PACKETS: nothing from 239.168.85.40:20000 on port kernel:lo for 1 s: is the sender on, and the address right?
```

Start `LiveTxSessionSample` in the other terminal, and stop it again.

**What to copy:** the function `receive()`. Your own sockets and timers fit into the same `poll()`: see [One thread or many](threads.md#one-thread-or-many).

## A Forwarder

It receives the stream of `TxVideoSessionSample`, draws a white square, and sends it to another address.
To receive the result, change the address in `rx_video.c` to 239.168.85.21, build it again, and run it
with two more CPUs.

```bash
taskset -c 0,1 ./build/app/ForwardSessionSample
```

```bash
taskset -c 2,3 ./build/app/TxVideoSessionSample
```

Stop the sender, then the forwarder:

```text
194 frames sent on, 0 skipped
```

The heart of it:

<!-- code: app/sample/session/forward.c -->
```c
ret = mtl_frame_acquire(tx, &out, 0);
if (ret == 0) {
  memcpy(out->addr[0], in->addr[0], in->data_size);
  draw_square(out);
  ret = mtl_frame_submit(tx, out, in->media_time);
  mtl_frame_release(out);
```

**What to copy:**

- The copy. A session sends only its own frames.
- The old media time goes on, and the delay is `MTL_DELAY_ANY`. So sound and ANC that go another way still fit the picture.
  If you know the delay of the sender, [calculate your own](time.md#the-delay): then all streams also leave together.
- If the output has no free frame, it leaves one picture out. So the input never stops.

## A Monitor

```bash
taskset -c 0,1 ./build/app/MonitorSessionSample
```

Start and stop `TxVideoSessionSample` in the other terminal, and watch:

```text
ok: 50.0 of 50 frames/s, 2.178 Gb/s
NO_PACKETS: nothing from 239.168.85.20:20000 on port kernel:lo for 1 s: is the sender on, and the address right?
```

If frames are bad, it also prints how many for each cause.

**What to copy:** the function `report()`. Read more in [Is all well?](errors.md#is-all-well)

## Measure the Timing of a Sender

ST 2110-21 says how evenly the packets of a video must come: **narrow** is strict, **wide** is less so.

```bash
taskset -c 0,1 ./build/app/TimingSessionSample
```

Start `TxVideoSessionSample` in the other terminal. On `kernel:lo` nearly all frames fail, because Linux does not send at exact times:

```text
narrow 0, wide 0, failed 50: vrx exceed min. The last frame: first packet after 739 us, most packets in a burst 0
```

`vrx` is how full the buffer of a model receiver is. Here the packets come too unevenly for it.

For a real answer you need a network card that is set up for MTL. MTL takes the time when it reads the packet. The time of
the card itself is better: for it start MTL with `mtl_init()` and the flag `MTL_FLAG_ENABLE_HW_TIMESTAMP`.

**What to copy:** the flag `MTL_SESSION_FLAG_TIMING_PARSER`, and `frame->timing[]`:

<!-- code: app/sample/session/timing.c -->
```c
const struct st20_rx_tp_meta* t = frame->timing[0]; /* of leg 0 */
if (!t) return;
if (t->compliant == ST_RX_TP_COMPLIANT_NARROW)
```

## Without a Program of Your Own

These programs use the session API for you:

| Program | Good to know |
| --- | --- |
| [FFmpeg](../../ecosystem/ffmpeg_plugin/README.md#6-the-devices-with-mtl_sessionh): the devices `mtl_session_*` | Put `-isync 0` before the second input, so that picture and sound stay in step. It cannot send or receive interlaced video |
| [GStreamer](../../ecosystem/gstreamer_plugin/README.md): the elements `mtl_session_*` | One program cannot use them together with the older elements `mtl_st*` |
| [RxTxApp](../getting_started/configuration_guide.md) with `--session_api` | A test program with a JSON file. At its end it says OK, or FAILED with the reason |

## Build Your Own Program

`pkg-config` knows where MTL is. In the directory of MTL, with the build of [Your first stream](first_stream.md):

```bash
export PKG_CONFIG_PATH=$(find $PWD/.local_install -name pkgconfig | paste -sd:)
export LD_LIBRARY_PATH=$(find $PWD/.local_install -name x86_64-linux-gnu | paste -sd:)
cc my_program.c -o my_program $(pkg-config --cflags --libs mtl)
```

If MTL is in `/usr/local`, only the last line is needed. The program needs one header:

```c
#include <mtl/experimental/mtl_session.h>
```

**Next:** [Limits](limits.md)
