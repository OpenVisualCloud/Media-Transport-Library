# Pipeline API

> **Deprecation notice:** the old API will be deprecated in the next release. Use the [session API](../guide/README.md) for new programs. [How to move](../guide/from_old_api.md) an old program.

After this page you know how a program sends and receives whole frames with the pipeline API: `st20p` for video,
`st22p` for compressed video, `st30p` for audio and `st40p` for ancillary data.

The headers are [st_pipeline_api.h](../../include/st_pipeline_api.h), [st30_pipeline_api.h](../../include/st30_pipeline_api.h)
and [st40_pipeline_api.h](../../include/st40_pipeline_api.h).

![get_frame and put_frame of the pipeline API, beside acquire, submit and release of the session API.](../png/guide/moving.svg)

## Get, Fill, Put

An enhancement over frame mode, this feature provides more user-friendly get/put APIs with built-in frame cycle management and inherent SIMD color format converter. Given that the ST2110 format operates in network big-endian mode, and typically the CPU/GPU uses little endian, such functionality is essential for seamless integration. The implementation can be found in [pipeline API code](../../lib/src/st2110/pipeline/).

The Get/Put API is straightforward to use; consider the following example:

```c
  st20p_tx_create
  while (active) {
    st20p_tx_get_frame
    /* the process to frame */
    st20p_tx_put_frame
  }
  st20p_tx_free
```

