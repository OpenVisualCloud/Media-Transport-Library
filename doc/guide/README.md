# Send and Receive with the Session API

After this page you know if the session API is right for you, and which page to read next.

MTL (Media Transport Library) sends and receives live video, audio and ancillary data over a
network, as the standard SMPTE ST 2110 describes. Your program gives MTL pictures and sound.
MTL makes the network packets and sends each one at the right time.

![New programs call the session API. The old API, pipeline and session-level, will be deprecated. All of them use the same MTL core.](../png/guide/which_api.svg)

## Which API?

| You want to | Use |
| --- | --- |
| Send or receive pictures, sound, or small data such as captions | **The session API**, `mtl_session.h`: this guide |
| Move a program that calls `st20p_*`, `st20_*` or the like | **The session API**: [From the old API](from_old_api.md) |
| Do something that the session API [does not have yet](limits.md#not-there-yet): your own memory, exact send times, slices, your own packets, fast metadata | Only for this: [the old API](../old_api/README.md). It will be deprecated in the next release |
| Use FFmpeg, GStreamer or OBS, and write no C | [The plugins](../../ecosystem/) |

Both work in one process at the same time. So one session can use the old API, and all others the new one.

## It Is Experimental

This means:

- Calls and structs can change in each release of MTL. Build your program again with each release.
- Some functions of the old API are not there yet. [Limits](limits.md) has the list.
- Most tests run on one computer without a network card. [Limits](limits.md) says what was tested.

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
| [Errors and numbers](errors.md) | find out why there is no picture |
| [Threads, many sessions, and the end](threads.md) | serve many streams with one thread, and stop without a loss |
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
| Session-level API | A part of the [old API](../old_api/README.md): `st20_*` and the like. Not the session API |

The reference is the header itself: [`mtl_session.h`](../../include/experimental/mtl_session.h) for the calls and
[`mtl_time.h`](../../include/experimental/mtl_time.h) for times.

**Next:** [Your first stream](first_stream.md)
