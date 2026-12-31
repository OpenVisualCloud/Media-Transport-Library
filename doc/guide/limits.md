# Limits

After this page you know what the session API cannot do today, and what was tested. So you can decide if it is enough for you.

![The session API is the way into MTL for new programs. The old API is beside it.](../png/guide/which_api.svg)

## Experimental

Calls, structs and behavior can change in each release. Build your program again with each release of
MTL.

## Not There Yet

Where the table names the old API, use it only for this, and know that it [will be deprecated](from_old_api.md) in the next release.

| Function | What you can do |
| --- | --- |
| Frames in your own memory, or in the memory of a GPU | copy, or use the [external frames](../features/external_frame.md) of the old API. [GPU](../features/gpu.md): only a receiver |
| Send or read a part of a picture before the rest is there | old API: [slices](../old_api/session_level.md#slice-mode) |
| Your own RTP packets, for example ST 2022-6 | old API: [RTP passthrough](../old_api/session_level.md#rtp-passthrough-mode) |
| More ANC data in a frame than one packet of 1432 bytes holds | the flag `ST40P_TX_FLAG_SPLIT_ANC_BY_PKT` of the old API |
| Send at any exact ns, and not at a frame time | the flag `ST20P_TX_FLAG_EXACT_USER_PACING` of the old API |
| Linear pacing, `ST21_PACING_LINEAR` | narrow pacing. Create returns `-ENOTSUP` |
| Find the format of a stream by itself | get it from the SDP file of the sender, or use the flag `ST20P_RX_FLAG_AUTO_DETECT` of the old API |
| Read or write an SDP file, NMOS | your program does it. Copy the values into the config. Colorimetry, HDR and PsF have no field: they stand only in the SDP file |
| Data of your own beside the picture, `user_meta` | send it as [ANC](anc.md) |
| An event for each frame time | calculate the time with `mtl_media_time()` |
| Give the hardware address of the receiver yourself | MTL asks the network for it. Or old API: `*_FLAG_USER_P_MAC` |
| Choose the number that marks a sender in its packets (SSRC), or receive only one of them | MTL chooses it, and a receiver takes all. Use another address or UDP port for each stream |
| Lines with a gap between them | the lines follow each other. Copy line by line |
| Interlaced or PsF video with less than 48 fields per second | not possible |
| Simulated packet loss for tests | old API: a receiver has it |
| Fast metadata, ST 2110-41 | old API: [session-level calls](../old_api/session_level.md) |
| Sum up the timing of a sender | `frame->timing[]` has the numbers of each frame. Add them up yourself |
| Python and Rust | they use the old API, and go on working |

## Limits of What Is There

| What | Limit |
| --- | --- |
| Frames of a session | video: 2 to 8. Audio and ANC: 2 to 65535 |
| Delay | at most 0.5 s |
| A media time in the future | at most 0.9 s, with the delay |
| ANC packets of a frame | 20, and 1432 bytes with their headers |
| One submit for each acquire | to send a picture twice, copy it into the next frame |
| Conversion | the CPU does it, and only for [these pairs](video.md#two-formats-in-memory-and-on-the-network). A sender has fewer than a receiver |
| A sender | cannot know if anybody receives |
| Wrong size or format at a receiver | MTL does not always see it. You can get wrong pictures that count as complete |
| Above about 40 Gb/s in one video stream | the status does not count the packets: `uncounted` is true |
| Ports | are chosen once. MTL cannot open another one later in the same process |
| Sessions on one port of a card | with `mtl_open()` 15 video sessions in each direction. Audio and ANC receivers count too, and all audio senders together, and all ANC senders together, at least as one. For more: a second port, or `mtl_init()` |
| The same stream in two sessions of a port | not possible. Receive once, and share the frame |
| Windows | not tested with this API. `wake_fd` gives `-ENOTSUP`, and the clock of `mtl_open()` is UTC, not TAI |
| `kernel:` ports | the packets do not leave at exact times. Not for a studio |

## What Was Tested

| Test | Where | State |
| --- | --- | --- |
| All samples and commands of this guide | one computer, `kernel:lo`, without a network card | they ran as shown |
| [Integration tests](../../tests/integration_tests/session_api/README.md): the content, order and time of each frame, all media, each format | `kernel:lo` | part of the test program `KahawaiTest` |
| The same, without 7 tests that lose packets on purpose | Intel E810, E830 and E835 cards, two ports of one computer | all passed. The CI of the project runs them for each change of the library |
| [Acceptance tests](../../tests/acceptance/tests/single/session_api/README.md): long runs, exact packet times | network cards | written, not proven yet |
| Lost packets | `kernel:lo`, with a program that throws packets away | in the integration tests |
| Other cards, PTP of a studio, other makers' devices | | not tested with this API |

The part of MTL that makes and sends the packets is the same for the old API and the session API.

**Next:** [Back to the start of the guide](README.md)
