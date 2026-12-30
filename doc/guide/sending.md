# Send

After this page you can write a program that sends a stream, and you know what each result means.

![The loop of a sender: acquire, fill, submit, release.](../png/guide/loops.svg)

The code is from [`tx_video.c`](../../app/sample/session/tx_video.c). It is a whole program that you can run:
see [Your first stream](first_stream.md).

## 1. Open the Port

<!-- code: app/sample/session/tx_video.c -->
```c
const char* ports = argc > 1 ? argv[1] : "kernel:lo";
mtl_handle mt;
if (mtl_open(ports, &mt) < 0) return fail("open");
```

| Port | What it is |
| --- | --- |
| `kernel:lo` | this computer only, to try things out |
| `kernel:eth0` | any network card, but the packets do not leave at exact times |
| `0000:af:01.0=192.168.85.60/24` | a card that is set up for MTL, and the address that it gets. `=dhcp` asks the network for one |

Two ports have a comma between them. With `NULL` MTL reads the environment variable `MTL_PORTS`.
If the name is wrong, `mtl_last_error()` lists the ports of the computer.

Open once per process. A second `mtl_open()` joins the first one.

## 2. Describe the Stream

<!-- code: app/sample/session/tx_video.c -->
```c
struct mtl_session_config config = {
    .size = sizeof(config),
    .dir = MTL_SESSION_TX,
    .media = MTL_SESSION_VIDEO,
    .name = "tx_sample",
    .leg[0] = {.ip = "239.168.85.20", .udp_port = 20000},
    .video = {.width = 1920,
              .height = 1080,
              .fps = ST_FPS_P50,
              .frame_fmt = ST_FRAME_FMT_YUV422PLANAR10LE,
              .wire_fmt = ST20_FMT_YUV_422_10BIT},
};
```

A field that you do not set is 0, and 0 means the default:

| Field | Default | Good to know |
| --- | --- | --- |
| `size`, `dir`, `media`, `leg[0].ip` | none, you must set them | `size` tells MTL which version of the header you have |
| `leg[0].udp_port` | 20000 | |
| `payload_type` | 96 | a small number in each packet. The receiver often expects a certain one |
| `video.fps` | 59.94 | see [Video](video.md) for all video fields |
| `name` | none | for the log. Up to 31 characters |
| `delay_ns` | 0 | for a camera, see [Time](time.md#file-or-camera-the-delay) |
| `frame_count` | 3 | video: 2 to 8. Audio and ANC: 2 to 65535 |

`ssrc` is a number that marks the sender in each packet. MTL chooses it.

In C++ write `mtl_session_config config = {};`, set the fields one by one, and copy the text with `snprintf()`.

A field that this medium does not use must be 0. So a mistake cannot stay hidden.

## 3. Create the Session

<!-- code: app/sample/session/tx_video.c -->
```c
if (mtl_session_create(mt, &config, &tx) < 0) {
  fail("create");
  mtl_close(mt);
  return 1;
}
```

Every call returns 0, or a negative number if it failed. `mtl_last_error()` then says why, in one
sentence. The function `fail()` of the sample prints it. For example, with a width of 1921:

```text
create: video.width is 1921: with these formats it is a multiple of 2
```

**Group or single receiver.** An address from 224.0.0.0 to 239.255.255.255 is a group: every receiver
that asks for it gets the packets. Any other address is one computer. Then create first asks for the
hardware address of that computer, and waits up to 60 s until it answers. If that computer is
behind a router, a card needs a gateway: open the port with `=dhcp`, or use `mtl_init()` with `gateway`.

## 4. The Loop

<!-- code: app/sample/session/tx_video.c -->
```c
struct mtl_frame* frame;
ret = mtl_frame_acquire(tx, &frame, MTL_MS(100));
if (ret == -ETIMEDOUT) continue; /* all frames wait, for example for a link */
if (ret < 0) {
  fail("acquire");
  break;
}
draw(frame, number);
if (mtl_frame_submit(tx, frame, 0) < 0)
  fail("submit");
else
  number++;
mtl_frame_release(frame); /* now it leaves */
```

**Acquire** waits up to 100 ms for a free frame. All timeouts are in ns: write `MTL_MS(100)`, not 100. This also sets the speed of the loop: when all frames
are filled, it waits until one was sent. You need no timer.

| Acquire returns | Meaning | Do |
| --- | --- | --- |
| 0 | You have a frame | fill it |
| `-ETIMEDOUT` | No frame was free in this time. This is no failure | look if your program shall stop, then try again |
| `-EIO` | The session has failed | free it, and create a new one |

**Fill** the memory at `frame->addr[]`. How it looks depends on the medium: [video](video.md),
[compressed](compressed.md), [audio](audio.md), [ANC](anc.md).

**Submit** never waits.

| Submit returns | Meaning | Do |
| --- | --- | --- |
| 0 | MTL has taken the order | release |
| `-ERANGE` | The time is more than about 1 s from now | wait a little, submit again |
| `-EINVAL` | The content or the time cannot be sent | read `mtl_last_error()`, release |
| `-ENOTSUP` | You submitted it already, or it is a frame of another session | release |
| `-EIO` | The session has failed | release, then free the session |

**Release** gives the frame to MTL. Do not forget it: without it nothing is sent, and after
`frame_count` frames acquire has no more for you. A frame that you release without a submit is not sent.

Submit and release the frames in the order in which you acquired them.

## 5. Look at the Result

With a media time a frame can be too late. The player prints it:

<!-- code: app/sample/session/play_file.c -->
```c
if (frame->cause == MTL_CAUSE_LATE) /* what became of it the last time */
  printf("picture %" PRIu64 " was %.1f ms late\n", frame->media_index - first,
         -frame->margin_ns / 1e6);
```

Do this right after acquire. It tells about the last time that this frame was sent, not about the
picture that you are going to write.

## 6. Change the Address

`mtl_session_update()` changes the addresses and UDP ports while the session goes on. Take the same
`config`, change `leg[]`, and call it. The frame that is under way is lost. All other fields must stay the same.

## 7. Stop

<!-- code: app/sample/session/tx_video.c -->
```c
mtl_session_free(tx, MTL_MS(1000)); /* sends what is queued */
mtl_close(mt);
```

The free waits until the submitted frames are sent. More about a clean end:
[Threads, many sessions, and the end](threads.md#the-end).

**Next:** [Receive](receiving.md)
