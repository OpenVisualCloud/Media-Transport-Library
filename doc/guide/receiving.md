# Receive

After this page you can write a program that receives a stream, and that knows if something is missing.

![The loop of a receiver: acquire, read, release.](../png/guide/loops.svg)

The code is from [`rx_video.c`](../../app/sample/session/rx_video.c) and
[`record_file.c`](../../app/sample/session/record_file.c).

## 1. Describe the Stream

<!-- code: app/sample/session/rx_video.c -->
```c
struct mtl_session_config config =
    mtl_session_config_of(MTL_SESSION_RX, MTL_SESSION_VIDEO);
config.leg[0].ip = "239.168.85.20";
config.video.width = 1920;
config.video.height = 1080;
config.video.fps = mtl_rate_of(50, 1);
```

You must know what the sender sends: size, frame rate and format. MTL does not find it out for you.
If they differ, you get no frames or wrong ones.

| Field | For a receiver |
| --- | --- |
| `leg[0].ip` | the group, for example 239.168.85.20. Without a group: the address of the sender |
| `leg[0].source_ip` | join the group only for this sender (IGMPv3). A card that is set up for MTL does not check it: what the network delivers from others comes too |
| `payload_type` | 0: take all packets. Else only those with this number |
| `flags` | see [below](#flags) |
| `frame_count` | 3. Take more if your program is sometimes slow, for example when it writes to a disk |

[Open the port and create the session](sending.md#2-open-the-port-create-the-session) as for a sender.

## 2. The Loop

<!-- code: app/sample/session/rx_video.c -->
```c
while ((ret = mtl_frame_acquire(rx, &frame, MTL_FOREVER)) == 0) {
  /* your work with frame->addr[0] and its frame->data_size bytes */
  mtl_frame_release(frame);
}
if (ret != -ECANCELED) fprintf(stderr, "%s\n", mtl_last_error());
```

With `MTL_FOREVER` the loop ends only if somebody calls [`mtl_session_stop()`](threads.md#the-end), or if the session fails.
With a time, for example `MTL_MS(100)`, you also get `-ETIMEDOUT`: nothing came. The sender can be off, and come back: just call again.

![If you hold all frames, the next picture is lost.](../png/guide/no_buffer.svg)

**Release each frame soon.** While you hold all of them, MTL has no place for the next one.

To show live video with little delay, acquire with a timeout of 0 until `-ETIMEDOUT`, keep only the newest frame, and release
the others at once.

## 3. Is All Well?

Nothing comes, or a part is missing: the loop does not tell you why. Ask once a second, in another thread or in the same one:

<!-- code: app/sample/session/rx_video.c -->
```c
int problems = mtl_session_check(rx, &status, sizeof(status));
printf("%s%s\n", problems ? "PROBLEM: " : "", status.text);
```

```text
PROBLEM: NO_PACKETS: nothing from 239.168.85.20:20000 on port kernel:lo for 1 s: is the sender on, and the address right?
ok: 50.0 of 50 frames/s, 2.178 Gb/s
```

[Is all well?](errors.md#is-all-well) explains it.

## 4. What Is in a Frame

| Field | Tells |
| --- | --- |
| `addr[]`, `linesize[]`, `lines[]`, `data_size` | the content, see the page of your medium |
| `media_time` | the moment to which the content belongs. Give it to a sender, or compare it with that of the sound |
| `missing_before` | how many frames are missing before this one. For audio: samples. A pause of the sender counts too |
| `new_start` | the first frame, also after an [update](#change-the-stream), or the sender has another clock, as after a restart: `media_time` can have jumped, also back |
| `cause` | 0: complete. Else see [below](#flags) |
| `media_index` | the number of the frame since 1970. For audio: that of its first sample |
| `second_field` | interlaced video and ANC: it is the second field |

## 5. Find Missing Frames

You get no frame for a picture that did not come. The next frame tells how many are missing, whatever the reason was:

<!-- code: app/sample/session/record_file.c -->
```c
if (frame->missing_before)
  printf("%" PRIu64 " pictures are missing before number %" PRIu64 "\n",
         frame->missing_before, n);
```

**The very last ones** have no next frame. Only the status knows about them. So look there at the end:

<!-- code: app/sample/session/record_file.c -->
```c
struct mtl_session_status status;
memset(&status, 0, sizeof(status));
if (mtl_session_check(rx, &status, sizeof(status)) >= 0 && status.frames_bad)
  printf("%" PRIu64 " pictures are missing in all\n", status.frames_bad);
```

A pause of the sender is no loss: it is in `missing_before`, but not in `frames_bad`.

Do not count with `media_index`: a sender without PTP can repeat a number, or leave one out.

## Flags

| `config.flags` | Effect |
| --- | --- |
| `MTL_SESSION_FLAG_INCOMPLETE` | you get damaged frames too. `cause` says what is wrong. Without the flag each frame is complete |
| `MTL_SESSION_FLAG_TIMING_PARSER` | measures if the packets come as evenly as ST 2110-21 wants: see the [recipe](recipes.md#measure-the-timing-of-a-sender) |
| `MTL_SESSION_FLAG_RETRANSMIT` | asks the sender for lost packets. Video and compressed video. Both sides must be MTL and set the flag |

In a damaged picture the holes are not defined. In damaged sound they are silence. Take `INCOMPLETE` if a damaged picture is better
for you than none, for example on a monitor. Leave it out if you record.

## Change the Stream

`mtl_session_update()` goes to another address while the session is open. The new stream must have the
same size and format. Else free the session and create a new one.

Frames of the old address that wait already come first. The first frame of the new one has `new_start`.

**Next:** [Time](time.md)
