# Send

After this page you can write a program that sends a stream, and you know what each result means.

![The loop of a sender: acquire, fill, submit, release.](../png/guide/loops.svg)

The code is from [`tx_video.c`](../../app/sample/session/tx_video.c), a whole program of 80 lines. Start your own with a copy of it.

## 1. Describe the Stream

<!-- code: app/sample/session/tx_video.c -->
```c
struct mtl_session_config config =
    mtl_session_config_of(MTL_SESSION_TX, MTL_SESSION_VIDEO);
config.leg[0].ip = "239.168.85.20";
config.video.width = 1920;
config.video.height = 1080;
config.video.fps = mtl_rate_of(50, 1);
```

All other fields are 0, and 0 means the default. These you may want to set:

| Field | Default | Good to know |
| --- | --- | --- |
| `leg[0].udp_port` | 20000 | |
| `payload_type` | 96 | a small number in each packet. The receiver often expects a certain one |
| `video.frame_fmt` | planar 4:2:2, 10 bit | how the picture is in memory: see [Video](video.md) |
| `name` | made by MTL: `video tx 0` | for messages and the log |
| `delay_ns` | 0 | for a camera, or a stream that you send on: see [Time](time.md#the-delay) |
| `frame_count` | 3 | video: 2 to 8. Audio and ANC: 2 to 65535 |

You must set the address, and for [audio](audio.md), [ANC](anc.md) and [compressed video](compressed.md) other fields than for video.
A field that this medium does not use must stay 0. So a mistake cannot stay hidden.

## 2. Open the Port, Create the Session

<!-- code: app/sample/session/tx_video.c -->
```c
int ret = mtl_open(argc > 1 ? argv[1] : "kernel:lo", &mt);
if (ret == 0) ret = mtl_session_create(mt, &config, &tx);
```

| Port | What it is |
| --- | --- |
| `kernel:lo` | this computer only, to try things out |
| `kernel:eth0` | any network card, but the packets do not leave at exact times |
| `0000:af:01.0=192.168.85.60/24` | a card that is set up for MTL, and the address that it gets. `=dhcp` asks the network for one |

Two ports have a comma between them. Name all ports in the first `mtl_open()` of your program: later calls only join it.

Every call returns 0, or a negative number if it failed. `mtl_last_error()` then says why, in one sentence.
For example, with a width of 1921:

```text
video.width is 1921: with these formats it is a multiple of 2
```

**A group or one computer.** An address from 224.0.0.0 to 239.255.255.255 is a group: every receiver that asks for it gets the packets.
Any other address is one computer, and create first asks if it is there:

| Create returns | Meaning | Do |
| --- | --- | --- |
| `-ETIMEDOUT` | It did not answer within 5 s, or `arp_timeout_ns` | try again later |
| `-EINVAL` | No port has a way to this address | correct it. Behind a router a card needs a gateway: open it with `=dhcp`, or use `mtl_init()` |

## 3. The Loop

<!-- code: app/sample/session/tx_video.c -->
```c
for (unsigned int number = 0;; number++) {
  ret = mtl_frame_acquire(tx, &frame, MTL_FOREVER);
  if (ret == -ECANCELED) break; /* Ctrl-C */
  if (ret < 0) return ret;
  if (frame->cause) printf("a frame: %s\n", mtl_cause_text(frame->cause));
  draw(frame, number);
  ret = mtl_frame_submit(tx, frame, 0);
  mtl_frame_release(frame); /* now it leaves */
  if (ret < 0) return ret;
}
```

**Acquire** waits for a free frame. This also sets the speed of the loop: when all frames are filled, it waits until one was sent. You need no timer.
In place of `MTL_FOREVER` you can give a time. All times are in ns, so write `MTL_MS(100)`, not 100.

| Acquire returns | Meaning | Do |
| --- | --- | --- |
| 0 | You have a frame | fill it |
| `-ECANCELED` | Somebody called `mtl_session_stop()` | leave the loop: see [the end](threads.md#the-end) |
| `-ETIMEDOUT` | No frame was free in this time. Nothing is broken | try again. `mtl_last_error()` names the reason, if there is one |
| `-EIO` | The session has failed | free it, and create a new one |

**Look at `cause`** before you fill the frame. It tells what became of this memory [the last time](how_it_works.md#what-became-of-it).

**Fill** the memory at `frame->addr[]`. How it looks depends on the medium: [video](video.md),
[compressed](compressed.md), [audio](audio.md), [ANC](anc.md).

**Submit** says that the frame is full, and when it shall leave. 0 is the next free moment: the frame is never late, but if your program is too slow, the frame rate falls. For other times see [Time](time.md). Submit never waits.

| Submit returns | Meaning | Do |
| --- | --- | --- |
| 0 | MTL has taken the order. If the frame is too late, you learn it from `cause` | release |
| `-ERANGE` | It would leave more than 0.9 s from now | wait a little, then submit the same frame again |
| `-EINVAL` | The content or the time is wrong, or you submitted it already | read `mtl_last_error()`, release |
| `-EIO` | The session has failed | release, then free the session |

**Release** gives the frame to MTL.

> **Do not forget the release.** Without it nothing is sent, and after `frame_count` frames acquire waits forever.
> Release each frame exactly once, also if the submit failed, and in the order of the acquires.

A frame that you release without a submit is not sent.

## 4. The Last Frames

<!-- code: app/sample/session/tx_video.c -->
```c
return mtl_session_drain(tx, MTL_MS(1500)); /* the last frames too */
```

`mtl_session_free()` drops the frames that still wait. So first wait with `mtl_session_drain()`, if the last frames matter:
see [the end](threads.md#the-end).

## Does It Arrive?

A sender cannot know if anybody receives. `mtl_session_check()` tells if the frames leave in time and the cable is in:
see [Is all well?](errors.md#is-all-well)

## Change the Address

`mtl_session_update()` changes the addresses and UDP ports while the session goes on. Take the same
`config`, change `leg[]`, and call it. The frame that is under way is lost. All other fields must stay the same.

**Next:** [Receive](receiving.md)
