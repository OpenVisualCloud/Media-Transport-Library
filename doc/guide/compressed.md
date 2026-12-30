# Compressed Video

After this page you can send compressed video, with your own codec or with a plugin of MTL.

Compressed video is `.media = MTL_SESSION_COMPRESSED`, the standard ST 2110-22. The usual codec is JPEG XS.
It makes a picture several times smaller, and is fast enough for live video.

## Who Has the Codec?

![With the format of a codec, your program compresses. With a format of pixels, a plugin of MTL does it.](../png/guide/compressed.svg)

The field `video.frame_fmt` decides:

| `video.frame_fmt` | A frame is | You need |
| --- | --- | --- |
| `ST_FRAME_FMT_JPEGXS_CODESTREAM`, or that of another codec | one compressed picture | your own codec |
| A format of pixels, for example `ST_FRAME_FMT_YUV422PLANAR10LE` | a picture, as with [video](video.md) | a codec plugin |

## Your Program Has the Codec

The code is from [`compressed.c`](../../app/sample/session/compressed.c). It uses a few bytes in place of a real codec.

<!-- code: app/sample/session/compressed.c -->
```c
struct mtl_session_config config = {
    .size = sizeof(config),
    .dir = MTL_SESSION_RX,
    .media = MTL_SESSION_COMPRESSED,
    .name = "compressed",
    .leg[0] = {.ip = "239.168.85.50", .udp_port = 20000},
    .video = {.width = 1920, .height = 1080, .fps = ST_FPS_P25},
    .codec = {.codec = ST22_CODEC_JPEGXS, .codestream_size = MOST_BYTES},
};
config.video.frame_fmt = ST_FRAME_FMT_JPEGXS_CODESTREAM; /* compressed in memory too */
```

`codestream_size` is the most bytes that one compressed picture can have. You must set it. The memory
of each frame has this size, in `frame->buffer_size`.

**Send.** Compressed pictures have different sizes. Write how many bytes you used into `data_size`:

<!-- code: app/sample/session/compressed.c -->
```c
frame->data_size = encode(frame->addr[0], frame->buffer_size, n);
ret = mtl_frame_submit(tx, frame, 0);
mtl_frame_release(frame);
```

**Receive.** `frame->data_size` is the size of the picture that came.

<!-- code: app/sample/session/compressed.c -->
```c
if (decode(frame->addr[0], frame->data_size, &n))
```

Run it. It sends to itself, so you need only one terminal:

```bash
taskset -c 0,1 ./build/app/CompressedSessionSample
```

```text
100 of 100 frames came back
```

## A Plugin Has the Codec

Set `frame_fmt` to a format of pixels. Then you fill and read pictures as with [video](video.md), and the
plugin does the rest.

| Field of `config.codec` | Meaning |
| --- | --- |
| `codec` | 0: JPEG XS |
| `codestream_size` | sender: the size that the plugin aims at. Smaller is less network, but a worse picture |
| `quality` | sender: 0 prefers speed |
| `threads` | how many threads the plugin uses. 0: it chooses |

A plugin is a library of its own. The [Plugin Guide](../features/plugin.md) tells how to build the one
for JPEG XS, and how MTL finds it. Without a plugin create fails, and the text says
`get encoder fail` or `get decoder fail`.

## Other Devices

ST 2110-22 puts a small header, the *boxes*, before each JPEG XS picture. MTL writes it and takes it
away again. If the other device does not use it, set `codec.no_boxes = true`.

**Next:** [Audio](audio.md)
