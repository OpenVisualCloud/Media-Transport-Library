# Time

After this page you can keep pictures, sound and ancillary data in step, choose the right delay for a
file or a camera, and find out why a frame is late.

## The Media Time

Each picture and each sound belongs to a moment. This moment is its **media time**: the time at which
the picture was taken, or should be shown. You give it to `mtl_frame_submit()`:

- MTL writes it into the packets, as the RTP timestamp. So a receiver knows which sound belongs to which picture.
- MTL sends the frame at this time, plus the delay of the session.

All times are nanoseconds since 1970, in one number of 64 bits. If you need no media time, submit with
0: then the frame takes the next free moment.

## Count Frames, Then Calculate the Time

Frames have numbers too, counted since 1970. Every ST 2110 device counts the same way. So calculate a
time from the number of the frame. Do not add up frame times: at 59.94 frames per second one frame
takes 16.68333... ms, and the error would grow.

[`mtl_time.h`](../../include/experimental/mtl_time.h) does it:

| Function | Gives |
| --- | --- |
| `mtl_ptp_read_time(mt)` | the time now, on the clock of MTL |
| `st_frame_index_at(fps, time)` | the number of the first frame that is not before this time |
| `st_frame_media_time(fps, index)` | the media time of this frame |
| `st_sample_index_at(rate, time)`, `st_sample_media_time(rate, index)` | the same for audio samples |
| `st_common_start(fps, time)` | the next moment at which a picture and an audio sample begin together |
| `st_frame_index_follow(fps, expected, time)` | for times that are not exact, as those of a camera: the number of the frame |

The file player uses two of them. It starts 100 ms from now, so it has time to read the first pictures:

<!-- code: app/sample/session/play_file.c -->
```c
uint64_t first = st_frame_index_at(FPS, mtl_ptp_read_time(mt) + MTL_MS(100));
```

<!-- code: app/sample/session/play_file.c -->
```c
ret = mtl_frame_submit(tx, frame, st_frame_media_time(FPS, first + n));
```

If a picture is missing, leave out its number, too. Then all others stay at their right time.

## File or Camera: the Delay

A picture from a file is ready before its media time. A picture from a camera is not: the camera needs a
whole frame time to take it. So it can only be sent later. Tell MTL how much later with `delay_ns`:

![A picture from a file is sent at its media time. One from a camera is sent two frame times later. The media time stays.](../png/guide/delay.svg)

| Source | `delay_ns` |
| --- | --- |
| A file, or a picture that you make | 0 |
| A camera | two frame times: one for the camera, one for your program |
| A camera, and the work on the picture takes long | three frame times or more, and a larger `frame_count` |
| A stream that you send on, with its old media time | `MTL_DELAY_ANY`: as soon as possible, and never too late |

One frame time is enough for a camera only if you submit the picture within about 1 ms.

**The times of a camera driver** are often of `CLOCK_MONOTONIC`. MTL needs its own clock, else each frame is late. Read both clocks at one
moment, and add the difference `mtl_ptp_read_time(mt) - monotonic` to each time. Then take the number from `st_frame_index_follow()`.

**A camera that is not locked to PTP** drifts. MTL does not repeat or drop pictures to correct this. At some time a number is missing, or
comes twice: then the second picture is not sent (`MTL_CAUSE_SAME_TIME`). Lock the camera to avoid it.

The most is 0.5 s. **Give the same delay to the video, the sound and the ANC of one programme**, so they leave together.

## In Step: Video, Audio and ANC

There is no call that ties sessions together. It is enough that all times come from one start:

![Four pictures, their ANC data, and audio frames of 10 ms. All of them get times from one common start.](../png/guide/in_step.svg)

The live source takes a moment at which a picture and a sample begin together:

<!-- code: app/sample/session/live_tx.c -->
```c
uint64_t start = st_common_start(FPS, mtl_ptp_read_time(mt));
uint64_t picture = st_frame_index_at(FPS, start);
uint64_t sample = st_sample_index_at(RATE, start);
```

