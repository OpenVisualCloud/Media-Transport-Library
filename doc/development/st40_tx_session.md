# ST40 TX Session Design

This document describes the ST 2110-40 TX session in `lib/src/st2110/st_tx_ancillary_session.c`: its place in the library, the packet paths, the error codes, the test hooks, and the tests that cover each function.
The diagrams and tables drop the `tx_ancillary_session_` and `tx_ancillary_` prefixes from the function names.

## Place in the library

- **API layers.** The pipeline (`st40p_tx_*`, `lib/src/st2110/pipeline/st40_pipeline_tx.c`) sits on top of this session and always uses the frame level.
  RxTxApp `tx_ancillary_app.c` uses the session API directly.
  The GStreamer and FFmpeg 7.0 plugins use the pipeline.
- **One tasklet does the work.** Each scheduler has one session manager (`sch->tx_anc_mgr`).
  Its tasklet, `tx_ancillary_sessions_mgr`, runs `sessions_tasklet_handler`, which runs `frame_run` or `rtp_run` for each session.
  That tasklet builds the packets and paces them with a TSC gate.
  There is no builder and transmitter split as for video.
  With a shared queue (the default), packets go to the manager ring `mgr->ring[port]`, and the `ancillary_transmitter` tasklet (`st_ancillary_transmitter.c`) only moves them to the shared TX queue.
  With `ST40_TX_FLAG_DEDICATE_QUEUE`, `pkt_send` writes to the session queue.
- **Frame level and RTP level.** At `ST40_TYPE_FRAME_LEVEL` the app gives a `struct st40_frame` through `get_next_frame`, and the session encodes it.
  At `ST40_TYPE_RTP_LEVEL` the app writes RTP packets into mbufs from `st40_tx_get_mbuf()` and queues them with `st40_tx_put_mbuf()` on `packet_ring`.
  The session keeps the app's seq, marker and payload.
  It changes the RTP timestamp, and a new app timestamp starts a new frame with a new pacing sync.
