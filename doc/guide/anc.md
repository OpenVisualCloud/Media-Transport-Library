# Ancillary Data (ANC)

After this page you can send captions, time codes and other data with your pictures, and find the
picture to which received data belongs.

ANC is `.media = MTL_SESSION_ANC`, the standard ST 2110-40. It carries small packets of data that belong
to a picture. A program that makes SDI from the stream puts them back into the lines beside the picture.

## The Memory

![A frame with two ANC packets: two entries in anc_meta, and their data one after the other in addr[0].](../png/guide/anc.svg)

A frame has all ANC packets of one picture. Each one has an entry in `anc_meta[]` and some bytes at `addr[0]`:

| Field of `anc_meta[i]` | Meaning |
| --- | --- |
| `did`, `sdid` | which kind of data it is. Each kind has two registered numbers. For data of your own take `did` 0x52 to 0x5F |
| `line_number`, `hori_offset` | the place in the SDI picture |
| `udw_offset`, `udw_size` | where its data is in `addr[0]`, and how many bytes. At most 255 |
| `c`, `s`, `stream_num` | for SDI with several links. 0 if you do not know |

Write 8 bits of data into each byte. MTL adds the check bits that SDI needs.

## Send

<!-- code: app/sample/session/live_tx.c -->
```c
const char* text = index % 25 ? "dark" : "flash";
frame->data_size = strlen(text);
memcpy(frame->addr[0], text, frame->data_size);
frame->anc_meta[0] = (struct st40_meta){
    .line_number = 9, .did = 0x52, .sdid = 0x01, .udw_size = frame->data_size};
frame->anc_meta_num = 1;
```

- Set `anc_meta_num` to the number of ANC packets, and `data_size` to the bytes of all of them. Both begin with 0.
- Up to 20 ANC packets fit into a frame. All of them together must fit into one network packet of 1432 bytes.
- A frame without ANC packets is fine: submit it with 0 and 0.
- Give it the media time of its picture, and give the session the same `delay_ns` as the video.

| Field of `config.anc` | For |
| --- | --- |
| `fps` | sender: the frame rate of the video. 0 is 59.94 |
| `interlaced` | sender: the video is interlaced. Then `fps` counts fields, and each field has a frame |
| `max_size` | bytes of data in a frame. 0 is enough for each case |

### A Time Code

A time code (ATC, SMPTE ST 12-2) has `did` 0x60, `sdid` 0x60 and 16 bytes. MTL does not make the code: your program
calculates the 64 bits of SMPTE ST 12-1, and puts 4 of them into the high half of each byte. The low half stays 0 for a linear time code:

```c
for (int i = 0; i < 16; i++) data[i] = ((timecode >> (4 * i)) & 0xF) << 4;
```

## Receive

Go through the list:

```c
for (uint32_t i = 0; i < frame->anc_meta_num; i++) {
  const struct st40_meta* meta = &frame->anc_meta[i];
  const uint8_t* data = (const uint8_t*)frame->addr[0] + meta->udw_offset;
  if (meta->did == 0x61 && meta->sdid == 0x01) show_captions(data, meta->udw_size);
}
```

**Which picture?** An ANC packet does not carry the frame rate, so `media_index` is 0. Calculate it with
the frame rate of the video:

```c
next = st_frame_index_follow(ST_FPS_P25, next, frame->media_time);
/* now next is the media_index of its picture */
```

It gives the right number, although the time in ANC packets is a little rounded.

A frame can have a `cause` also without the flag `INCOMPLETE`: with `MTL_CAUSE_UNKNOWN` no packet is
missing, but the sender did not mark the end of the frame.

**Next:** [Time](time.md#in-step-video-audio-and-anc) shows how ANC stays in step, or go to [Two network paths](redundancy.md)
