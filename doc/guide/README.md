# Send and Receive with the Session API

After this page you know how a program with MTL looks, and which page to read next.

MTL (Media Transport Library) sends and receives live video, audio and ancillary data over a
network, as the standard SMPTE ST 2110 describes. Your program gives MTL pictures and sound.
MTL makes the network packets and sends each one at the right time.

## Start Here

1. [Your first stream](first_stream.md): send and receive video on your own computer, in about 10 minutes, without a network card.
2. Copy [`tx_video.c`](../../app/sample/session/tx_video.c) or [`rx_video.c`](../../app/sample/session/rx_video.c), and put your own work into the loop.

This is a whole sender, only without the errors. `mtl_session_stop(tx)`, for example in a signal handler, ends the loop:

<!-- code: tests/unit/experimental/mtl_session_loopback_test.cpp -->
```c
mtl_handle mt;
mtl_session_handle tx;
struct mtl_frame* frame;
struct mtl_session_config config =
    mtl_session_config_of(MTL_SESSION_TX, MTL_SESSION_VIDEO);
config.leg[0].ip = "239.168.85.20";
config.video.width = 1920;
config.video.height = 1080;
config.video.fps = mtl_rate_of(50, 1);
mtl_open("kernel:lo", &mt);
mtl_session_create(mt, &config, &tx);
while (mtl_frame_acquire(tx, &frame, MTL_FOREVER) == 0) {
  draw(frame->addr[0], frame->data_size);
  mtl_frame_submit(tx, frame, 0);
  mtl_frame_release(frame);
}
mtl_session_drain(tx, MTL_MS(1500));
mtl_session_free(tx);
mtl_close(mt);
```

Five things to remember:

- **Give each frame back** with `mtl_frame_release()`, exactly once.
- **End it** with stop, join your threads, drain, free: see [The end](threads.md#the-end).
- **Ask if all is well** with `mtl_session_check()`: see [Is all well?](errors.md#is-all-well)
- **Take the time** only from `mtl_ptp_read_time()`: see [Time](time.md).
- **Times are ns**: write `MTL_MS(20)`, not 20.

## Which API?

![New programs call the session API. The old API, pipeline and session-level, will be deprecated. All of them use the same MTL core.](../png/guide/which_api.svg)

| You want to | Use |
| --- | --- |
| Send or receive pictures, sound, or small data such as captions | **The session API**, `mtl_session.h`: this guide |
| Move a program that calls `st20p_*`, `st20_*` or the like | **The session API**: [From the old API](from_old_api.md) |
| Do something that the session API [does not have yet](limits.md#not-there-yet): your own memory, exact send times, parts of a picture | Only for this: [the old API](../old_api/README.md). It will be deprecated in the next release |
| Write no C | [FFmpeg, GStreamer or RxTxApp](recipes.md#without-a-program-of-your-own) with the session API, or [another plugin](../../ecosystem/) |

The session API is **experimental**: calls and structs can change. Build your program again with each release of MTL.
[Limits](limits.md) says what is not there yet, and what was tested.

## The Pages

Read the first three in this order. Then take what you need.

| Page | After it you can |
| --- | --- |
| [Your first stream](first_stream.md) | send and receive video on your own computer, in about 10 minutes |
| [How it works](how_it_works.md) | say who owns a frame at each moment, and when it leaves |
| [Send](sending.md) and [receive](receiving.md) | write both loops yourself |
| [Time](time.md) | keep video, audio and captions in step, and find out why a frame is late |
| [Video](video.md), [compressed video](compressed.md), [audio](audio.md), [ancillary data](anc.md) | fill the memory of a frame the right way |
| [Two network paths](redundancy.md) | survive the loss of a cable or a switch |
| [Errors and numbers](errors.md) | see if all is well, and find out why there is no picture |
| [Threads, many sessions, and the end](threads.md) | stop cleanly, also with Ctrl-C, and serve many streams with one thread |
| [Recipes](recipes.md) | copy a whole program: player, recorder, live source, forwarder, monitor, timing |
| [From the old API](from_old_api.md) | move an old program |
| [Limits](limits.md) | decide if it is enough for you today |

## The Words of This Guide

| Word | Meaning |
| --- | --- |
| Session | One stream in one direction: "send this video", or "receive this audio" |
| Frame | One piece of a stream, in memory: one picture, some ms of sound, or the data that belongs to one picture |
| Port | One connection of a network card, or `kernel:lo`, the network inside your computer |
| VF | A part of a network card that works as a card of its own. It is a port too |
| Leg | One network path of a session. A session has one or two |
| Acquire | Get a frame from MTL |
| Submit | Tell MTL to send a frame, and at which time |
| Release | Give the frame back to MTL |
| Media time | The moment to which a picture or a sound belongs |
| ANC | Ancillary data: captions, time codes and other small data beside the picture |
| Drain | Wait until the last frames have left |
| Session-level API | A part of the [old API](../old_api/README.md): `st20_*` and the like. Not the session API |

The reference is the header itself: [`mtl_session.h`](../../include/experimental/mtl_session.h) for the calls and
[`mtl_time.h`](../../include/experimental/mtl_time.h) for times.

**Next:** [Your first stream](first_stream.md)
