# The Old API

> **Deprecation notice:** the old API will be deprecated in the next release. Use the [session API](../guide/README.md) for new programs. [How to move](../guide/from_old_api.md) an old program.

After this page you know if you still need the old API, and which part of it.

![New programs call the session API. The old API, pipeline and session-level, will be deprecated. All of them use the same MTL core.](../png/guide/which_api.svg)

Use it only for what the session API [does not have yet](../guide/limits.md#not-there-yet), and for programs that already use it.

| | [Pipeline API](pipeline.md) | [Session-level API](session_level.md) |
| --- | --- | --- |
| You work with | whole frames: get, fill or read, put | frames with callbacks, slices, or RTP packets |
| Names | `st20p_*`, `st22p_*`, `st30p_*`, `st40p_*` | `st20_*`, `st22_*`, `st30_*`, `st40_*` |
| MTL converts pixels | yes | no |
| Codec plugins | yes | no |
| Threads | your own thread | the callbacks run in the thread of MTL, and must be short |
| Only here | your own memory, exact send times, finding the format of a stream | parts of a picture, your own packets, fast metadata |

[Options](options.md) explains what both have: two network paths, interlaced video, your own memory, the send time and more.

## Samples

The tree has no samples of the old API any more. Release v26.09 has them. These show what the session API does not have yet:

| Function | Sample in v26.09 |
| --- | --- |
| Your own memory for frames | [sender](https://github.com/OpenVisualCloud/Media-Transport-Library/blob/v26.09/app/sample/ext_frame/tx_st20_pipeline_ext_frame_sample.c), [receiver](https://github.com/OpenVisualCloud/Media-Transport-Library/blob/v26.09/app/sample/ext_frame/rx_st20_pipeline_dyn_ext_frame_sample.c) |
| Frames in the memory of a GPU, [only to receive](../features/gpu.md) | [receiver](https://github.com/OpenVisualCloud/Media-Transport-Library/blob/v26.09/app/sample/gpu_direct/rx_st20_pipeline_gpu_direct.c), [with header split](https://github.com/OpenVisualCloud/Media-Transport-Library/blob/v26.09/app/sample/ext_frame/rx_st20p_hdr_split_gpu_direct.c) |
| Slices: a part of a picture | [sender](https://github.com/OpenVisualCloud/Media-Transport-Library/blob/v26.09/app/sample/low_level/tx_slice_video_sample.c), [receiver](https://github.com/OpenVisualCloud/Media-Transport-Library/blob/v26.09/app/sample/low_level/rx_slice_video_sample.c) |
| Your own RTP packets | [sender](https://github.com/OpenVisualCloud/Media-Transport-Library/blob/v26.09/app/sample/low_level/tx_rtp_video_sample.c), [receiver](https://github.com/OpenVisualCloud/Media-Transport-Library/blob/v26.09/app/sample/low_level/rx_rtp_video_sample.c) |
| Find the format of a stream | [receiver](https://github.com/OpenVisualCloud/Media-Transport-Library/blob/v26.09/app/sample/rx_st20p_auto_detect_sample.c) |
| Split a 4K picture into four, without a copy | [forwarder](https://github.com/OpenVisualCloud/Media-Transport-Library/blob/v26.09/app/sample/fwd/rx_st20p_tx_st20p_split_fwd.c) |
| Merge four pictures into one | [forwarder](https://github.com/OpenVisualCloud/Media-Transport-Library/blob/v26.09/app/sample/fwd/rx_st20p_tx_st20p_merge_fwd.c) |

**Next:** [Move to the session API](../guide/from_old_api.md)