- **RFC 8331 and fast metadata.** Without a flag the payload is RFC 8331: a 20-byte RTP header with extended seq, length, ANC count and field bits, then the ANC packets, with the marker on the last packet of a frame.
  `ST40_TX_FLAG_SPLIT_ANC_BY_PKT` sends one ANC per packet.
  `ST40_TX_FLAG_FAST_METADATA` selects ST 2110-41: one data item per frame in one packet, a 16-byte RTP header, no extended seq, marker 0, default payload type 115.
  `ST40_TX_FLAG_FMD_KEEP_ALIVE` adds a zero-item packet when no frame packet goes out (see [Fast metadata keep-alive](#fast-metadata-keep-alive)).
- **Chain and no chain.** With chain, a 42-byte eth/ipv4/udp header mbuf goes in front of a payload mbuf from the chain pool.
  The session uses chain when every port supports multi-segment TX (E810 does).
  `MTL_FLAG_TX_NO_CHAIN` (KahawaiTest `--tx_no_chain`), or a port without multi-segment TX (kernel socket, AF_XDP), selects no chain: one mbuf holds the header at offset 0 and the RTP packet at offset 42.
- **The redundant R twin.** With `num_port` 2 (ST 2022-7), each P packet has an R twin with the same RTP bytes, the `hdr[R]` header, and the same mbuf idx and TSC.
  With chain, R is a second header mbuf in front of the same payload (refcnt 2).
  Without chain, R is an `rte_pktmbuf_copy()` of P with the R header written over it.
  P is always built and stamped first.

## Session lifecycle

```mermaid
flowchart TD
  subgraph sgCreate["st40_tx_create, app thread"]
    C1["ops_prune_down_ports, ops_check"] --> C2["mt_sch_get_by_socket"]
    C2 --> C3["st_tx_anc_init, once per scheduler:<br/>sessions_mgr_init registers the session tasklet,<br/>st_ancillary_transmitter_init the transmitter tasklet"]
    C3 --> C4["sessions_mgr_attach: free slot, init, attach:<br/>ports, queues, chain choice, pacing,<br/>init_hdr per port, init_sw: pools, then packet ring or frames"]
  end
  subgraph sgRun["scheduler"]
    R1["sessions_tasklet_start: reset_pacing_epoch"] --> R2["sessions_tasklet_handler: try_get,<br/>frame_run or rtp_run, put"]
    R2 --> R2
  end
  subgraph sgUpdate["st40_tx_update_destination"]
    U1["sessions_mgr_update_dst: update_dst,<br/>init_hdr per port, the seq goes on"]
  end
  subgraph sgFree["st40_tx_free"]
    F1["sessions_mgr_detach: detach: stat, uinit:<br/>uinit_queue, uinit_sw: inflight, packet ring,<br/>flush, pools, frames"] --> F2["mt_sch_put, sessions_mgr_update"]
    F2 --> F3["last user of the scheduler:<br/>st_tx_ancillary_sessions_sch_uinit"]
  end
  sgCreate --> sgRun
  sgRun --> sgUpdate
  sgUpdate --> sgRun
  sgRun --> sgFree
```

The tasklet takes the slot spinlock with `try_get` and skips a session that the control plane holds. Create and free hold `sch->tx_anc_mgr_mutex`, then the slot spinlock. A destination update takes only the slot spinlock.

## Frame tasklet

```mermaid
flowchart TD
  A(["frame_run"]) --> B{"visit_begin: P ring full,<br/>or inflight P, then R, refused again?"}
  B -- yes --> X0(["visit_ret: return 0"])
  B -- no --> D{"WAIT_FRAME?"}
  D -- yes --> E{"frame_begin ok?"}
  E -- no --> KA(["keep_alive_run"])
  E -- yes --> F{"calculate_time_cursor?"}
  D -- no --> F
  F -- yes --> G["frame_sync"]
  F -- no --> H{"pacing_wait: target ahead?"}
  G --> H
  H -- "yes, 1 s or less" --> KF(["keep_alive_first"])
  H -- no --> I{"frame_build_pkts ok?<br/>it stamps P and R"}
  I -- no --> X0
  I -- yes --> J["keep_alive_plan with FMD_KEEP_ALIVE, pkt_idx++,<br/>TSC cursor += frame_time / total_pkts"]
  J --> K["visit_send: pkt_send P, then R,<br/>a refused packet waits in inflight"]
  K --> L{"last packet of the frame?"}
  L -- yes --> M["frame_end, frames++ on P and R"]
  L -- no --> N(["return 0 if a send failed, else 1"])
  M --> N
```

- One tick sends one packet and its R twin. `frame_sync` runs once per frame, so all packets of a frame have the same RTP timestamp, and they are `frame_time / total_pkts` apart.
- A target more than 1 s ahead is an invalid TSC: `pacing_wait` logs an error and the packet goes at once.
- `frame_end` calls `notify_frame_done`, drops the frame refcnt, sets WAIT_FRAME and makes the next frame sync its pacing again.
- `visit_ret` is the one writer of `stat_build_ret_code`. A step gives back the negated `STI_*` code, and `tx_ancillary_frame_codes` and `tx_ancillary_rtp_codes` hold the codes of each level.

## Fast metadata keep-alive

ST 2110-41:2024 §5.1 (p5): a sender shall send at least one RTP packet every 500 ms, and a packet with zero items can do this.
With `ST40_TX_FLAG_FMD_KEEP_ALIVE` (fast metadata at the frame level only, `ops_check` refuses it otherwise) the session sends such a packet when no frame packet goes out in time.

```mermaid
flowchart TD
  A(["keep_alive_run: frame_begin got no frame"]) --> B{"FMD_KEEP_ALIVE?"}
  B -- no --> X0(["visit_ret: the frame code, return 0"])
  B -- yes --> C["keep_alive_plan if there is no plan"]
  C --> E{"tsc_wait on keep_alive_tsc,<br/>with the frame code"}
  F(["keep_alive_first: the frame waits"]) --> G{"FMD_KEEP_ALIVE, and<br/>keep_alive_tsc before the frame target?"}
  G -- no --> X1(["the result of the frame's pacing_wait"])
  G -- yes --> H{"tsc_wait on keep_alive_tsc"}
  E -- "target ahead" --> X2(["return 1 inside the schedule window, else 0"])
  H -- "target ahead" --> X2
  E -- reached --> S["keep_alive_send: frame_build_pkts of a zero-item pkt on P and R,<br/>stat, keep_alive_plan, visit_send"]
  H -- reached --> S
  S --> N(["return 0 if a send failed, else 1"])
```

- `keep_alive_epochs` is the largest count of whole epochs that is shorter than 400 ms (`TX_ANC_KEEP_ALIVE_GAP_NS`), so 100 ms of the 500 ms stay for the TX jitter.
- `keep_alive_plan` reads the PTP time and the TSC once. It puts the next keep-alive `keep_alive_epochs` after the epoch of that PTP time, rounded to the 90 kHz clock, and keeps its TSC target (`keep_alive_tsc`) and its RTP timestamp.
  It runs after each frame packet and each keep-alive, and at the first visit after `reset_pacing_epoch`.
  So on the TSC the next keep-alive is never more than `keep_alive_epochs` frame times after a packet, also after a PTP step, a late user time or a user time more than 1 s ahead.
- A keep-alive has the RTP timestamp of its epoch, the next seq and marker 0. It goes through `tsc_wait`, `frame_build_pkts` and `visit_send`, as a frame does, with `keep_alive_tsc` as its TSC stamp.
- A keep-alive does not touch `cur_epochs`, the frame cursors or the frame state, so a frame gets the epoch, the TSC target, the RTP timestamp and the late stats that it gets without the flag.
  A frame that waits for a target after `keep_alive_tsc`, for example a `USER_PACING` time, lets the keep-alive go first at its own time.
  A frame with the same TSC target goes in place of the keep-alive. An `EXACT_USER_PACING` or `USER_TIMESTAMP` target is not rounded to the 90 kHz clock, so a keep-alive can go up to 5.6 µs before such a frame: two packets, within the C_MAX of 4 of ST 2110-41 §7.
- An aborted frame sends nothing, so the plan of the packet before it stays.
- While the idle session waits, `stat_build_ret_code` keeps the frame code, `-STI_FRAME_APP_GET_FRAME_BUSY`.
- `stat_fmd_keep_alive` counts each keep-alive, and the stat dump prints the count of each period. Each keep-alive logs at debug only.

| fps | `keep_alive_epochs` | Most time from a packet to the next keep-alive |
| --- | --- | --- |
| 23.98 | 9 | 375.4 ms |
| 24 | 9 | 375.0 ms |
| 25 | 9 | 360.0 ms |
| 29.97 | 11 | 367.0 ms |
| 30 | 11 | 366.7 ms |
| 50 | 19 | 380.0 ms |
| 59.94 | 23 | 383.7 ms |
| 60 | 23 | 383.3 ms |
| 100 | 39 | 390.0 ms |
| 119.88 | 47 | 392.1 ms |
| 120 | 47 | 391.7 ms |

## RTP tasklet

```mermaid
flowchart TD
  A(["rtp_run"]) --> B{"visit_begin: P ring full,<br/>or inflight P, then R, refused again?"}
  B -- yes --> X0(["visit_ret: return 0"])
  B -- no --> H{"pacing_wait: target ahead?"}
  H -- "yes, 1 s or less" --> X1(["return 1 inside the schedule window, else 0"])
  H -- no --> D{"rtp_build_pkts:<br/>app packet in packet_ring?"}
  D -- no --> X0
  D -- yes --> E["notify_rtp_done"]
  E --> F{"tx_no_chain?"}
  F -- yes --> G["rtp_pkt_update, pkt_stamp P,<br/>R: rte_pktmbuf_copy, pkt_set_udp_hdr R, pkt_stamp R"]
  F -- no --> I["alloc header P and R,<br/>pkt_build_chain P, pkt_stamp P,<br/>pkt_build_chain_r R, pkt_stamp R"]
  G -- "R copy fails" --> X0
  I -- "alloc fails" --> X0
  G --> K["visit_send: pkt_send P, then R"]
  I --> K
  K --> N(["return 1 if a send failed, else 0"])
```

- The return values are the opposite of `frame_run`, as in `tx_audio_session_tasklet_rtp`.
- All packets of one app timestamp get the same TSC target, so they go out back to back.
- The gate reads the cursor before the dequeue, so the first packet of a new timestamp goes when the cursor of the previous timestamp passes, up to one frame early (known defect "the first packet of a timestamp goes a frame early"). Its own pacing sync then sets the cursor that the next packets wait for.
- `sessions_tasklet_handler` selects `frame_run` or `rtp_run` from `ops.type` on each visit.

## Packet builders

```mermaid
flowchart LR
  BF["frame_build_pkts"] -->|no chain| BP["pkt_build"]
  BF -->|chain| BR["pkt_build_payload"]
  BF -->|chain P| PC["pkt_build_chain"]
  BF -->|chain R| RC["pkt_build_chain_r"]
  BF -->|no chain R| CP["rte_pktmbuf_copy"]
  BF -->|no chain R| UH["pkt_set_udp_hdr"]
  BP --> FMD["pkt_build_fmd"]
  BP --> ANC["pkt_build_rfc8331"]
  BP --> UH
  BR --> FMD
  BR --> ANC
  FMD --> BS["set_base_seq"]
  ANC --> RS["set_rtp_seq"]
  RS --> BS
  ANC --> ENC["st40_rfc8331_encode_packet"]
  TR["rtp_build_pkts"] -->|no chain| UP["rtp_pkt_update"]
  TR -->|chain P| PC
  TR -->|chain R| RC
  TR -->|no chain R| CP
  TR -->|no chain R| UH
  UP --> CF["frames_count_field"]
  UP --> SP["sync_pacing"]
  UP --> TS["update_rtp_time_stamp"]
  UP --> UH
  PC --> CF
  PC --> SP
  PC --> TS
  PC --> UH
  UH --> CU["st_tx_copy_udp_hdr, st_tx_finish_udp_hdr"]
  RC --> SC["st_tx_copy_udp_hdr, st_tx_share_chain"]
```

- `pkt_build_fmd` and `pkt_build_rfc8331` write the RTP part at an offset: 42 without chain, 0 into the chain payload. They return the next ANC index (0 for fast metadata) or a negative code, and `visit_ret` stores the code in `stat_build_ret_code`.
- `pkt_build_fmd` leaves the mbuf untouched on an error and uses no seq. After an RFC 8331 error, `frame_build_pkts` gives the seq back, and `frame_plan_empty_end` lets the builder send an ANC_Count 0 packet with the marker as the last packet of the frame (ST 2110-40:2023 §5.5, p7).
  In split mode the packets before it, sent already, stay sent. It also ends the test hooks of the frame, so no hook changes that packet.
- `pkt_set_udp_hdr` copies `hdr[port]` to the head of the packet with `st_tx_copy_udp_hdr()`, and `st_tx_finish_udp_hdr()` of `st_tx_pkt.h` sets the IPv4 and UDP lengths from `pkt_len` and writes the IPv4 checksum when the port has no checksum offload. `pkt_len` must be final before the call.
- `pkt_build_chain_r` puts the R header in front of the payload of the P packet with `st_tx_share_chain()`, the step that the video sessions also use. The payload gets one more reference.
- `pkt_build_chain` and `rtp_pkt_update` sync the pacing only for P at the RTP level, when the app timestamp changes.

## Frame state machine

Only the frame level uses this state. The RTP level keeps `st40_frame_stat` at WAIT_FRAME.

```mermaid
stateDiagram-v2
  [*] --> WAIT_FRAME: attach
  WAIT_FRAME --> WAIT_FRAME: get_next_frame fails, or frame refcnt not 0
  WAIT_FRAME --> SENDING_PKTS: frame_begin takes a ref
  SENDING_PKTS --> SENDING_PKTS: one packet and its R twin per tick
  SENDING_PKTS --> WAIT_FRAME: last packet sent, frame_end
  SENDING_PKTS --> WAIT_FRAME: RFC 8331 build error, ANC_Count 0 packet, frame_end
  SENDING_PKTS --> WAIT_FRAME: fast metadata build error, no packet, frame_end
```

A ring full, an inflight retry, the TSC gate and an alloc failure leave the state as it is. `frame_begin` sets SENDING_PKTS before it plans the packets, so a plan above one packet stays SENDING_PKTS (see [Known defects](#known-defects-kept-on-purpose)).

## Packet paths

| Level | Chain | Port | mbufs | Build | RTP from the session | Frames counted | Unit tests |
|---|---|---|---|---|---|---|---|
| frame | no | P | one from `mbuf_mempool_hdr[P]` | `pkt_build` | whole RTP | +1 at the frame end | `PP::Paths/St40TxChainTest.SplitFrameSendsOnePacketPerAnc/NoChain`, `FB::Builders/St40TxFmdBuildTest.*/NoChain` |
| frame | no | R | `rte_pktmbuf_copy()` of P into `mbuf_mempool_hdr[R]` | `pkt_set_udp_hdr(R)` | same as P | +1 at the frame end | `PP::St40TxPathTest.RedundantTwinMatchesPrimary` |
| frame | yes | P | header from `mbuf_mempool_hdr[P]`, payload from `mbuf_mempool_chain` | `pkt_build_payload`, `pkt_build_chain` | whole RTP | +1 at the frame end | `PP::Paths/St40TxChainTest.SplitFrameSendsOnePacketPerAnc/Chain`, `FB::Builders/St40TxFmdBuildTest.*/Chain` |
| frame | yes | R | header from `mbuf_mempool_hdr[R]`, same payload | `pkt_build_chain_r` | same as P | +1 at the frame end | `PP::St40TxPathTest.RedundantTwinMatchesPrimary` |
| RTP | no | P | app mbuf from `mbuf_mempool_hdr[P]`, RTP at 42 | `rtp_pkt_update` | timestamp; the RFC 8331 first chunk is swapped only on the first packet of an interlaced timestamp | +1 on P and R at a new timestamp | `FB::St40TxRtpLevelTest.*NoChain*`, `PP::St40TxPathTest.Rfc8331NoChainSwapsOnlyFirstPacketOfTimestamp` |
| RTP | no | R | `rte_pktmbuf_copy()` of P into `mbuf_mempool_hdr[R]` | `pkt_set_udp_hdr(R)` | same as P | counted with P | `PP::Paths/St40TxChainTest.RtpRedundantFrameCounts/NoChain` |
| RTP | yes | P | app mbuf from `mbuf_mempool_chain`, RTP at 0; header from `mbuf_mempool_hdr[P]` | `pkt_build_chain` | timestamp; the RFC 8331 first chunk is swapped on every packet | +1 on P at a new timestamp | `FB::St40TxRtpLevelTest.FmdChainLeavesPacketUntouched`, `FB::St40TxRtpLevelTest.Rfc8331Chain*`, `PP::Paths/St40TxChainTest.RtpRedundantFrameCounts/Chain` |
| RTP | yes | R | header from `mbuf_mempool_hdr[R]`, same payload | `pkt_build_chain_r` | same as P | none (known defect "R counts no frames") | `PP::Paths/St40TxChainTest.RtpRedundantFrameCounts/Chain` |

`mempool_init` sizes the rooms: 1494 bytes for a no-chain mbuf, 42 for a chain header, 1452 for a chain payload. `mt_mempool_create_by_socket()` rounds each room up to a multiple of `MT_MBUF_CACHE_SIZE` (128): 1536, 128 and 1536. With `MTL_FLAG_TX_MONO_POOL` every mbuf comes from `mt_sys_tx_mempool()` of the port.

## Error codes of the early returns

`sessions_tasklet_handler` sets `stat_build_ret_code` to 0 before each session. `session_stat` prints it when a stat period sends no frame.

| Tasklet | Condition | `stat_build_ret_code` | Returns | Unit test |
|---|---|---|---|---|
| frame | P ring full | `-STI_FRAME_RING_FULL` | 0 | `PP::Paths/St40TxSendPathTest.RingFullSkipsTick/Frame` |
| frame | inflight P refused again | `-STI_FRAME_INFLIGHT_ENQUEUE_FAIL` | 0 | none |
| frame | inflight R refused again | `-STI_FRAME_INFLIGHT_R_ENQUEUE_FAIL` | 0 | `PP::Paths/St40TxSendPathTest.ParkedRGoesFirst/Frame` |
| frame | `get_next_frame` < 0 | `-STI_FRAME_APP_GET_FRAME_BUSY` | 0 | `PP::Paths/St40TxSendPathTest.ParkedRGoesFirst/Frame` |
| frame | frame refcnt not 0 | `-STI_FRAME_APP_ERR_TX_FRAME` | 0 | `PP::St40TxPathTest.FrameInFlightIsNotClaimed` |
| frame | RFC 8331 plan above one packet, no split | `-STI_FRAME_APP_ERR_TX_FRAME` | 0 | `PP::St40TxPathTest.PlanAboveOnePacketReportsErrorAfterClaim` |
| frame | TSC gate | `-STI_TSCTRS_TARGET_TSC_NOT_REACH` | 1 inside `mt_sch_schedule_ns()`, else 0 | `PP::St40TxPathTest.GateReturnsPendingInsideScheduleWindow`, `PT::St40TxPacingTest.ExactTargetAtOneSecondWaits` |
| frame | no frame, the keep-alive waits for its TSC target | `-STI_FRAME_APP_GET_FRAME_BUSY` | 1 inside `mt_sch_schedule_ns()`, else 0 | `KA::St40TxFmdKeepAliveTest.WaitForKeepAliveReportsNoFrame` |
| frame | a frame waits, the keep-alive due before it waits for its TSC target | `-STI_TSCTRS_TARGET_TSC_NOT_REACH` | 1 inside `mt_sch_schedule_ns()`, else 0 | `KA::St40TxFmdKeepAliveTest.KeepAliveBeforeAFrameGatesTheVisit` |
| frame | no header P mbuf | `-STI_FRAME_PKT_ALLOC_FAIL` | 0 | none |
| frame | no chain payload mbuf | `-STI_FRAME_PKT_ALLOC_FAIL` | 0 | none |
| frame | RFC 8331 build error: an ANC_Count 0 packet ends the frame | builder code: `-STI_FRAME_ANC_TOO_LARGE`, `-EINVAL` | 1 | `PP::Paths/St40TxChainTest.BuildErrorEndsFrameWithEmptyMarkerPacket/*`, `FB::St40TxFmdTest.Rfc8331BuildErrorSendsEmptyMarkerPacketInItsEpoch` |
| frame | fast metadata build error, frame ended with no packet | `-STI_FRAME_ANC_TOO_LARGE`, `-ENOSPC` | 0 | `FB::St40TxFmdTest.OversizedDataItemAbortsFrame` |
| frame | no R mbuf or copy, the seq given back | `-STI_FRAME_PKT_ALLOC_FAIL` | 0 | `PP::Paths/St40TxChainTest.RAllocFailureFreesPayloadOnce/*`, `PP::Paths/St40TxChainTest.RAllocRetryKeepsSeqContiguous/*` |
| frame | P send refused, not a return | `-STI_FRAME_PKT_ENQUEUE_FAIL` | 0 | none |
| frame | R send refused, not a return | `-STI_FRAME_PKT_R_ENQUEUE_FAIL` | 0 | `PP::Paths/St40TxSendPathTest.ParkedRGoesFirst/Frame` |
| RTP | P ring full | `-STI_RTP_RING_FULL` | 0 | `PP::Paths/St40TxSendPathTest.RingFullSkipsTick/Rtp` |
| RTP | inflight P refused again | `-STI_RTP_INFLIGHT_ENQUEUE_FAIL` | 0 | none |
| RTP | inflight R refused again | `-STI_RTP_INFLIGHT_ENQUEUE_FAIL` (known defect "the R inflight retry reports the P code") | 0 | `PP::Paths/St40TxSendPathTest.ParkedRGoesFirst/Rtp` |
| RTP | TSC gate | `-STI_TSCTRS_TARGET_TSC_NOT_REACH` | 1 inside `mt_sch_schedule_ns()`, else 0 | none |
| RTP | `packet_ring` empty | `-STI_RTP_APP_DEQUEUE_FAIL` | 0 | none |
| RTP | no header P mbuf | `-STI_RTP_PKT_ALLOC_FAIL` | 0 | none |
| RTP | no R copy or no header R mbuf | `-STI_RTP_PKT_ALLOC_FAIL` | 0 | `PP::Paths/St40TxChainTest.RtpRAllocFailureSendsNothing/*` |
| RTP | P send refused, not a return | `-STI_RTP_PKT_ENQUEUE_FAIL` | 1 | none |
| RTP | R send refused, not a return | `-STI_RTP_PKT_R_ENQUEUE_FAIL` | 1 | `PP::Paths/St40TxSendPathTest.ParkedRGoesFirst/Rtp` |

The ring check at the start of the tick leaves room for P, and R has the ring of another port. So only a dedicated queue that sends nothing, or a flush at free time that fills the ring, refuses a P packet. The unit harness has neither, so the P codes have no unit test.

## Test hooks

`st_tx_ancillary_test.h` defines the `TX_ANC_TEST_*` hooks. They do something only when `MTL_SIMULATE_PACKET_DROPS` is defined (every buildtype but release) and `ops.test.pattern` is set. In a release build they are empty. The GStreamer TX element sets the pattern with `tx-test-mode`. A pattern also turns on split mode.

| Hook | Runs in | Does | Unit test | Acceptance case |
|---|---|---|---|---|
| `TX_ANC_TEST_INIT` | `attach`, after `ops` is copied | copies `ops.test`, sets the frame count, forces split | `PP::St40TxTestHookTest.*` (the harness calls it) | every `tx_test_mode` case |
| `TX_ANC_TEST_SEQ_STEP` | `set_base_seq` | seq step 2 once per frame, single port SEQ_GAP | `PP::St40TxTestHookTest.SeqStepTwoAcrossWrapCarriesExt` | `test_st40p_rx_seq_loss_logged` |
| `TX_ANC_TEST_NO_MARKER` | `pkt_build_rfc8331`, before the ANC loop | no marker on the last packet | `PP::St40TxTestHookTest.NoMarkerAndBadParityPerAnc` | `test_st40p_rx_missing_marker_no_ready` |
| `TX_ANC_TEST_CLAMP_ANC_IDX` | `pkt_build_rfc8331`, before the ANC loop | keeps the ANC index on the last ANC when PACED plans more packets than ANCs; `frame_plan_empty_end` ends the test hooks first, so the ANC_Count 0 packet is not clamped | none | none |
| `TX_ANC_TEST_CORRUPT_PARITY` | `pkt_build_rfc8331`, after each encode | strips the parity bits of the ANC | `PP::St40TxTestHookTest.NoMarkerAndBadParityPerAnc` | `test_st40p_rx_bad_parity_drops_payload` |
| `TX_ANC_TEST_ACTIVATE_FRAME` | `frame_begin` after the plan; `rtp_pkt_update` at a new timestamp | marks the frame active, PACED sets `st40_total_pkts` | `PP::St40TxTestHookTest.*` (frame level only) | every `tx_test_mode` case |
| `TX_ANC_TEST_SEQ_GAP_PLAN` | right after `ACTIVATE_FRAME` | plans the next redundant drop from an 8-step P/R schedule | `PP::St40TxTestHookTest.SeqGapPlanKeptAcrossFramesResetByBuildError` | the redundant `*_gap` cases |
| `TX_ANC_TEST_PACING_OVERRIDE` | `frame_run`, after `pkt_time` | PACED packet gap | none | `test_st40p_split_mode_pacing_respected`, `test_st40p_split_padding_alignment_boundary` (they set `tx_test_pacing_ns`) |
| `TX_ANC_TEST_DROP_PKT` | first line of `pkt_send`, so the inflight retries too | drops a planned redundant packet | `PP::St40TxTestHookTest.SeqGapPlanKeptAcrossFramesResetByBuildError` | the redundant `*_gap` cases |
| `TX_ANC_TEST_FRAME_DONE` | `frame_run`, after the last `frame_end` | clears the frame flags, keeps the schedule index | none asserts it | every `tx_test_mode` case |
| `TX_ANC_TEST_RESET_STATE` | `frame_build_pkts`, after the build error `frame_end`; `frame_plan_empty_end` | clears the frame flags and the schedule index | `PP::St40TxTestHookTest.SeqGapPlanKeptAcrossFramesResetByBuildError` (chain and no chain) | none |

The unit hook tests build only without buildtype release (`build_unit_dbg`). In `build_unit` one `St40TxTestHookTest.NeedsNonReleaseBuild` case skips. The acceptance cases are in `tests/acceptance/tests/single/gstreamer/anc_format/test_anc_format.py` and skip unless libmtl reports `MTL_SIMULATE_PACKET_DROPS`.

## Function map

Unit test files (`tests/unit/`):

- `PP` `session/st40_tx/packet_paths_test.cpp`
- `FB` `session/st40_tx/fmd_build_packet_test.cpp`
- `PT` `session/st40_tx/pacing_test.cpp`
- `RG` `session/st40_tx/rtp_gate_snap_test.cpp`
- `ME` `session/multi_essence_sync_test.cpp`
- `FP` `pipeline/st40p_fmd_test.cpp`
- `PS` `session/st40_tx/pool_stall_test.cpp`
- `KA` `session/st40_tx/fmd_keep_alive_test.cpp`
- `UD` `session/st40_tx/update_destination_test.cpp`

All of them reach the file through `session/st40_tx_harness.c`, which includes the `.c` file.
`FT` is the unit tests that run `frame_run`, and `RT` the ones that run `rtp_run`. In the unit test column, `FT` or `RT` means that some of those tests reach the function, and the named tests assert its result.

KahawaiTest groups (`tests/integration_tests/`):

- `K`: every case that creates an ST40 TX session.
- `KF`: the cases that send from a frame level session: `St40_tx.frame_*`, `St40_tx.mix_*`, `St40_tx.fmd_frame_oversize_aborted`, the `St40_rx.*` streaming cases with a frame level session, the `St40p.*` streaming cases, `TxUserTimestampSync.st20_st30_st40_stay_in_sync`, and the `NoCtxTest.st40i_*` and `NoCtxTest.st40p_*` cases with a TX session.
- `KR`: the cases that send from an RTP level session:
  `St40_tx.rtp_fps29_97_s1`, `St40_tx.rtp_fps50_s3`, `St40_tx.mix_*`, `St40_tx.update_dest_rtp`,
  `St40_rx.frame_fps29_97_fps59_94` (both sessions are RTP level), `St40_rx.mix_s2`, `St40_rx.rtp_fps50_fps59_94_digest`, `St40_rx.fmd_mix_digest`, `St40_rx.fmd_rtp_fps29_97_fps59_94_digest`, `St40_rx.fmd_rtp_annex_a_segments_digest`, `St40_rx.update_source_rtp`, `St40_rx.after_start_mix_s2_r2`.

Which path a case runs depends on the run:

- Chain is the default on E810 VFs. The no-chain functions run only with `--tx_no_chain`.
- The `St40_tx.*` streaming cases set `num_port` to the port count, so they send an R twin when they get two ports. `St40p.redundant_stats` and `St40p.fmd_redundant_loopback` need four ports.
- Only `St40_rx.mix_s2` sets `ST40_TX_FLAG_DEDICATE_QUEUE`.
- Split mode runs only in `NoCtxTest.st40i_split_flag_accepts_and_propagates`, `NoCtxTest.st40i_split_multi_packet_roundtrip` and `NoCtxTest.st40i_split_loopback`.
- Interlaced TX runs in `St40_rx.frame_interlaced_empty`, `St40_rx.fmd_frame_interlaced_fps50_digest`, `NoCtxTest.st40i_smoke`, `NoCtxTest.st40i_split_loopback` and `NoCtxTest.st40p_rx_auto_detect_interlace`, all at the frame level.
- Most `St40_tx.*` streaming cases are `ST_TEST_LEVEL_ALL` and need `--level all`.

| Function | Purpose | Plane | Unit tests | KahawaiTest |
|---|---|---|---|---|
| `tx_ancillary_session_get` | blocking slot lock | control | none | `K` |
| `tx_ancillary_session_try_get` | one try of the slot lock, for the tasklet | data | `FT`, `RT` | `KF`, `KR` |
| `tx_ancillary_session_get_timeout` | bounded slot lock, for the stat dump | control | none | cases that run longer than one stat period |
| `tx_ancillary_session_get_empty` | lock a free slot for attach | control | none | `K` |
| `tx_ancillary_session_put` | release the slot lock | both | `FT`, `RT` | `K` |
| `tx_ancillary_set_base_seq` | write the base seq, then step it (`SEQ_STEP`) and carry a wrap to the ext seq | data | `FT`; `FB::Builders/St40TxFmdBuildTest.SeqWrapsInBaseHeaderOnly/*`, `FB::St40TxFmdTest.Rfc8331KeepsExtSeqAndLength`, `PP::St40TxTestHookTest.SeqStepTwoAcrossWrapCarriesExt` | `KF` |
| `tx_ancillary_set_rtp_seq` | RFC 8331 ext seq, then the base seq | data | `FT`; `FB::St40TxFmdTest.Rfc8331KeepsExtSeqAndLength`, `PP::St40TxTestHookTest.SeqStepTwoAcrossWrapCarriesExt` | `KF` |
| `tx_ancillary_session_is_fmd` | is `ST40_TX_FLAG_FAST_METADATA` set | both | `FT`, `RT`; `FB::Builders/St40TxFmdBuildTest.*`, `FB::St40TxFmdCapacityTest.*`, `FB::St40TxRtpLevelTest.*` | `K` |
| `tx_ancillary_frame_end` | end a sent or aborted frame: `notify_frame_done`, refcnt -1, WAIT_FRAME, sync the next frame | data | `FT`; `PP::Paths/St40TxChainTest.BuildErrorEndsFrameWithEmptyMarkerPacket/*`, `PP::Paths/St40TxChainTest.SplitFrameSendsOnePacketPerAnc/*`, `FB::St40TxFmdTest.*Oversized*` | `KF`; `St40_tx.fmd_frame_oversize_aborted` aborts |
| `tx_ancillary_frame_plan_empty_end` | after an RFC 8331 build error: the seq of the failed build, no ANC left, this packet the last, no test hook on it | data | `FT`; `FB::St40TxFmdTest.Rfc8331BuildErrorSendsEmptyMarkerPacketInItsEpoch`, `PP::Paths/St40TxChainTest.BuildErrorEndsFrameWithEmptyMarkerPacket/*` | none: a build error needs a bad ANC |
| `tx_ancillary_session_free_frames` | drop the in-flight ref, free the frame slots | control | none | `K` |
| `tx_ancillary_session_alloc_frames` | frame slots for `st40_tx_get_framebuffer()` | control | none | `K`; `St40_tx.get_framebuffer*` |
| `tx_ancillary_session_init_hdr` | eth/ipv4/udp/RTP template of a port, payload type, SSRC | control | `FT`, `RT`; `FB::St40TxFmdPayloadTypeTest.*`, `FB::Builders/St40TxFmdBuildTest.FirstByteIsVersion2Only/*`, `FB::Builders/St40TxFmdBuildTest.OpsSsrcIsHonoured/*` (port P with a user MAC only) | `K`; `St40_tx.update_dest_rtp` |
| `tx_ancillary_session_init_pacing` | frame time, the 1 s onward limit and `keep_alive_epochs` from the fps | control | `KA::AllFps/St40TxFmdKeepAliveFpsTest.NoFramesKeepsGapsUnderLimit/*` | `K` |
| `tx_ancillary_session_reset_pacing_epoch` | current epoch from the PTP time, and no keep-alive plan | control | `KA::AllFps/St40TxFmdKeepAliveFpsTest.NoFramesKeepsGapsUnderLimit/*` | `K` |
| `tx_ancillary_pacing_time` | epoch to TAI ns in integer math (`st_epoch_to_tai()`), rounded down, saturated | data | `FT`, `RT`; `PT::St40TxPacingTest.AlignedTimestampNearUint64MaxDoesNotSendImmediately`, `PT::St40TxPacingTest.AlignedTimestampAtInt64MaxRemainsInFuture` | `KF`, `KR` |
| `tx_ancillary_pacing_required_tai` | the user TAI under `USER_PACING`, or 0 to fall back | data | `FT`; `PT::St40TxPacingTest.TimestampIsIgnoredWithoutUserPacing`, `PT::St40TxPacingTest.MediaClockUserPacingFallsBackToDefaultPacing`, `PT::St40TxPacingTest.ExactZeroTimestamp*` | `St40_rx.frame_user_timestamp`, `St40p.tx_user_pacing_no_epoch_drop`, `NoCtxTest.st40p_*user_pacing*` |
| `tx_ancillary_validate_user_timestamp` | count a user time in the past or too far ahead | data | `FT`; `PT::St40TxPacingTest.FutureValidationBoundaryIsInclusive`, `PT::St40TxPacingTest.TimestampBeyondFutureBoundaryIsPreservedAndFlagged`, `PT::St40TxPacingTest.RepeatedInvalidTimestampsAccumulateWithoutEpochRecovery` | as `pacing_required_tai` |
| `tx_ancillary_calc_epoch` | next epoch: user TAI, next free epoch, resync past the onward limit, or late drop with `notify_frame_late` | data | `FT`, `RT`; `PT::St40TxPacingTest.SteadyStateAdvancesByOneEpoch`, `PT::St40TxPacingTest.Onward*`, `PT::St40TxPacingTest.RepeatedLateFramesAccumulateExactDropsAndCallbacks` | `KF`, `KR`; `St40p.tx_no_epoch_drop` |
| `tx_ancillary_session_sync_pacing` | one PTP and one TSC read give the epoch and both cursors; the media clock snap unless exact or `USER_TIMESTAMP` | data | `FT`, `RT`; `PT::St40TxPacingTest.DefaultPacingSnapsOffTickGateToMediaClock`, `PT::St40TxPacingTest.ExactUserPacingUsesTimestampVerbatim`, `PT::St40TxPacingTest.ExactTimestamp*`, `RG::St40TxRtpGateSnapTest.*` | `KF`, `KR` |
| `tx_ancillary_update_rtp_time_stamp` | RTP timestamp from the cursor or from `USER_TIMESTAMP`; returns its TAI | data | `FT`, `RT`; `RG::St40TxRtpGateSnapTest.*`, `PT::St40TxPacingTest.FrameTaskletUserTimestamp*`, `ME::MultiEssenceUserTimestampSyncTest.*` | `KF`, `KR`; `TxUserTimestampSync.st20_st30_st40_stay_in_sync` |
| `tx_ancillary_session_init_next_meta` | default meta for `get_next_frame`: next epoch, its TAI, the field | data | `FT`; `PP::St40TxPathTest.InterlacedFramesAlternateFields` (the field) | `KF` |
| `tx_ancillary_session_init` | set the slot index | control | none | `K` |
| `tx_ancillary_sessions_tasklet_start` | reset the epoch of each session at scheduler start | control | none | `K`, when the scheduler starts the tasklet |
| `tx_ancillary_pkt_set_udp_hdr` | eth/ipv4/udp of a port, lengths from `pkt_len`, checksum without offload (`st_tx_pkt.h`) | data | `FT`, `RT`; `PP::St40TxPathTest.RedundantTwinMatchesPrimary`, `PP::Paths/St40TxChainTest.RtpRedundantFrameCounts/*`, `FB::Builders/St40TxFmdBuildTest.EmptyFrameSendsZeroItemPacket/*`, `FB::St40TxFmdTest.FullPacketIsFmdHeaderPlusPaddedItem` | `KF`, `KR` |
| `tx_ancillary_pkt_build_fmd` | ST 2110-41 RTP header and one padded data item at an offset, none for a keep-alive | data | `FT`; `FB::Builders/St40TxFmdBuildTest.*`, `FB::St40TxFmdCapacityTest.*`, `FB::St40TxFmdTest.AncMetaIsIgnored`, `FB::St40TxFmdTest.OversizedDataItemAbortsFrame` | the frame level fast metadata cases of `KF` |
| `tx_ancillary_pkt_build_rfc8331` | RFC 8331 RTP header and the ANCs that fit (one in split mode) at an offset | data | `FT`; `PP::St40TxPathTest.Rfc8331PacksAncsWhileTheyFit`, `PP::Paths/St40TxChainTest.SplitFrameSendsOnePacketPerAnc/*`, `PP::Paths/St40TxChainTest.BuildErrorEndsFrameWithEmptyMarkerPacket/*`, `PP::St40TxTestHookTest.NoMarkerAndBadParityPerAnc` | `KF` |
| `tx_ancillary_pkt_build` | no chain: the builder at offset 42, then the P header | data | `FT`; `FB::Builders/St40TxFmdBuildTest.*/NoChain`, `PP::St40TxPathTest.Rfc8331PacksAncsWhileTheyFit` | `KF` with `--tx_no_chain` |
| `tx_ancillary_pkt_build_payload` | chain: the builder at offset 0 of the payload | data | `FT`; `FB::Builders/St40TxFmdBuildTest.*/Chain`, `FB::St40TxFmdCapacityTest.ChainRejectsBufferOneByteShortOfPayload`, `PP::St40TxPathTest.Rfc8331PacksAncsWhileTheyFit` | `KF` |
| `tx_ancillary_frames_count_field` | +1 on the first or the second field counter | data | `FT`, `RT`; `PP::St40TxPathTest.InterlacedFramesAlternateFields`, `PP::St40TxPathTest.Rfc8331NoChainSwapsOnlyFirstPacketOfTimestamp`, `FB::St40TxRtpLevelTest.Rfc8331NoChainSwapsChunkAndCountsField`, `FB::St40TxRtpLevelTest.Rfc8331ChainInterlacedReadsFieldFromHeaderMbuf` | the interlaced cases |
| `tx_ancillary_rtp_pkt_update` | RTP level, no chain: a new timestamp starts a frame and syncs the pacing; new RTP timestamp; P header | data | `RT`; `FB::St40TxRtpLevelTest.*NoChain*`, `FB::Builders/St40TxRtpLevelFmdTest.*/NoChain`, `PP::St40TxPathTest.Rfc8331NoChainSwapsOnlyFirstPacketOfTimestamp` | `KR` with `--tx_no_chain` |
| `tx_ancillary_pkt_build_chain` | the P header mbuf before the payload; at the RTP level as `rtp_pkt_update` plus a chunk swap | data | `FT`, `RT`; `FB::St40TxRtpLevelTest.FmdChainLeavesPacketUntouched`, `FB::St40TxRtpLevelTest.Rfc8331Chain*`, `FB::Builders/St40TxRtpLevelFmdTest.*/Chain`, `PP::St40TxPathTest.RedundantTwinMatchesPrimary` | `KF`, `KR` |
| `tx_ancillary_pkt_build_chain_r` | the R header mbuf with `st_tx_copy_udp_hdr()`, before the payload of P with `st_tx_share_chain()`: one more payload ref | data | `FT`, `RT`; `PP::St40TxPathTest.RedundantTwinMatchesPrimary`, `PP::Paths/St40TxChainTest.RtpRedundantFrameCounts/Chain` | `KF`, `KR` with two ports |
| `tx_ancillary_pkt_send` | `DROP_PKT`, then the dedicated queue or the manager ring; a refused packet waits in `inflight` | data | `FT`, `RT`; `PP::Paths/St40TxSendPathTest.ParkedRGoesFirst/*` | `KF`, `KR`; the queue branch only in `St40_rx.mix_s2` |
| `tx_ancillary_visit_ret` | the one writer of `stat_build_ret_code`; all done | data | `FT`, `RT`; each test that reads `ut_txa_stat_build_ret_code()` | `KF`, `KR` |
| `tx_ancillary_visit_begin` | the P ring room and the inflight retry of each leg, with the codes of the level | data | `FT`, `RT`; `PP::Paths/St40TxSendPathTest.ParkedRGoesFirst/*` | `KF`, `KR` |
| `tx_ancillary_visit_send` | `pkt_send` P, then R; a refused packet records its code, the other leg is still tried | data | `FT`, `RT`; `PP::Paths/St40TxSendPathTest.ParkedRGoesFirst/*` | `KF`, `KR` |
| `tx_ancillary_tsc_wait` | TSC gate on a target with the code of the wait, and the tasklet result while it waits | data | `FT`, `RT`; as `pacing_wait`, `KA::*` | `KF`, `KR` |
| `tx_ancillary_pacing_wait` | `tsc_wait` on the frame cursor | data | `FT`, `RT`; `PP::St40TxPathTest.GateReturnsPendingInsideScheduleWindow`, `PP::St40TxPathTest.GateSendsWhenTargetIsOverOneSecondAhead`, `PT::St40TxPacingTest.ExactTarget*` | `KF`, `KR` |
| `tx_ancillary_pkt_stamp` | mbuf idx and the TSC target it gets, port build, packets and bytes | data | `FT`, `RT`; `PP::Paths/St40TxChainTest.SplitFrameSendsOnePacketPerAnc/*`, `PP::St40TxPathTest.RedundantTwinMatchesPrimary`, `PT::St40TxPacingTest.FrameTaskletUserPacingAlignsFirstPacketTarget` | `KF`, `KR` |
| `tx_ancillary_frame_begin` | take the next app frame and a ref, plan its packets, `ACTIVATE_FRAME`, `SEQ_GAP_PLAN`, USDT | data | `FT`; `PP::St40TxPathTest.FrameInFlightIsNotClaimed`, `PP::St40TxPathTest.PlanAboveOnePacketReportsErrorAfterClaim`, `PP::Paths/St40TxSendPathTest.ParkedRGoesFirst/Frame`, `FB::St40TxFmdTest.TaskletSendsOnePacketDespiteStaleAncMeta` | `KF` |
| `tx_ancillary_frame_sync` | once per frame: user TAI, field count, pacing sync, RTP timestamp, written back to `tc_meta` | data | `FT`; `PT::St40TxPacingTest.FrameTasklet*`, `PT::St40TxPacingTest.*CompletionMetadata`, `PP::St40TxPathTest.InterlacedFramesAlternateFields`, `FB::St40TxFmdTest.FrameAfterOversizedItemReportsRtpTimestampSent` | `KF` |
| `tx_ancillary_frame_build_pkts` | P and R of a frame or a keep-alive, stamped; a build error ends the frame (RFC 8331 with ANC_Count 0), an alloc error gives back the seq | data | `FT`; `PP::Paths/St40TxChainTest.BuildErrorEndsFrameWithEmptyMarkerPacket/*`, `PP::Paths/St40TxChainTest.RAlloc*/*`, `PP::St40TxPathTest.RedundantTwinMatchesPrimary` | `KF` |
| `tx_ancillary_keep_alive_plan` | one PTP and one TSC read: the TSC target and RTP timestamp of the keep-alive `keep_alive_epochs` after the epoch of now | data | `KA::*` | `St40_rx.fmd_keep_alive_fills_trailing_gap` |
| `tx_ancillary_keep_alive_send` | the keep-alive through `frame_build_pkts`, its stat, the next plan, `visit_send` | data | `KA::*` | `St40_rx.fmd_keep_alive_fills_trailing_gap` |
| `tx_ancillary_keep_alive_run` | a visit with no app frame: the frame code, or with `FMD_KEEP_ALIVE` the plan, `tsc_wait` with the frame code, `keep_alive_send` | data | `FT`; `KA::*` | `KF`; `St40_rx.fmd_keep_alive_fills_trailing_gap` |
| `tx_ancillary_keep_alive_first` | a frame waits: with `FMD_KEEP_ALIVE` a keep-alive due before the frame target waits or goes, else the frame result | data | `KA::St40TxFmdKeepAliveTest.KeepAliveGoesBeforeALaterFrame`, `KA::AppTimes/St40TxFmdKeepAliveTimingTest.*` | `KF` |
| `tx_ancillary_frame_run` | one frame level visit: `visit_begin`, `frame_begin` or `keep_alive_run`, `frame_sync`, `pacing_wait` and `keep_alive_first`, `frame_build_pkts`, `keep_alive_plan`, `visit_send`, `frame_end` | data | `FT`; `KA::AppTimes/St40TxFmdKeepAliveTimingTest.*` | `KF` |
| `tx_ancillary_rtp_build_pkts` | the next app packet as P and its R twin, stamped, chain or no chain | data | `RT`; `PP::Paths/St40TxChainTest.RtpRedundantFrameCounts/*`, `PP::St40TxPathTest.Rfc8331NoChainSwapsOnlyFirstPacketOfTimestamp` | `KR` |
| `tx_ancillary_rtp_run` | one RTP level visit: `visit_begin`, `pacing_wait`, `rtp_build_pkts`, `visit_send` | data | `RT` | `KR` |
| `tx_ancillary_sessions_tasklet_handler` | the session tasklet: each session, code to 0, dispatch by type, time it | data | `FT`, `RT` | `KF`, `KR` |
| `tx_ancillary_sessions_mgr_uinit_hw` | free the manager ring and the shared queue of a port | control | none | `K`, at the last free on the scheduler |
| `tx_ancillary_sessions_mgr_init_hw` | shared queue and manager ring of a port, once | control | none | `K` |
| `tx_ancillary_session_sq_flush_port` | push pad mbufs through the manager ring to flush the shared queue | control | none | `K` freed while the transmitter runs with mbufs in use |
| `tx_ancillary_session_flush` | at free, flush the shared queue while a session pool has mbufs in use | control | none | as `sq_flush_port` |
| `tx_ancillary_session_mempool_free` | free the header and chain pools, not the mono pool | control | none | `K` |
| `tx_ancillary_session_has_chain_buf` | does every port support multi-segment TX | control | none | `K` |
| `tx_ancillary_session_mempool_n` | the mbufs of a pool on a port: a descriptor each and the manager ring, or on a deep port the share of the port, and the RTP ring | control | `PS::St40TxPoolSizeTest.*`, `PS::St40TxPoolBoundTest.*` | `K` |
| `tx_ancillary_session_mempool_init` | header pool per port and the chain pool, sized by `mempool_n`, or the mono pool | control | `PS::St40TxPoolStallTest.TheProductionPoolsSeeTheRefusedBurstFirst` | `K` |
| `tx_ancillary_session_init_rtp` | the app packet ring, `rtp_ring_size` | control | none | `KR`; `St40_tx.create_expect_fail_ring_sz` |
| `tx_ancillary_session_uinit_sw` | free inflight, packet ring, pools and frames | control | none | `K` |
| `tx_ancillary_session_init_sw` | pools, then the packet ring or the frame slots | control | none | `K` |
| `tx_ancillary_session_uinit_queue` | flush and release the dedicated queues | control | none | `St40_rx.mix_s2` |
| `tx_ancillary_session_init_queue` | a dedicated queue per port | control | none | `St40_rx.mix_s2` |
| `tx_ancillary_session_uinit` | `uinit_queue`, then `uinit_sw` | control | none | `K` |
| `tx_ancillary_session_attach` | fill the session from the ops: ports, flags, queues, chain choice, `max_pkt_len`, pacing, headers, seq, ext seq and RTP time to their start, pools | control | none | `K` |
| `tx_ancillary_session_stat` | dump and restart the period stats, the keep-alives too | control | none | `K` at free |
| `tx_ancillary_session_detach` | stat, uinit, one transmitter client less | control | none | `K` |
| `tx_ancillary_session_update_dst` | new destination of each port and `init_hdr`; the seq goes on (ST 2110-41:2024 §5.2) | control | `UD::St40TxUpdateDestinationTest.SeqContinuesAfterUpdate` | `St40_tx.update_dest_rtp` |
| `tx_ancillary_sessions_mgr_update_dst` | `update_dst` under the slot lock | control | none | `St40_tx.update_dest_rtp` |
| `st_tx_ancillary_sessions_stat` | the periodic stat callback of the manager | control | none | cases that run longer than one stat period |
| `tx_ancillary_sessions_mgr_init` | layout build checks, slot locks, the session tasklet and the stat callback | control | none | `K` |
| `tx_ancillary_sessions_mgr_attach` | free slot, allocate and attach a session | control | none | `K` |
| `tx_ancillary_sessions_mgr_detach` | detach and free a session under its slot lock | control | none | `K` |
| `tx_ancillary_sessions_mgr_update` | recompute `max_idx` | control | none | `K` |
| `tx_ancillary_sessions_mgr_uinit` | stop the stat and the tasklet, detach what is left, free the hardware | control | none | `K`, at the last free on the scheduler |
| `tx_ancillary_ops_prune_down_ports` | remove the down ports from the ops; -EIO if every port is down | control | none | `K`; `St40_tx.create_expect_fail`; no case has a down port |
| `tx_ancillary_ops_check` | validate the ops; `FMD_KEEP_ALIVE` only with `FAST_METADATA` at the frame level | control | `FB::*OpsCheck*`, `KA::*OpsCheck*` | `K`; it rejects in `St40_tx.create_expect_fail*`, `St40_tx.fmd_create_expect_fail_*`, `St40p.fmd_create_expect_fail_*` |
| `st_tx_anc_init` | the manager and the transmitter of a scheduler, once | control | none | `K` |
| `st_tx_ancillary_sessions_sch_uinit` | free the transmitter and the manager of a scheduler | control | none | `K`, at the last free on the scheduler |
| `st40_tx_create` | public create | control | none | `K` |
| `st40_tx_get_mbuf` | RTP level: app mbuf from the P header pool (RTP at 42) or the chain pool (at 0) | data, app thread | none | `KR` |
| `st40_tx_put_mbuf` | RTP level: check the length, add 42 without chain, queue on `packet_ring` | data, app thread | none | `KR` |
| `st40_tx_update_destination` | public destination update | control | none | `St40_tx.update_dest_rtp` |
| `st40_tx_free` | public free | control | none | `K` |
| `st40_tx_get_framebuffer` | address of a frame slot | control | none | `KF`; `St40_tx.get_framebuffer*` |
| `st40_tx_get_session_stats` | copy the stats under the slot lock | control | none | `St40_tx.fmd_frame_oversize_aborted`, the `St40_rx.fmd_*` streaming cases, `St40p.redundant_stats`, `St40p.tx_no_epoch_drop`, `St40p.tx_user_pacing_no_epoch_drop` |
| `st40_tx_reset_session_stats` | zero the stats | control | none | none |

`tests/acceptance/mtl_engine/tests/test_rxtxapp_config.py::test_fast_metadata_rejection_markers_are_the_lib_errors` reads this file and checks two `ops_check` error strings: the reserved DIT and the static payload type. Do not change them.
`st40_tx_get_mbuf()` and `st40_tx_put_mbuf()` have no unit test, but `ut_txa_put_app_rtp()` in the harness copies their pool and offset rule.

## Known defects kept on purpose

The session keeps these. Each item has one name, and a comment of the code or of a test gives that name in quotes. For items 1 to 6, 10 and 11 a test pins the present behavior, and the fix of the defect changes that test.

1. **The field count reads the header mbuf** (chain RTP level, interlaced RFC 8331). `pkt_build_chain` reads F at offset 42 of the header mbuf, where only stale bytes are, and swaps them in place. Only the field counters are wrong: the 42-byte `data_len` keeps those bytes off the wire. `FB::St40TxRtpLevelTest.Rfc8331ChainInterlacedReadsFieldFromHeaderMbuf`.
2. **R counts no frames** (chain RTP level, redundant). Only P goes through `pkt_build_chain` and its new-timestamp block. `PP::Paths/St40TxChainTest.RtpRedundantFrameCounts/Chain`.
3. **The first chunk is swapped once per timestamp** (no chain RTP level RFC 8331). `rtp_pkt_update` swaps the anc_count and F chunk to network order only on the first packet of a new timestamp, and only when interlaced.
   Chain swaps every packet, so chain and no chain put different bytes on the wire.
   With `--tx_no_chain`, `St40_rx.mix_s2` and `St40_rx.rtp_fps50_fps59_94_digest` fail for this reason, before and after the refactor: RX reads anc_count 0.
   `PP::St40TxPathTest.Rfc8331NoChainSwapsOnlyFirstPacketOfTimestamp`.
4. **The R inflight retry reports the P code** (RTP level). `tx_ancillary_rtp_codes` gives R `-STI_RTP_INFLIGHT_ENQUEUE_FAIL`; `-STI_RTP_INFLIGHT_R_ENQUEUE_FAIL` is not used. `PP::Paths/St40TxSendPathTest.ParkedRGoesFirst/Rtp`.
5. **No R mbuf at the RTP level: the app packet is lost.** `rtp_build_pkts` frees the app packet, and without chain the P stats already count it.
   The frame level keeps the frame claimed and gives back the seq, so the next tick sends the frame with the same seq.
   `PP::Paths/St40TxChainTest.RtpRAllocFailureSendsNothing/*`.
6. **The RFC 8331 packet plan.** Without split, `frame_begin` plans `total_udw * 10 / 8` bytes, which leaves out the ANC headers, checksum and padding.
   A frame planned as one packet can lose its last ANCs with no error, for example 19 of 20 ANCs of 50 UDW (`PP::St40TxPathTest.Rfc8331PacksAncsWhileTheyFit`).
   A plan above one packet sets `-STI_FRAME_APP_ERR_TX_FRAME` but keeps the frame claimed, and the next ticks send it in that many packets (`PP::St40TxPathTest.PlanAboveOnePacketReportsErrorAfterClaim` pins the first tick).
7. **`update_dst` defaults.** Without a UDP port it uses 30000 + 2 × idx, where attach uses 10200 + 2 × idx, and it ignores the random source port option. No test.
8. **`sessions_mgr_uinit` locks itself.** For a session still attached, it takes the slot lock with `get`, then `sessions_mgr_detach` takes the same lock again, so the thread deadlocks. No case reaches it.
9. **Dead control plane branches.** A new session has no pools, so the "use previous mempool" branches of `mempool_init` cannot run, and the first `mempool_free` of `init_sw` has nothing to free. No test.
10. **Split mode spacing.** With `ST40_TX_FLAG_SPLIT_ANC_BY_PKT` the packets of a frame are `frame_time / total_pkts` apart, so packet 1 of 2 ANCs at 59.94 fps leaves 8.34 ms after T_FST.
    The CTM limit is T_TRANSMIT(j) ≤ T_FST + T_EPO(j) + 1 ms (ST 2110-40:2023 §6.5, p10), and the LLTM limit is tighter, T_D = 8 / (FrameRate × TotalLines) (§6.4, p9).
    `PP::Paths/St40TxChainTest.SplitFrameSendsOnePacketPerAnc/*`.
11. **The first packet of a timestamp goes a frame early** (RTP level). The gate runs on the cursor of the previous timestamp before the dequeue, so when the app is ahead (RxTxApp fills the 16 entries of the ring), the first packet of each timestamp leaves when the previous target passes, up to one frame before its own target.
    ST 2110-40:2023 §6.5 (p10): senders "shall not transmit RTP packets earlier than one frame period before the requirement above", and §6.4 (p9) says the same for the LLTM.
    `PP::St40TxPathTest.RtpFirstPacketOfTimestampGoesAtPreviousCursor`.
