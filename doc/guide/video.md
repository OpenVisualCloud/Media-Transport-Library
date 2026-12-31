# Video

After this page you can choose the formats of a video session, and write a picture into a frame the right way.

Video is `MTL_SESSION_VIDEO`, the standard ST 2110-20. The pictures are not compressed.

## The Fields

| Field of `config.video` | Default | Values |
| --- | --- | --- |
| `width`, `height` | none | up to 32767. The size of the whole picture, also if it is interlaced |
| `fps` | none | `mtl_rate_of(50, 1)`. Also 24, 25, 30, 60, 100 and 120 over 1. 59.94 is `mtl_rate_of(60000, 1001)`, and 24000, 30000 and 120000 over 1001 work too |
| `interlaced` | false | see [below](#interlaced) |
| `frame_fmt` | `ST_FRAME_FMT_YUV422PLANAR10LE` | how the picture is in memory |
| `wire_fmt` | `ST20_FMT_YUV_422_10BIT` | how it is on the network. The other side must have the same |
| `pacing` | narrow | sender: `ST21_PACING_NARROW` or `ST21_PACING_WIDE`, how evenly the packets leave |
| `packing` | BPM | sender: how the lines are cut into packets. Leave it at 0: MTL takes what fits, for `V210` on the network GPM |

## Two Formats: in Memory and on the Network

You can have the picture in memory as your program likes it. If `frame_fmt` and `wire_fmt` differ,
MTL converts it, and this costs time of the CPU. Your own thread does it: in acquire at a receiver, in release at a sender. If they are the same, MTL sends the memory as it is.

### 4:2:2, the Usual Format

| `frame_fmt` (`ST_FRAME_FMT_...`) | What it is | No conversion with `wire_fmt` (`ST20_FMT_...`) | Converted by MTL | Bytes, 1080p |
| --- | --- | --- | --- | --- |
| `YUV422PLANAR10LE`, the default | 3 planes, 16 bit for each value. FFmpeg: `yuv422p10le` | | both ways: `YUV_422_10BIT` | 8294400 |
| `YUV422RFC4175PG2BE10` | as in the packets: 2 pixels in 5 bytes | `YUV_422_10BIT` | | 5184000 |
| `V210` | 6 pixels in 16 bytes, used by capture cards | `V210`: not in the standard | both ways: `YUV_422_10BIT` | 5529600 |
| `Y210` | one plane, 16 bit for each value | | both ways: `YUV_422_10BIT` | 8294400 |
| `YUV422PLANAR16LE` | 3 planes, the 10 bits are the high ones | | both ways: `YUV_422_10BIT` | 8294400 |
| `UYVY` | one plane, 8 bit | `YUV_422_8BIT` | **only a receiver**: `YUV_422_10BIT` | 4147200 |
| `YUV422PLANAR8` | 3 planes, 8 bit | | **only a receiver**: `YUV_422_10BIT` | 4147200 |
| `YUV420PLANAR8` | 3 planes, 8 bit, 4:2:0 | | **only a receiver**: `YUV_422_10BIT` | 3110400 |
| `YUV422PLANAR12LE` | 3 planes, 12 bit in 16 | | both ways: `YUV_422_12BIT` | 8294400 |
| `YUV422RFC4175PG2BE12` | as in the packets | `YUV_422_12BIT` | | 6220800 |

**A sender converts fewer formats than a receiver.** If your pictures are `UYVY`, set `wire_fmt` to `ST20_FMT_YUV_422_8BIT` if the
receiver can take it. Else convert them to one of the others yourself.

### 4:4:4 and RGB

| `frame_fmt` | What it is | `wire_fmt` | Converted |
| --- | --- | --- | --- |
| `YUV444PLANAR10LE`, `YUV444PLANAR12LE` | 3 planes, 16 bit for each value | `YUV_444_10BIT`, `YUV_444_12BIT` | yes |
| `YUV444RFC4175PG4BE10`, `YUV444RFC4175PG2BE12` | as in the packets | the same | no |
| `GBRPLANAR10LE`, `GBRPLANAR12LE` | 3 planes: green, blue, red | `RGB_10BIT`, `RGB_12BIT` | yes |
| `RGBRFC4175PG4BE10`, `RGBRFC4175PG2BE12` | as in the packets | the same | no |
| `RGB8` | 3 bytes for each pixel | `RGB_8BIT` | no |

### Your Own Order of Bytes

`YUV420CUSTOM8` with `YUV_420_8BIT`, and `YUV422CUSTOM8` with `YUV_422_8BIT`, send your bytes without a
change. Use them if both sides are yours, for example for NV12.

**RGB of a screen:** `ST_FRAME_FMT_BGRA` and `ST_FRAME_FMT_ARGB` need a converter plugin. Without one, convert to 4:2:2 yourself.

For a pair that MTL cannot convert, create returns `-ENOTSUP`, and the text lists the formats that fit:

```text
video.frame_fmt is UYVY: with video.wire_fmt ST20_FMT_YUV_422_10BIT a sender has YUV422PLANAR10LE, V210, Y210, YUV422RFC4175PG2BE10, YUV422PLANAR16LE
```

## The Memory

![A planar format has three blocks, one for each of Y, U and V. A packed format has one block.](../png/guide/planes.svg)

`addr[i]` is the start of plane `i`, `linesize[i]` the number of bytes from one line to the next, and `lines[i]` the number of its lines.
The lines of the U and V planes are shorter: half of `linesize[0]` with 4:2:2 and 4:2:0. With 4:2:0 they also
have half as many lines. For example `YUV420PLANAR8` with a width of 1920: 1920, 960 and 960.

The planes follow each other without a gap. So the whole picture is one block at `addr[0]`, of
`data_size` bytes. A file of raw pictures goes straight into it:

<!-- code: app/sample/session/play_file.c -->
```c
if (fread(frame->addr[0], 1, frame->data_size, file) != frame->data_size) {
```

To write a pixel, use `linesize`:

<!-- code: app/sample/session/forward.c -->
```c
for (int y = 100; y < 200; y++) {
  uint16_t* line = (uint16_t*)((char*)frame->addr[0] + y * frame->linesize[0]);
  for (int x = 100; x < 200; x++) line[x] = 940;
}
```

`st_frame_size(frame_fmt, width, height, interlaced)` gives the bytes of a picture without a session. It is in `st_pipeline_api.h`.

With 10 bit, black is 64 and white is 940. The colors are 512 where there is no color.
A picture that is all 0 is green, not black.

## The Width

Pixels come in groups, and a group cannot be cut. If the width does not fit, the text of
`mtl_last_error()` says the right number.

| Format | The width is a multiple of |
| --- | --- |
| 4:2:2 | 2 |
| `V210` | 6. So 1280 is not possible |
| 4:2:0 | 4 |
| 4:4:4 and RGB, 10 bit | 4 |
| 4:4:4 and RGB, 12 bit | 2 |

## Interlaced

An interlaced picture has two halves, the **fields**. One has the even lines, the other the odd ones.
A frame of MTL is then one field:

![An interlaced picture is two frames of MTL, each with half of the lines.](../png/guide/fields.svg)

| Setting | For 1080i with 50 fields per second |
| --- | --- |
| `interlaced` | `true` |
| `height` | 1080, the whole picture |
| `fps` | `mtl_rate_of(50, 1)`: the **fields**, not 25/1 |
| lines in a frame | 540 |

A sender must say for each frame which field it is. With a media time, the fields with odd numbers
are the second ones:

```c
frame->second_field = index % 2;
mtl_frame_submit(tx, frame, mtl_media_time(fps, index));
```

With the media time 0 set it to false, true, false and so on. If it is always the same, the stream runs at half the rate. With a
media time, a wrong field is refused at the submit.

**Next:** [Audio](audio.md), or [Two network paths](redundancy.md)
