# Time

After this page you can keep pictures, sound and ancillary data in step, choose the right delay, and find out why a frame is late.

If you send one stream that needs no other one, submit with the time 0 and skip this page: each frame takes the next free moment.

## The Media Time

Each picture and each sound belongs to a moment. This moment is its **media time**: the time at which
the picture was taken, or should be shown. You give it to `mtl_frame_submit()`:

- MTL writes it into the packets. So a receiver knows which sound belongs to which picture.
- MTL sends the frame at this time, plus the delay of the session.

**Always take the time from `mtl_ptp_read_time(mt)`.** This is the clock of MTL, in ns since 1970. Do not use `time()` or
`CLOCK_REALTIME`, and never add 37 s by hand. It can work on your desk and fail in the studio: see [Which clock?](#which-clock)

## Count Frames, Then Calculate the Time

Frames have numbers too, counted since 1970. Every ST 2110 device counts the same way. So calculate the
time from the number of the frame. Do not add up frame times: at 59.94 frames per second one frame
takes 16.68333... ms, and the error would grow.

[`mtl_time.h`](../../include/experimental/mtl_time.h) does it. `rate` is that of the frames, the fields or the audio samples:

| Function | Gives |
| --- | --- |
| `mtl_index_at(rate, time)` | the number of the first frame that is not before this time |
| `mtl_media_time(rate, index)` | the media time of this frame |
| `mtl_common_start(fps, time)` | the next moment at which a picture and an audio sample begin together |
| `mtl_rate_of(50, 1)` | a rate. `mtl_rate_of(60000, 1001)` is 59.94, and so is `mtl_rate_nearest(59.94)` |

The file player starts 100 ms from now, so it has time to read the first pictures. Then it counts:

<!-- code: app/sample/session/play_file.c -->
```c
uint64_t first = mtl_index_at(fps, mtl_ptp_read_time(mt) + MTL_MS(100));
```

<!-- code: app/sample/session/play_file.c -->
```c
ret = mtl_frame_submit(tx, frame, mtl_media_time(fps, first + n));
```

If a picture is missing, leave out its number, too. Then all others stay at their right time.

**Your camera or sound card gives you a time?** Submit with this time: MTL takes the nearest frame number. It must be of the clock of MTL.
Drivers often use `CLOCK_MONOTONIC`: then read both clocks at one moment, and add the difference to each time.

## The Delay

A picture from a file is ready before its media time. A picture from a camera is not: the camera needs a
whole frame time to take it. So it can only be sent later. Tell MTL how much later with `delay_ns`:

![A picture from a file is sent at its media time. One from a camera is sent two frame times later. The media time stays.](../png/guide/delay.svg)

| Your pictures come from | `delay_ns` | At 25 per second |
| --- | --- | --- |
| A file, or your program makes them | 0 | 0 |
| A camera | two frame times: one until the picture is ready, one for your program | `MTL_MS(80)` |
| A stream that you receive and send on | the delay of its sender, plus one frame time, plus the time of your work | for a camera, and 20 ms of work: `MTL_MS(140)` |
| The same, and you do not know the delay of the sender | `MTL_DELAY_ANY`: as soon as possible, and never too late | |

- The most is 0.5 s. The unit is ns: write `MTL_MS(40)`, not 40.
- **Give the same delay to the video, the sound and the ANC of one programme**, so they leave together.
- The media time stays the same, also with `MTL_DELAY_ANY`. So a receiver can still put picture and sound together.
- With the delay 0, the time of now is already too late.

## In Step: Video, Audio and ANC

There is no call that ties sessions together. It is enough that all times come from one start:

![Four pictures, their ANC data, and audio frames of 10 ms. All of them get times from one common start.](../png/guide/in_step.svg)

The live source takes a moment at which a picture and a sample begin together. From there each stream counts in its own rate:

<!-- code: app/sample/session/live_tx.c -->
```c
uint64_t start = mtl_common_start(streams[VIDEO].info.rate, mtl_ptp_read_time(mt));
int ret = 0;

for (int i = 0; i < STREAMS; i++)
  streams[i].index = mtl_index_at(streams[i].info.rate, start);
```

`mtl_session_get_info()` gives `rate`, and `index_step`: 1, or the samples of one audio frame. So the same line is right for all three:

<!-- code: app/sample/session/live_tx.c -->
```c
ret = mtl_frame_submit(s->tx, frame, mtl_media_time(s->info.rate, index));
```

[Try it](recipes.md#a-live-source-with-sound-and-anc): the receiver measures how far the three are apart.

**At a receiver**, `frame->media_time` is that time again. Two frames belong together if their media times
are nearly the same: it can be up to 11 us less, because the packets count in larger steps.

**To play them together** is the work of your program. MTL gives you each frame when it is complete, and a picture takes longer than a
piece of sound. Keep the frames, or copies, for a fixed short time. Play the sound, and show the picture when the sound with the same `media_time` is played.

## Late Frames

![A picture that is ready 7 ms too late is not sent. The next one is on time.](../png/guide/late.svg)

A frame that comes too late is not sent. So one slow picture cannot make all others late. You learn it
from `cause` when you get this frame again, and from [`mtl_session_check()`](errors.md#is-all-well).

| `cause` | Why | Do |
| --- | --- | --- |
| `MTL_CAUSE_LATE` | It was submitted too late. `margin_ns` is negative: by how much | see below |
| `MTL_CAUSE_LATE`, for all frames | Your times are of another clock, or the clock jumped | take the time from `mtl_ptp_read_time()`, and calculate the frame number again |
| `MTL_CAUSE_SAME_TIME` | Two frames got the same number, for example from a camera that is a little too fast | count the number up, or lock the camera to PTP |

**A longer delay or more frames?**

- Your pictures come at fixed times, as from a camera: a longer `delay_ns` helps, with enough frames for it.
- Your loop waits in acquire, as with a file: a longer delay does not help, because the loop then only starts later. A larger `frame_count` does.

Watch `margin_ns` while all is well. If it goes from 30 ms down to 5 ms, act before the first frame is late.

**Too early** is possible too: more than 0.9 s from now, submit returns `-ERANGE`. Wait and submit the same frame again.

## Which Clock?

For tests on one computer you need nothing. As soon as other devices take part, you need **PTP** (Precision Time Protocol).
It gives all devices of a studio the same time. Two programs of Linux bring it into your computer:

![ptp4l sets the clock of the network card from the PTP clock of the studio. phc2sys sets the clock of Linux from it.](../png/guide/clocks.svg)

The [PTP Guide](../features/ptp.md) has the commands. Start them before your program.

`mtl_open()` uses the clock `CLOCK_TAI` of Linux. With PTP it is 37 s ahead of the clock on your wall. Without PTP it is often
the same. This is why your program must not guess. Check it:

```bash
python3 -c 'import time; print(round(time.clock_gettime(11) - time.clock_gettime(0)))'
```

With PTP it must print 37. With 0 your streams still fit each other, but the other devices see them
37 s off, and `mtl_session_check()` of a receiver says `CLOCK`. ptp4l, phc2sys and chrony can set it, or [set_tai_offset](../../tools/set_tai_offset/README.md).

If the clock jumps while your program runs, frames are late or `-ERANGE`. Calculate the frame number again.
`MTL_DELAY_ANY` hides a wrong clock: MTL does not check the times then.
A receiver goes on, and marks the next frame with `new_start`.

**Next:** the page of your medium: [video](video.md), [compressed video](compressed.md), [audio](audio.md), [ANC](anc.md)
