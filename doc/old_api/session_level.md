# Session-Level API

> **Deprecation notice:** the old API will be deprecated in the next release. Use the [session API](../guide/README.md) for new programs. [How to move](../guide/from_old_api.md) an old program.

After this page you know the calls that work below whole frames: callbacks, slices and RTP packets.

It is `st20_*` for video, `st22_*` for compressed video, `st30_*` for audio, and `st40_*` for ancillary data
and fast metadata (ST 2110-41, `ST40_TX_FLAG_FAST_METADATA` and `ST40_RX_FLAG_FAST_METADATA`). It has no conversion of the pixels and no codec. Use it only for what the
session API [does not have yet](../guide/limits.md#not-there-yet): slices, your own RTP packets and fast metadata. The [README](README.md#samples) links samples for slices and RTP packets.

The headers are [st20_api.h](../../include/st20_api.h), [st30_api.h](../../include/st30_api.h) and [st40_api.h](../../include/st40_api.h).

## Frame mode

MTL orchestrates the packet processing from the frame level to L2 network packets and vice versa, with the frame buffer serving as the interface for video context exchange between MTL and the application.

For transmission, the MTL TX session will get the index of the next available frame buffer via the `get_next_frame` callback function. Once transmission of the entire frame to the network is complete, the application will be notified through the `notify_frame_done` callback.
It is crucial for the application to manage the lifecycle of the frame buffers, ensuring that no modifications are made to a frame while it is in the midst of being transmitted. For pipeline TX sessions using external frames, see [External frame](options.md#external-frame) for additional lifecycle requirements.

For reception, the MTL RX session will process packets received from the network. Once a complete frame is assembled, the application will be alerted via the `notify_frame_ready` callback. However, it is important to note that the application must return the frame to MTL using the `st**_rx_put_framebuff` function after video frame processing is complete.

### Slice mode

Slice mode is an enhancement of frame mode that provides applications with more granular control at the slice level, enabling the achievement of ultra-low latency. In transmission, MTL slices use `query_frame_lines_ready` to determine the number of lines available for transmission to the network.
For reception, the application specifies the slice size using the `slice_lines` field in the `struct st20_rx_ops`. MTL will then inform the application via the `notify_slice_ready` callback when all packets of any slice have been received and are ready for the application to process.

## RTP passthrough mode

MTL manages the processing from RTP to L2 packet and vice versa, but it is the responsibility of the application to encapsulate/decapsulate RTP with various upper-layer protocols. This approach is commonly employed to implement support for ST2022-6, given that MTL natively supports only ST2110.

For video (`ST20_TYPE_RTP_LEVEL`, `ST22_TYPE_RTP_LEVEL`) an RTP packet, header and payload, can be up to 1452 bytes (`rtp_pkt_size`), so a standard 1396-byte ST2022-6 packet (12-byte RTP header, 8-byte HBRMT header, 1376-byte payload) fits a 1500-byte MTU without jumbo frames.

MTL still paces an RTP passthrough session. To pick the send time of each frame, set ST20_TX_FLAG_USER_PACING (ST22_TX_FLAG_USER_PACING) and return the first packet of the frame with `st20_tx_put_mbuf_tai()` (`st22_tx_put_mbuf_tai()`), see [User timestamp and pacing](options.md#user-timestamp-and-pacing-of-a-sender).

## Compressed Video

The API is similar to the frame mode of ST 2110-20, with the codestream utilizing the same frame concept. It is the application's responsibility to manage both the codec and the codestream frame buffer lifecycle. The [session API](../guide/compressed.md) does both with less work.

**Next:** [Options of the old API](options.md), or [how a video session works inside](../development/video_session.md)