By default on Sapphire, Emerald and Granite Rapids Xeons and on Intel CPUs of family 19 and later, the CPUs the Sapphire Rapids tuning is intended for (see [performance.md section 6](../performance/performance.md#6-sapphire-rapids-tuning), `MTL_FLAG_SPR_TUNING_ON` and `MTL_FLAG_SPR_TUNING_OFF`),
for `yuv422p10le`, and `v210` at a width that is a multiple of 48, to or from the 4:2:2 10-bit transport, the internal converter converts 8 lines at a time into a per-session scratch and streams each block to the frame with non-temporal stores, so the frame neither is read for ownership nor fills the cache.
An RX frame converted this way comes back cold in cache: an application that reads it right after `st20p_rx_get_frame` reads it from DRAM.
`ST20P_TX_FLAG_DISABLE_NT_CONVERT` and `ST20P_RX_FLAG_DISABLE_NT_CONVERT` switch a session back to ordinary stores, the RX one also for the per-packet conversion of `ST20P_RX_FLAG_PKT_CONVERT`, which by default on those CPUs streams the whole cache lines of each packet to the frame.
For a whole `yuv422p10le` or `v210` frame already in application memory, such as a stored or decoded picture, create a converting session with `ST20P_TX_FLAG_EXT_FRAME` and pass the frame to `st20p_tx_put_ext_frame`: the internal converter reads it in one pass with no copy, the frame needs no IOVA, and `notify_frame_done` is called before the function returns.
An application that produces the lines a few at a time into a small buffer, for example a decoder or renderer writing into a cache-resident buffer, or that holds blocks in separate buffers, so that a whole source frame never exists, can instead create the session with the transport format as its input format and call `st20p_tx_convert_block` to convert each block straight into the frame from `st20p_tx_get_frame`.

By default, the `st20p_tx_get_frame` and `st20p_rx_get_frame` functions operate in non-blocking mode, which means the function call will immediately return `NULL` if no frame is available.
To switch to blocking mode, where the call will wait until a frame is ready for application use or one second timeout occurs, you must enable the `ST20P_TX_FLAG_BLOCK_GET` or `ST20P_RX_FLAG_BLOCK_GET` flag respectively during the session creation stage, and application can use `st20p_tx_wake_block`/`st20p_rx_wake_block` to wake up the waiting directly.

## Threads

Each pipeline framebuffer carries a single `_Atomic` status field, and every stage transition (for example `FREE`→`IN_USER`, `READY`→`CONVERTED`, `IN_TRANSMITTING`→`FREE`) is performed with a C11 atomic load/store or compare-exchange rather than a mutex. This lock-free protocol is correct only under the following assumptions, which the get/put API contract implicitly relies on:

- **One application thread per session and per direction.** For a given session, `st*p_tx_get_frame`/`st*p_tx_put_frame`
  (and, on the receive side, `st*p_rx_get_frame`/`st*p_rx_put_frame`) must be called from the same thread, and each call
  must be synchronous — it must return before the next get/put is issued. The atomic status field prevents state
  corruption and double-claim between the application thread and the data-plane thread, but it does **not** make these
  calls re-entrant or safe to invoke concurrently from multiple application threads. The producer/consumer cursor hints
  (`framebuff_producer_idx`/`framebuff_consumer_idx`) and the get→process→put handoff assume this single-threaded,
  sequential usage. The st20p conversion scratch is guarded only so that an application that breaks this rule cannot
  corrupt it: a conversion that finds the scratch in use converts with ordinary stores.
  For `st20p_tx_convert_block` the same holds: call it from the app thread that gets and puts the session's frames, one
  call at a time.
- **Synchronous lower-layer callbacks.** The transport-layer callbacks driven from the data-plane tasklet — for example
  `frame_ready`, `packet_convert`, `frame_done`, and `query_ext_frame` — are assumed to run synchronously and to
  completion within their single owning tasklet thread. Under this assumption each pipeline stage has exactly one
  producer thread and one consumer thread, so the atomic status field (with acquire/release ordering) is the only
  cross-thread synchronization required. If any such callback were deferred to another thread or re-entered
  concurrently, the acquire/release ordering would no longer be sufficient and the lock-free protocol would break.

In short: the atomic status field synchronizes exactly one data-plane (tasklet) thread against one application thread. Multi-threaded or asynchronous use of the get/put APIs, or asynchronous lower-layer callbacks, are outside the model and are not supported.

## Compressed Video

Thanks to the plugin, the application can implement ST22 support using the following simplified example:

```c
  st22p_tx_create
  while (active) {
    st22p_tx_get_frame
    /* the process to frame */
    st22p_tx_put_frame
  }
  st22p_tx_free
```

The plugin guide can be found [here](../features/plugin.md), the pipeline detail implementation can be found in [st22_pipeline_tx.c](../../lib/src/st2110/pipeline/st22_pipeline_tx.c) and [st22_pipeline_rx.c](../../lib/src/st2110/pipeline/st22_pipeline_rx.c).

By default, the `st22p_tx_get_frame` and `st22p_rx_get_frame` functions operate in non-blocking mode, which means the function call will immediately return `NULL` if no frame is available.
To switch to blocking mode, where the call will wait until a frame is ready for application use or one second timeout occurs, you must enable the `ST22P_TX_FLAG_BLOCK_GET` or `ST22P_RX_FLAG_BLOCK_GET` flag respectively during the session creation stage, and application can use `st22p_tx_wake_block`/`st22p_rx_wake_block` to wake up the waiting directly.

## Ancillary Data

The same pipeline abstraction is now available for ancillary-only flows through `st40_pipeline_api.h`. It keeps the zero-copy RFC 8331 payload path but hides scheduler registration, frame queues, and pacing details behind the familiar get/put contract so applications only need to implement:

```c
st40p_tx_get_frame
st40p_tx_put_frame
st40p_rx_get_frame
st40p_rx_put_frame
```

- **TX pipeline (`st40p_tx_*`)** wraps the lower-level `st40_tx_*` APIs while honoring redundancy and user pacing/timestamps; frame and UDW buffers are always allocated by the library (there is no external-frame mode). The helper also exposes the maximum user data word (UDW) size via `st40p_tx_max_udw_buff_size()` so that producers can pack metadata deterministically.
- **RX pipeline (`st40p_rx_*`)** is a thin shim over the **FRAME_LEVEL transport**
  (`ST40_TYPE_FRAME_LEVEL` on `st40_rx_ops`). The transport owns the frame-buffer pool,
  parses RFC 8331 packets, and assembles full frames using a 64-bit per-frame
  **session-merged sequence bitmap** that natively absorbs cross-port redundancy.
  Once a frame is complete the transport invokes
  `notify_frame_ready(priv, addr, struct st40_rx_frame_meta*)`; the pipeline records
  the buffer pointer plus all stats (timestamps, per-port and session-level
  `seq_lost`/`seq_discont`, `pkts_total`, `pkts_recv[]`, `status`) into its slot —
  zero-copy. The app returns ownership through `st40p_rx_put_frame`, which calls
  `st40_rx_put_framebuff(transport, addr)` under the hood. Apps that still want raw
  RTP can fall back to `ST40_TYPE_RTP_LEVEL` and pull mbufs via
  `st40_rx_get_mbuf`/`st40_rx_put_mbuf`.

Split-mode ancillary (packet-split) is supported via `tx_split_anc_by_pkt` on TX and
`rx_rtp_ring_size` plus `frame_info_path` on RX. Enable `tx_split_anc_by_pkt=true`
when you need to emit at most one ANC packet per RTP packet; the sender fragments a
field accordingly. In this context a field is the interlaced half-frame (or a full
progressive frame when not interlaced). The RTP marker bit (`rtp_marker`) is set on
the final packet of that field to signal completion. The receiver records each packet
under a field and can deliver as packets arrive or after the marker boundary. Frame-info
captures the per-field packet count (`pkts_total`) and sequence integrity (`seq_discont/seq_lost`)
so RX can detect discontinuities and the application can see how many packets were
accumulated. Use a power-of-two ring size to satisfy plugin validation and keep pacing
predictable.

For validation and debugging, the GStreamer harness surfaces the frame-info file
directly in the test logs. Setting `log_frame_info=True` in the ST40P tests dumps
each `frame-info-path` line and a parsed `FrameInfoSummary` (frames, marker hits,
seq_discont/seq_lost totals, and packets-per-frame histogram) so sequence gaps or
packet-count anomalies are immediately visible in CI output without opening the
artifact.

The GStreamer ST40P plugin also exposes test-only RTP/ANC mutation knobs to exercise error handling; see
[ecosystem/gstreamer_plugin/README.md](../../ecosystem/gstreamer_plugin/README.md#513-st40p-test-mode-knobs-debug-builds-only)
for the full list and usage. The knobs can be combined with `split-anc-by-pkt=true` to stress the
split-mode path, and the RX side can record the resulting frame-info via `frame-info-path` for
inspection.

**Next:** [Options of the old API](options.md), or [move to the session API](../guide/from_old_api.md)
