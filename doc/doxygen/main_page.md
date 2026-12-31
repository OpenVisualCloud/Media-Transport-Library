# Media Transport Library: the API

The Media Transport Library (MTL) sends and receives live video, audio and ancillary data over IP networks,
as the standards SMPTE ST 2110 and ST 2022-7 describe. These pages explain each function and each struct of its headers.

| Header | What is in it |
| --- | --- |
| `experimental/mtl_session.h` | **Session API, for new programs.** Still marked experimental. Send and receive all media with the same calls |
| `experimental/mtl_time.h` | Frame numbers, sample numbers and times |
| `mtl_api.h` | Start and stop MTL, ports, memory, time |
| `st_pipeline_api.h` | Old API: video, compressed video. Also the plugins, which the session API uses too |
| `st30_pipeline_api.h`, `st40_pipeline_api.h` | Old API: audio, ancillary data |
| `st20_api.h`, `st30_api.h`, `st40_api.h` | Old API: callbacks, slices, RTP packets |
| `st_types.h` | The formats and structs that all of them share |
| `st_convert_api.h` | Pixel formats |

To learn how to use them, read the guides:
[session API](https://openvisualcloud.github.io/Media-Transport-Library/doc/guide/README.html).

The old API will be deprecated in the next release. Use the session API for new programs, and
[move](https://openvisualcloud.github.io/Media-Transport-Library/doc/guide/from_old_api.html) old ones.

## Standards

| Standard | About |
| --- | --- |
| ST 2110-10 | Times and clocks |
| ST 2110-20 | Video without compression |
| ST 2110-21 | When the packets of a video leave |
| ST 2110-22 | Compressed video |
| ST 2110-30, ST 2110-31 | Audio |
| ST 2110-40 | Ancillary data |
| ST 2110-41 | Fast metadata |
| ST 2022-7 | The same stream on two network paths |
