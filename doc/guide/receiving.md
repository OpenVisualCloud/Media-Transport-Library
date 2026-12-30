# Receive

After this page you can write a program that receives a stream, and that knows if something is missing.

![The loop of a receiver: acquire, read, release.](../png/guide/loops.svg)

The code is from [`rx_video.c`](../../app/sample/session/rx_video.c) and
[`record_file.c`](../../app/sample/session/record_file.c). Open the port as [a sender does](sending.md#1-open-the-port).

## 1. Describe the Stream

<!-- code: app/sample/session/rx_video.c -->
```c
struct mtl_session_config config = {
    .size = sizeof(config),
    .dir = MTL_SESSION_RX,
    .media = MTL_SESSION_VIDEO,
    .name = "rx_sample",
    .leg[0] = {.ip = "239.168.85.20", .udp_port = 20000},
    .video = {.width = 1920,
              .height = 1080,
              .fps = ST_FPS_P50,
              .frame_fmt = ST_FRAME_FMT_YUV422PLANAR10LE,
              .wire_fmt = ST20_FMT_YUV_422_10BIT},
};
```

You must know what the sender sends: size, frame rate and format. MTL does not find it out for you.
If they differ, you get no frames or wrong ones: see [Errors and numbers](errors.md#no-picture). With a wrong frame rate the
pictures are good, but `media_index` is wrong.

| Field | For a receiver |
| --- | --- |
| `leg[0].ip` | the group, for example 239.168.85.20. Without a group: the address of the sender |
| `leg[0].source_ip` | asks the network for only this sender of the group (IGMPv3). Empty: all senders |
| `payload_type`, `ssrc` | 0: take all packets. Else only those with this number |
| `flags` | see [below](#frames-with-missing-packets) |
| `frame_count` | 3. Take more if your program is sometimes slow, for example when it writes to a disk |

A card that is set up for MTL does not check the sender itself. If the network sends others too, use another group or UDP port, or set
`ssrc`. The switch needs IGMPv3 snooping.

## 2. The Loop

<!-- code: app/sample/session/rx_video.c -->
```c
ret = mtl_frame_acquire(rx, &frame, MTL_MS(1000));
if (ret == -ETIMEDOUT) {
  printf("no frame for a second\n");
  continue;
}
```

Then read the frame, and release it:

<!-- code: app/sample/session/rx_video.c -->
```c
if (frame->cause) {
  damaged++;
} else if (complete++ % 50 == 0) {
  const uint16_t* brightness = frame->addr[0];
  printf("%u complete, %u damaged, brightness %u\n", complete, damaged,
         brightness[0]);
}
mtl_frame_release(frame);
```

If `cause` is not 0, the frame is damaged. You get such frames only [with a flag](#frames-with-missing-packets); ANC has
[one exception](anc.md#receive).

`-ETIMEDOUT` means that nothing came in this time. The sender can be off, and it can come back: just
call again. A wrong setting looks the same. If a video or ANC sender started again and nothing comes, free the session and create it
again: [why](errors.md#at-the-receiver).

![If you hold all frames, the next picture is lost.](../png/guide/no_buffer.svg)

Release each frame soon. While you hold all of them, MTL has no place for the next one.

To show live video with little delay, acquire with a timeout of 0 until `-ETIMEDOUT`, keep only the newest frame, and release
the others at once.

## 3. What Is in a Frame

| Field | Tells |
| --- | --- |
| `addr[]`, `linesize[]`, `data_size` | the content, see the page of your medium |
| `cause` | 0: complete. Else: packets are missing, or data was wrong |
| `media_time` | the moment to which the content belongs. Give it to a sender, or compare it with that of the sound |
| `media_index` | the number of the frame. For audio: that of its first sample. For ANC: 0 |
| `rtp_timestamp` | the time as it was in the packets |
| `pkts_arrived`, `pkts_recv[]` | how many packets came, in all and on each leg. Audio: 0 |
| `second_field` | interlaced video: it is the second field |
| `timing[]` | how exact the sender is, with `MTL_SESSION_FLAG_TIMING_PARSER` |

## 4. Find Missing Pictures

If all packets of a picture are lost, you get no frame, and no counter grows. But the numbers of the
frames have a gap. You see it only when the next one comes. The recorder looks for it:

<!-- code: app/sample/session/record_file.c -->
```c
if (n && frame->media_index != next)
  printf("%" PRId64 " pictures are missing before number %" PRIu64 "\n",
         (int64_t)(frame->media_index - next), n);
next = frame->media_index + 1;
```

## Frames with Missing Packets

Without a flag you get only complete frames, with [one exception](anc.md#receive) for ANC. With `MTL_SESSION_FLAG_INCOMPLETE` you get the others too,
and `cause` is `MTL_CAUSE_PACKET_LOSS`:

<!-- code: app/sample/session/rx_video.c -->
```c
config.flags = MTL_SESSION_FLAG_INCOMPLETE; /* to count the damaged pictures too */
```

| Medium | What is in the holes |
| --- | --- |
| Video | not defined: do not use it as a good picture. `data_size` is that of a whole picture |
| Audio | silence |

Take the flag if a damaged picture is better for you than none, for example on a monitor. Leave it out
if you record.

## Other Flags

| Flag | Effect |
| --- | --- |
| `MTL_SESSION_FLAG_TIMING_PARSER` | measures if the packets come as evenly as ST 2110-21 wants. Only for 640x480, 1280x720, 1920x1080, 3840x2160 and 7680x4320. See the [recipe](recipes.md#measure-the-timing-of-a-sender) |
| `MTL_SESSION_FLAG_RETRANSMIT` | asks the sender for lost packets. Video and compressed video, and both sides must be MTL and set the flag |

## Change the Stream

`mtl_session_update()` goes to another address while the session is open. The new stream must have the
same size and format. Else free the session and create a new one.

**Next:** [Time](time.md)
