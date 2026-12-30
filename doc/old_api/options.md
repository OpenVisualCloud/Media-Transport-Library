# Options of the Old API

> **Deprecation notice:** the old API will be deprecated in the next release. Use the [session API](../guide/README.md) for new programs. [How to move](../guide/from_old_api.md) an old program.

After this page you know the options that the [pipeline API](pipeline.md) and the [session-level API](session_level.md) share.
`st**` stands for `st20`, `st22`, `st30` and `st40`.

| You want to | Section |
| --- | --- |
| Send on two network paths | [2022-7 redundant support](#2022-7-redundant-support) |
| Send interlaced video | [Interlaced support](#interlaced-support) |
| Get frames with missing packets | [Get incomplete frame](#get-incomplete-frame) |
| Ask for lost packets again | [RTCP re-transmission](#rtcp-re-transmission) |
| Use your own memory | [External frame](#external-frame) |
| Get an event for each frame time | [VSync](#vsync) |
| Say when a frame leaves | [User timestamp and pacing](#user-timestamp-and-pacing-of-a-sender) |
| Convert pixels | [SIMD for color space convert](#simd-for-color-space-convert) |
| Change the address while it runs | [Runtime update](#runtime-update-source-and-destination) |
| Measure the timing of a sender | [RX Timing Parser](#rx-timing-parser) |

## 2022-7 redundant support

All sessions within MTL incorporate redundancy support through a software-based approach. For transmission (TX), MTL replicates packets onto a redundant path once they have been assembled from a frame; these duplicates are then sent to the TX queue of a secondary network device.
For reception (RX), MTL concurrently captures packets from both primary and secondary network devices within the same tasklet, examining the RTP headers to ascertain each packet's position within a frame.
MTL identifies and flags any duplicate packets as redundant. Furthermore, applications can assess the signal quality of each network device by reviewing the `uint32_t pkts_recv[MTL_SESSION_PORT_MAX]` array within the `struct st20_rx_frame_meta` structure.

Enabling redundancy is straightforward with the setup parameters in the `st**_tx_create` and `st**_rx_create` calls. Simply set `uint8_t num_port` to 2 and provide the appropriate configurations for the redundant port and IP.

```c
  ops_tx.port.num_port = 2;
  if (ops_tx.port.num_port > 1) {
    memcpy(ops_tx.port.dip_addr[MTL_SESSION_PORT_R], ctx.tx_dip_addr[MTL_PORT_R],
             MTL_IP_ADDR_LEN);
    snprintf(ops_tx.port.port[MTL_SESSION_PORT_R], MTL_PORT_MAX_LEN, "%s",
               ctx.param.port[MTL_PORT_R]);
    ops_tx.port.udp_port[MTL_SESSION_PORT_R] = ctx.udp_port + i * 2;
  }
```

## Interlaced support

In MTL, each field is treated as an individual frame, with fields being transmitted separately over the network, to avoid the need for new APIs specifically for fields. It is the application’s responsibility to recombine the fields into a full frame.

For instance, with a 1080i50 format, you should use the following session parameters when creating a session: `interlaced: true, width: 1920, height: 1080, fps: ST_FPS_P50`. It is important to note that the height parameter should reflect the full frame height of 1080, not half height, FPS is fields per second.
However, keep in mind that the buffer for each field (or frame) will only contain data for 540 lines.

For transmission (TX), users can specify whether the current field is the first or second by using the `second_field` flag within the `struct st20_tx_frame_meta`. Similarly, for reception (RX), applications can determine the field order with the `second_field` flag present in the `struct st20_rx_frame_meta`.
In the case of pipeline mode, the bool `second_field` within the `struct st_frame` also communicates field information between the application and MTL.

MTL transmits both fields of a frame within a single frame period, as SMPTE ST 2110-21 requires: the first
field starts on the frame grid and the second half a frame later. Because MTL's transmission grid is one field
period wide, a first field goes out on an even slot of that grid and a second field on an odd one, and a field
whose parity does not match the next slot waits for the following one. MTL alternates `second_field` itself, so
this needs no application action; an application that overrides the flag and pins it, or an RTP-level
application that never sets `ST20_SECOND_FIELD`, has every field deferred and transmits at half the configured
rate — a halved `fps` in the session statistics, next to a `second field 0` count, is the symptom.

`ST20_TX_FLAG_USER_PACING` does not change this; the application chooses which field window to transmit in and
MTL still schedules within it. Only `ST20_TX_FLAG_EXACT_USER_PACING` transmits at the supplied instant
verbatim. On the receive side, the timing parser reports a field whose parity does not match its slot.

## Interlaced Ancillary Data

In MTL, similar to st20 video, each field is treated as an individual frame, with fields being transmitted separately over the network, to avoid the need for new APIs specifically for fields.

For instance, with a 1080i50 format, you should use the following session parameters when creating a session: `interlaced: true, fps: ST_FPS_P50`.

For transmission (TX), users can specify whether the current field is the first or second by using the `second_field` flag within the `struct st40_tx_frame_meta`. For reception (RX), the frame-level transport (`ST40_TYPE_FRAME_LEVEL`) and the st40p pipeline report it in `second_field` of the frame meta;
in RTP passthrough mode (`ST40_TYPE_RTP_LEVEL`) it's application's duty to check if it's the first or second by inspecting the F bits in rfc8331 header.

## Get incomplete frame

By default, the RX session will only deliver complete frames, where all packets have been successfully received, to the application. Frames that are incomplete due to missing packets are discarded by MTL. However, in certain scenarios, an application may need to be aware of incomplete frames to apply its own logic for frame processing.
This behavior can be activated by setting the flag `ST**_RX_FLAG_RECEIVE_INCOMPLETE_FRAME` during session creation.

## RTCP re-transmission

In cloud or edge computing environments, where network management can be challenging and packet loss may occur due to complex routing, ensuring reliable data transmission is critical. SMPTE ST 2110 utilizes the SMPTE 2022-7 redundancy standard for enhanced reliability, but this approach demands double the bandwidth, which can be costly.

As an alternative to the bandwidth-intensive 2022-7 standard, MTL supports RTCP-based retransmission for handling occasional packet loss. On the reception (RX) side, MTL monitors for missing packets by inspecting the RTP headers. If packet loss is detected, MTL promptly issues a retransmission request to the transmitter (TX).
The TX side maintains a buffer ring that retains recently transmitted packets. Upon receiving a retransmission request from RX, TX checks this buffer ring to determine if the requested packet is available. If so, the packet is resent, mitigating the packet loss without duplicating the entire transmitted data, thus saving bandwidth.

It's important to be mindful that the RTCP retransmission method used by MTL for packet loss recovery is not a standardized feature within the SMPTE ST 2110 suite. Consequently, this approach may not be compatible with non-MTL implementations.

It can be enabled by `ST**_TX_FLAG_ENABLE_RTCP` and `ST**_RX_FLAG_ENABLE_RTCP`, and the configuration for RTCP can be customized by `ops.rtcp` (`struct st_tx_rtcp_ops` and `struct st_rx_rtcp_ops`).

For more details, please refer to [RTCP doc](../features/rtcp.md).

## External frame

By default, the frame buffer is allocated by MTL using huge page memory, however, some advanced use cases may require managing the frame buffers themselves — especially applications that utilize GPU-based memory for additional video frame processing. MTL offers an external frame mode, allowing applications to supply frame information at runtime for increased flexibility.
MTL TX and RX will interact with the NIC using these user-defined frames directly. It is the application's responsibility to manage the frame lifecycle because MTL only recognizes the frame address.
For st20p TX external frames, an optional two-phase release mode is available via `ST20P_TX_FLAG_EXT_FRAME_MANUAL_RELEASE`.
When enabled, the library notifies the application via the `notify_frame_done` callback, after transmission or, when it converts the frame, after conversion, and keeps the frame slot until it is transmitted and the application has freed its resources and called `st20p_tx_notify_ext_frame_free`, once per frame.
This two-phase release prevents the library from reusing the frame slot while the application still holds references to the external memory. Without this flag, the legacy behavior is preserved and the frame slot is released immediately.
Additionally, it's important to note that if a DPDK-based PMD backend is utilized, the external frame must provide an IOVA address, which can be conveniently obtained using the `mtl_dma_map` API, thanks to IOMMU/VFIO support.

For more comprehensive information and instructions on using these converters, please refer to the [External Frame API Guide](../features/external_frame.md).

## VSync

VSync events can be generated by MTL sessions, leveraging their tasklet-based scheduling which synchronizes with the PTP time source. Some applications may require VSync events to drive their video frame processing logic. This feature can be enabled using the `ST**_TX_FLAG_ENABLE_VSYNC` and `ST**_RX_FLAG_ENABLE_VSYNC` flags.
Consequently, the application will receive notifications through `notify_event` callback, containing `ST_EVENT_VSYNC`, which indicate the commencement of each epoch.

## User Timestamp and Pacing of a Sender

By default, applications simply push frames into MTL TX sessions, where the MTL TX session automatically assigns timestamps and epochs based on timing.

The ST**_TX_FLAG_USER_TIMESTAMP flag allows applications to assign the RTP timestamp for each frame. MTL retrieves the timestamp from st**_tx_frame_meta and calculates RTP timestamp straight from this value.
Transmission time is unchanged.

The ST**_TX_FLAG_USER_PACING flag allows applications to control when each frame is sent. MTL reads a TAI timestamp from st**_tx_frame_meta and holds the frame until that time; only ST10_TIMESTAMP_FMT_TAI is honored, other formats fall back to the default epoch-based pacing.
Video and ancillary sessions round the timestamp to the nearest frame epoch and pace from there; with ST20_TX_FLAG_EXACT_USER_PACING / ST40_TX_FLAG_EXACT_USER_PACING the first packet of the frame leaves exactly at the given time instead.
A video timestamp whose start would be more than 1 s ahead falls back to the default pacing, and a video frame on the default pacing after an EXACT one starts no earlier than one frame time after it.
Video frames on the default pacing after a user-paced one held up to 1 s ahead keep following it rather than resync to the current time.

An RTP-level video session (ST20_TYPE_RTP_LEVEL, ST22_TYPE_RTP_LEVEL) has no frame meta: the TAI travels with the packet that starts the frame, `st20_tx_put_mbuf_tai()` / `st22_tx_put_mbuf_tai()`, and the tai of every other packet is ignored.
The TAI is an argument of its own, so it stays independent of ST20_TX_FLAG_USER_TIMESTAMP, which keeps the RTP timestamp the application wrote.
A frame starts where the RTP timestamp changes: a first frame with RTP timestamp 0xFFFFFFFF, or a frame with the same RTP timestamp as the one before, is not seen as a new frame and its TAI is not read.
The range checks are those of a frame-level timestamp.
Without EXACT the frame goes on the nearest epoch, and an epoch in the past is only counted in `stat_error_user_timestamp` and goes out at once; a start more than 1 s ahead, which the transmitter does not wait for, falls back to the default pacing and is counted the same way.
With ST20_TX_FLAG_EXACT_USER_PACING the first packet leaves at the TAI, and a TAI in the past, more than 1 s ahead or inside the warm-up lead falls back to the default pacing and is counted the same way.
Unlike frame level, where a frame with no timestamp silently gets the default pacing, a first packet with no TAI (`st20_tx_put_mbuf()`, or a tai of 0) is counted in `stat_error_user_timestamp` with or without EXACT, which the session's stat dump reports, then falls back to the default pacing.

## SIMD for color space convert

MTL includes an array of built-in SIMD converters, providing high-performance data processing. The implementation details for these converters are available in the MTL library source files [st_avx512.c](../../lib/src/st2110/st_avx512.c) and [st_avx512_vbmi.c](../../lib/src/st2110/st_avx512_vbmi.c).
The API for these converters is publicly documented in the header file [st_convert_api.h](../../include/st_convert_api.h). For more comprehensive information and instructions on using these converters, please refer to the [Convert Guide](../features/convert.md).

## Runtime update source and destination

To offer significant flexibility in switch/forward scenarios, it is advantageous for a session to be able to dynamically change the source or destination address at runtime, thereby obviating the need for applications to recreate a session. The MTL API below provides the capability to reconfigure the target address during runtime:

```c
  st20_tx_update_destination
  st20_rx_update_source
  st22_tx_update_destination
  st22_rx_update_source
  st30_tx_update_destination
  st30_rx_update_source
  st40_tx_update_destination
  st40_rx_update_source
  st20p_tx_update_destination
  st20p_rx_update_source
  st22p_tx_update_destination
  st22p_rx_update_source
  st30p_tx_update_destination
  st30p_rx_update_source
  st40p_tx_update_destination
  st40p_rx_update_source
```

## RX Timing Parser

To verify the compliance of incoming ST2110-20 RX streams with the ST2110 standard, MTL provides several utilities for analysis.
To support this functionality, if the Network Interface Card (NIC) supports the hardware time synchronization feature, MTL will read the RX timestamp directly from the NIC's hardware to obtain accurate timing. Please set `MTL_FLAG_ENABLE_HW_TIMESTAMP` flag to enable HW offload timestamp for all RX packets.

On iavf VFs the DPDK vector RX path corrupts HW RX timestamps, so with this flag MTL raises a power-of-2 RX descriptor count by 32 (e.g. 2048 to 2080, or lowers it by 32 at the driver maximum), which makes iavf use its scalar RX path. The adjusted count is printed in the `dev_config_port` log.

The fallback method is to read the time when MTL processes the packet. However, it's important to note that this fallback method cannot guarantee timing accuracy, potentially rendering the parsed results unreliable.

The simplest method is to enable the built-in status report. An application can activate the feature by setting the flag `ST20_RX_FLAG_TIMING_PARSER_STAT` or `ST20P_RX_FLAG_TIMING_PARSER_STAT`. Subsequently, MTL will engage the Timing Parser module and include the results in the status log.

For applications requiring access to the timing parser results for each frame, the flag `ST20_RX_FLAG_TIMING_PARSER_META` or `ST20P_RX_FLAG_TIMING_PARSER_META` can be enabled. This allows an application to retrieve detailed parsing results via the `struct st20_rx_tp_meta` found within the RX meta structure for each frame. The session API has a sample for it: [timing.c](../../app/sample/session/timing.c).

It also features a sample timing parser UI constructed using the MTL Python bindings, which can be found in [rx_timing_parser.py](../../python/example/rx_timing_parser.py).

To increase the reliability of parsed results, it is recommended to use the
`isolcpus` kernel boot parameter to isolate a subset of dedicated CPUs
specifically for time-sensitive parsing tasks. Isolating CPUs can help ensure
that these tasks are not preempted by other processes, thus maintaining a high
level of reliability. For comprehensive isolation instructions — including
static (`isolcpus`), dynamic (cpusets), kernel config verification, and
validation steps — see the [CPU Isolation Guide](../performance/isolation.md).
After isolating the CPUs, you can manually assign these dedicated cores to an MTL instance. For detailed instructions on this manual assignment process, please refer to the section [§2.7 Manual Assigned lcores](../design.md#27-manual-assigned-lcores) and [§2.8 CPU Core Isolation](../design.md#28-cpu-core-isolation) in the design guide.

**Next:** [Statistics of a session](../debugging/stats_guide.md)