Then the picture and its ANC data get the same time, and the sound gets the time of its first sample:

<!-- code: app/sample/session/live_tx.c -->
```c
uint64_t time = st_frame_media_time(FPS, picture);
ret = send_frame(tx[VIDEO], VIDEO, picture, time);
if (ret == 0) ret = send_frame(tx[ANC], ANC, picture, time);
/* and the sound up to now */
for (; ret == 0 && st_sample_media_time(RATE, sample) < ready; sample += SAMPLES)
  ret = send_frame(tx[AUDIO], AUDIO, sample, st_sample_media_time(RATE, sample));
```

[Try it](recipes.md#a-live-source-with-sound-and-anc): the receiver measures how far the three are apart.

At a receiver, `frame->media_time` is that time again. Two frames belong together if their media times
are the same. For ANC it can be up to 11 us less, because the packets have only 90000 steps per second.

**To play them together** is the work of your program: MTL gives you each frame when it is complete, and a picture takes longer than a
piece of sound. Keep the frames, or copies, for a fixed short time. Play the sound, and show the picture when the sound with the same `media_time` is played.

## Late Frames

![A picture that is ready 7 ms too late is not sent. The next one is on time.](../png/guide/late.svg)

A frame that comes too late is not sent. So one slow picture cannot make all others late. You learn it
from `cause` when you get this frame again: see [what became of it](how_it_works.md#what-became-of-it).

| `cause` | Why | Do |
| --- | --- | --- |
| `MTL_CAUSE_LATE` | It was submitted too late. `margin_ns` is negative: by how much | see below |
| `MTL_CAUSE_LATE`, for all frames | Your numbers do not fit the clock any more, for example because the clock jumped | calculate the frame number again from `mtl_ptp_read_time()` |
| `MTL_CAUSE_SAME_TIME` | Two frames got the same time | count the frame number up |

**A longer delay or more frames?**

- Your pictures come at fixed times, as from a camera: a longer `delay_ns` helps, with enough frames for it.
- Your loop waits in acquire, as with a file: a longer delay does not help, because the loop then only starts later. A larger `frame_count` does.

Watch `margin_ns` while all is well. If it goes from 30 ms down to 5 ms, act before the first frame is late.

**Too early** is possible too. If the media time plus the delay is more than about 1 s from now,
submit returns `-ERANGE`. Wait and submit the same frame again.

## Which Clock?

For tests on one computer you need no PTP. You need it as soon as other devices or other computers take part.

| You start MTL with | Clock |
| --- | --- |
| `mtl_open()` | `CLOCK_TAI` of Linux |
| `mtl_init()` | your function `ptp_get_time_fn`, or the PTP of MTL, or else UTC |

**TAI** is a clock without leap seconds. ST 2110 uses it. It is 37 s ahead of UTC, the time of your
wall clock.

**PTP** (Precision Time Protocol) gives all devices of a studio the same time. Two programs of Linux
bring this time into your computer:

![ptp4l sets the clock of the network card from the PTP clock of the studio. phc2sys sets the clock of Linux from it.](../png/guide/clocks.svg)

The [PTP Guide](../features/ptp.md) has the commands. Start them before your program.

Check that Linux knows the 37 s:

```bash
python3 -c 'import time; print(round(time.clock_gettime(11) - time.clock_gettime(0)))'
```

It prints 37 if it does, and 0 if not. With 0 your streams still fit each other. But a receiver that follows PTP sees them
37 s off. ptp4l, phc2sys and chrony can set it, or [set_tai_offset](../../tools/set_tai_offset/README.md).

**If the clock jumps** while your program runs, frames are late or `-ERANGE`:

- It jumps forward: calculate the frame number again.
- It goes back by less than 1 s: frames are late until the old time comes again.

**Next:** the page of your medium: [video](video.md), [compressed video](compressed.md), [audio](audio.md), [ANC](anc.md)
