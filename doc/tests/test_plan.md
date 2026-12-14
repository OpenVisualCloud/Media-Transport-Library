# MTL test plan

This plan lists the features of the Media Transport Library (MTL) to test. For each feature, it gives the priority, the test cases that cover the feature now, and a status sign. The features, the priorities, and the "tested?" values come from the feature list of the MTL team.

Snapshot: 2026-12-14.

## The tiers

| Tier | What it runs | Guide |
| --- | --- | --- |
| Unit | `UnitTest`: the library code in one process, with no NIC | [unit.md](unit.md) |
| Integration | `KahawaiTest`: the public API on real VFs or PFs of one host | [integration.md](integration.md) |
| Acceptance | pytest in `tests/acceptance/`: RxTxApp, FFmpeg, and GStreamer on one or two hosts | [acceptance.md](acceptance.md) |
| Fuzz | the packet parsers with random input | [fuzz.md](fuzz.md) |

The other tiers are in the [test overview](README.md). The plan maps the unit, integration, and acceptance cases to the features. The fuzz tier tests the parsers, not a feature of the list, so the plan does not count it.

How the plan counts the cases:

- Unit: the number of `UnitTest` cases in the listed suites. The plan does not map `FfmpegPluginUnitTest`.
- Integration: the number of `KahawaiTest` cases. A case that also runs on the kernel socket (`kernel_lo`) counts one time.
- Acceptance: the number of collected pytest IDs. The count does not include an ID with a skip mark, or an ID that the test body always skips (for example the H264_CBR IDs with a 10-bit source).
- An acceptance case checks the wire with EBU LIST only when the test configuration turns on compliance. Without it, the case checks the frames, the frame rate, or the log.

## Status signs

| Sign | Name | Rule |
| --- | --- | --- |
| ✅ | covered | At least one integration or acceptance case checks the feature. |
| 🟡 | partly | Only unit cases test the feature, or the feature list says "partially", or the cases cover only some APIs or values. |
| ❌ | not covered | No case tests the feature. |
| ❔ | to define | The feature list says "to be defined" for the row, or the priority is "p?". |

The sign comes from the cases that this plan found. The column "Feature list" gives the "tested?" value of the feature list. When the two do not agree, the sign follows the found cases, the column "Note" says "differs", and the feature block gives the reason.

## Coverage

```mermaid
pie showData
    title Coverage of the 46 features
    "Covered" : 21
    "Partly" : 18
    "Not covered" : 4
    "To define" : 3
```

| Sign | Features |
| --- | --- |
| ✅ covered | 21 |
| 🟡 partly | 18 |
| ❌ not covered | 4 |
| ❔ to define | 3 |
| Total | 46 |

## Summary

| Feature | Area | Priority | Unit | Integration | Acceptance | Sign | Feature list | Note |
| --- | --- | --- | ---: | ---: | ---: | --- | --- | --- |
| [pacing mechanism](#pacing_way-pacing-mechanism) | instance | p0 | 634 | 12 | 32 | 🟡 | no | differs |
| [VF vs PF](#port_vf_pf-vf-vs-pf) | instance | p-1 | 0 | 2 | 5 | 🟡 | no | differs |
| [PTP](#ptp_enable-ptp) | instance | p-1 | 45 | 4 | 12 | 🟡 | no | differs |
| [test max num of ports](#max_ports-test-max-num-of-ports) | instance | p3 | 1 | 1 | 9 | 🟡 | no | differs |
| [Pacing](#st2110_pacing_type-pacing) | common pipeline | p2 | 65 | 19 | 27 | ✅ | no | differs |
| [redundant](#redundant_2022_7-redundant) | common pipeline | p0 | 104 | 7 | 79 | ✅ | no | differs |
| [destination MAC](#user_mac-destination-mac) | common pipeline | p2 | 0 | 0 | 0 | ❌ | no |  |
| [source IP](#rx_source_filter-source-ip) | common pipeline | p2 | 0 | 0 | 0 | ❌ | no |  |
| [User pacing](#user_pacing-user-pacing) | common pipeline | p0 | 45 | 25 | 6 | ✅ | no | differs |
| [User timestamp](#user_timestamp-user-timestamp) | common pipeline | p0 | 17 | 5 | 0 | ✅ | no | differs |
| [static pad - this is turned off](#enable_static_pad_p-static-pad---this-is-turned-off) | common pipeline | p4 | 1 | 0 | 0 | 🟡 | no | differs |
| [lost packets simulation](#simulate_pkt_loss-lost-packets-simulation) | common pipeline | p1 | 2 | 7 | 4 | ✅ | no | differs |
| [Force NUMA](#force_numa-force-numa) | common pipeline | p4 | 2 | 4 | 0 | 🟡 | no | differs |
| [DATA_PATH_ONLY](#data_path_only-data_path_only) | common pipeline | p4 | 2 | 6 | 0 | 🟡 | no | differs |
| [performance: sessions per core w/ mem monitoring](#perf_sessions_per_core-performance-sessions-per-core-w-mem-monitoring) | common pipeline | p1 | 25 | 2 | 196 | 🟡 | no | differs |
| [fps](#video_fps-fps) | video | p0 | 18 | 20 | 151 | ✅ | yes |  |
| [format](#video_format-format) | video | p0 | 125 | 26 | 99 | ✅ | yes |  |
| [resolution](#video_resolution-resolution) | video | p0 | 0 | 14 | 105 | ✅ | yes |  |
| [plugins](#video_plugins-plugins) | video | p2 | 7 | 19 | 6 | ✅ | no (not sure) | differs |
| [session migration](#session_migrate-session-migration) | video | p3 | 14 | 1 | 0 | 🟡 | no | differs |
| [interlaced](#video_interlaced-interlaced) | video | p0 | 24 | 11 | 16 | ✅ | yes, stream not checked |  |
| [Ext frame](#ext_frame-ext-frame) | video | p1 | 16 | 16 | 69 | ✅ | no | differs |
| [Vsync + callback](#vsync_callback-vsync--callback) | video | p3 | 0 | 28 | 0 | ✅ | no | differs |
| [RTCP](#rtcp-rtcp) | video | p3 | 51 | 7 | 3 | 🟡 | no | differs |
| [RTP_TIMESTAMP_FIRST_PKT](#rtp_timestamp_first_pkt-rtp_timestamp_first_pkt) | video | p3 | 0 | 0 | 0 | ❌ | no |  |
| [RTP_TIMESTAMP_EPOCH](#rtp_timestamp_epoch-rtp_timestamp_epoch) | video | p3 | 2 | 0 | 0 | 🟡 | no | differs |
| [tx Disable bulk](#disable_bulk-tx-disable-bulk) | video | p1 | 1 | 0 | 0 | 🟡 | no | differs |
| [rx burst size](#rx_burst_size-rx-burst-size) | video | p1 | 0 | 0 | 0 | ❌ | no |  |
| [RECEIVE_INCOMPLETE_FRAME](#receive_incomplete_frame-receive_incomplete_frame) | video | p1 | 5 | 3 | 0 | ✅ | no | differs |
| [TIMING PARSER STAT + META](#timing_parser-timing-parser-stat--meta) | video | p2 | 14 | 7 | 11 | ✅ | no | differs |
| [packing](#st20_packing-packing) | st20 | p0 | 182 | 9 | 27 | 🟡 | partially, stream not checked |  |
| [offloads](#st20_offloads-offloads) | st20 | p3 | 102 | 7 | 52 | ✅ | no | differs |
| [AUTO_DETECT](#auto_detect-auto_detect) | st20 | p3 | 9 | 6 | 1 | ✅ | no | differs |
| [USE_MULTI_THREADS](#use_multi_threads-use_multi_threads) | st20 | p1 | 1 | 0 | 0 | 🟡 | no | differs |
| [jpegxs plugin](#st22_jpegxs_plugin-jpegxs-plugin) | st22 | p? | 0 | 0 | 49 | ❔ | unknown |  |
| [Encoder and decoder interfaces. sync and async](#st22_codec_api-encoder-and-decoder-interfaces-sync-and-async) | st22 | p? | 26 | 14 | 2 | ❔ | no |  |
| [DISABLE_BOXES](#disable_boxes-disable_boxes) | st22 | p4 | 11 | 2 | 0 | 🟡 | no | differs |
| [quality](#st22_quality-quality) | st22 | not set | 0 | 0 | 3 | ✅ | yes |  |
| [sampling](#st30_sampling-sampling) | st30 | p0 | 1 | 7 | 42 | ✅ | yes |  |
| [format](#st30_format-format) | st30 | p0 | 4 | 8 | 36 | ✅ | yes |  |
| [packet time](#st30_ptime-packet-time) | st30 | p0 | 11 | 7 | 51 | ✅ | yes |  |
| [channel](#st30_channels-channel) | st30 | p0 | 0 | 5 | 107 | ✅ | yes |  |
| [DEDICATE_QUEUE](#dedicate_queue-dedicate_queue) | st30 | p1 | 12 | 2 | 0 | 🟡 | no | differs |
| [framebuff_cnt](#st30_framebuff_cnt-framebuff_cnt) | st30 | p0 | 1 | 2 | 0 | 🟡 | no | differs |
| [framebuff_size](#st30_framebuff_size-framebuff_size) | st30 | p0 | 0 | 8 | 0 | 🟡 | no | differs |
| [To be defined](#st40-to-be-defined) | st40 | not set | 337 | 61 | 108 | ❔ | - |  |

## Instance

### PACING_WAY: pacing mechanism

🟡 partly | Priority: p0 | Feature list: no (differs)

Found: The ST 2110-20 cases select each pacing way: RL, TSC, TSC narrow, TSN, PTP, BE, and auto. They also check the pacing way that MTL uses. One ST 2110-30 integration case runs AUTO, TSC, and RL.

Gap: No case selects the pacing way of an ST 2110-40 session. TSN runs only on the PF setup of an E830 and on a NIC with TxPP.

<details><summary>Cases: 634 unit, 12 integration, 32 acceptance</summary>

Unit (634):

- `MtDevPacingTest` (28)
- `Ways/St20TxTrsPacingWays` (44)
- `WaysAndNics/St20TxTrsFuzz` (21)
- `Ways/St20TxNonRlUntouched` (15)
- `NonRl/St20TxFrameStampWayTest` (5)
- `Ways/St20TxSessionVisitExplicitWayTest` (30)
- `St20TxBePacing` (1)
- `LinkSpeed/MtDevTxFlushTsnTest` (2)
- `MtlInitParams` (4, cases with "Tsn")
- `St30TxPacingTest` (2, cases with "ExplicitRl")
- `NbTxDesc/St30TxRlProfilingTest` (2)
- `St30TxRlPadsTest` (1)
- 47 suites `St20TxRl*` (479):
  `Fence/St20TxRlReleaseSlotWriter`, `FieldsAnd16Bit/St20TxRlTrainPadTest`, `Formats/St20TxRlQueueAhead`, `Formats/St20TxRlStallContract`, `Formats/St20TxRlTrainPadTest`, `Formats/St20TxRlVrxDetectBudget`, `Formats/St20TxRlVrxDetectWire`, `Formats/St20TxRlVrxFaults`, `GpmSl/St20TxRlTrainLineTailTest`,
  `NbTxDesc/St20TxRlTrainingTest`, `Peers/St20TxRlReleaseNested`, `Refused/St20TxRlReleaseScan`, `Rows/St20TxRlVrxFaultRows`, `Sessions/St20TxRlIdleCost`, `Sessions/St20TxRlReleaseSlotScan`, `St20TxRlAbsorb`, `St20TxRlAnchor`, `St20TxRlCachedPacingTest`, `St20TxRlCatchUpBound`, `St20TxRlDrainModel`, `St20TxRlDrainStream`,
  `St20TxRlFastClockTest`, `St20TxRlLinkUpTest`, `St20TxRlModelTest`, `St20TxRlPadSizeTest`, `St20TxRlPlanArming`, `St20TxRlPlanTest`, `St20TxRlPreTrainTest`, `St20TxRlReclaim`, `St20TxRlRelease`, `St20TxRlReleaseLeave`, `St20TxRlReleaseLocked`, `St20TxRlReleaseRefused`, `St20TxRlReleaseSlot`, `St20TxRlReleaseSt22`, `St20TxRlTail`,
  `St20TxRlTrainingFallbackTest`, `St20TxRlTrainingTest`, `St20TxRlVrxDetectBudgetBelowZero`, `St20TxRlVrxDetectPkt0`, `St20TxRlVrxDetectSession`, `St20TxRlVrxDetectSnap`, `St20TxRlVrxDetectSt22`, `St20TxRlVrxDetectStream`, `St20TxRlWarmUpTest`, `Stamps/St20TxRlVrxDetectStale`, `WholePkts/St20TxRlTrainPadTest`

Integration (12):

- `NoCtxTest.init_mode_pacing_tsc_iova_pa_st20p_timeout`
- `NoCtxTest.init_mode_pacing_tsc_va_rss_l3_l4_multi_src`
- `NoCtxTest.st20p_tsc_pacing_after_rl_process_full_fps`
- `NoCtxTest.st20p_tx_epoch_onward_recovers_after_ptp_step_tsc_pacing`
- `NoCtxTest.init_mode_pacing_rl_va_rss_l3_l4_multi_src`
- `NoCtxTest.init_mode_pacing_be_rss_l3`
- `NoCtxTest.st20p_tx_epoch_onward_recovers_after_ptp_step_pf_tsn_pacing` (PF, e830_pf)
- `NoCtxTest.st20p_tx_packets_are_spread_over_frame_pf_tsn_pacing` (PF, e830_pf)
- `NoCtxTest.st20p_redundant_1080p59_s8_equal_vrx_margin`
- `NoCtxTest.st20p_rl_staged_overload_is_loud`
- `St30_rx.rtp_digest_sub_ms_ptime_mix_s2`
- `St30_tx.audio_pacing_ways`

Acceptance (32), in `tests/acceptance/tests/`:

- `single/st20p/test_pacing_way.py::test_st20p_pacing_way_load` (10): rl and tsc at 720p59 to 4320p29
- `single/st20p/test_pacing_way.py::test_st20p_pacing_way_auto` (3): auto at 1080p59, 2160p59, 2160p119
- `single/st20p/test_pacing_way.py::test_st20p_pacing_way_phc` (6): ptp and tsn (tsn needs TxPP)
- `single/st20p/test_pacing_way.py::test_st20p_pacing_way_x_pacing` (9): rl, tsc, tsc_narrow x narrow, wide, linear
- `single/st20p/test_pacing_way.py::test_st20p_pacing_way_sd_downgrade` (1): 576i50: RL falls back to TSC
- `single/st20p/test_pacing_way.py::test_st20p_pacing_way_tsn_rejected_without_txpp` (1): E810: tsn is refused
- `single/backends/test_backends.py::test_backend_pf` (2): rl and tsc on two PFs

</details>

[Back to the summary](#summary)

### PORT_VF_PF: VF vs PF

🟡 partly | Priority: p-1 | Feature list: no (differs)

Test need: Run a subset of the tests on a VF and on a PF.

Found: The two integration cases run only on the setup pf_pair (KahawaiTest --nic=e830_pf).

Gap: Only 7 cases run on a PF. No defined subset runs on both a VF and a PF.

<details><summary>Cases: 0 unit, 2 integration, 5 acceptance</summary>

Integration (2):

- `NoCtxTest.st20p_tx_epoch_onward_recovers_after_ptp_step_pf_tsn_pacing` (PF, e830_pf)
- `NoCtxTest.st20p_tx_packets_are_spread_over_frame_pf_tsn_pacing` (PF, e830_pf)

Acceptance (5), in `tests/acceptance/tests/`:

- `single/backends/test_backends.py::test_backend_pf` (2): PF to PF, rl and tsc
- `single/ptp/st20_interfaces_mix/test_st20_interfaces_mix_refactored.py::test_st20_interfaces_mix_refactored` (3): PF TX to VF RX, 720p, 1080p, 4K (xfail)

Related, not counted:

- All other integration cases run on VFs: the setups vf_pair and cross_pf_quad.
- Most acceptance cases take VFs from the topology (interface_type VF).

</details>

[Back to the summary](#summary)

### PTP_ENABLE: PTP

🟡 partly | Priority: p-1 | Feature list: no (differs)

Test need: Check the PTP log lines of each test that uses the built-in PTP. Also test PTP under load (p2).

Found: Integration checks the PTP time API, the hardware PTP clock, and the epoch recovery after a PTP step.

Gap: No case checks the PTP sync state in the log. No case runs PTP under load.

<details><summary>Cases: 45 unit, 4 integration, 12 acceptance</summary>

Unit (45):

- `PiServoTest` (7)
- `PtpAdjustDeltaTest` (3)
- `PtpUserSyncTest` (7)
- `PtpDeltaMathTest` (6)
- `PtpT3Test` (4)
- `PtpT3NoTxTimestampTest` (2)
- `PtpHeaderBounds` (1)
- `PtpRxqBounds` (3)
- `Type/PtpParseBounds` (6)
- `CniPtpBounds` (6)

Integration (4):

- `Misc.ptp`
- `NoCtxTest.init_mode_hw_ptp_clock`
- `NoCtxTest.st20p_tx_epoch_onward_recovers_after_ptp_step_pf_tsn_pacing` (PF, e830_pf)
- `NoCtxTest.st20p_tx_epoch_onward_recovers_after_ptp_step_tsc_pacing`

Acceptance (12), in `tests/acceptance/tests/`:

- `single/st20p/test_pacing_way.py::test_st20p_pacing_way_phc` (6): built-in PTP, ptp and tsn pacing
- `single/ptp/st20_interfaces_mix/test_st20_interfaces_mix_refactored.py::test_st20_interfaces_mix_refactored` (6): built-in PTP, VF only and PF TX to VF RX (xfail)

</details>

[Back to the summary](#summary)

### MAX_PORTS: test max num of ports

🟡 partly | Priority: p3 | Feature list: no (differs)

Found: The integration case checks that mtl_init refuses an out-of-range num_ports.

Gap: The 8-port cases (MTL_PORT_MAX) measure performance. When no session starts, the case reports 0 sessions and does not fail.

<details><summary>Cases: 1 unit, 1 integration, 9 acceptance</summary>

Unit (1):

- `MtlInitParams` (1, cases with "MorePortsThanMtlPortMax")

Integration (1):

- `Main.init_expect_fail`

Acceptance (9), in `tests/acceptance/tests/`:

- `single/performance/test_4tx_4rx_4nics_8ports.py::test_perf_4tx_4rx_4nics_8ports` (9): 8 VF ports on 4 NICs, 1080p to 4320p

</details>

[Back to the summary](#summary)

## Common pipeline

### ST2110_PACING_TYPE: Pacing

✅ covered | Priority: p2 | Feature list: no (differs)

Feature list note: Only the gapped mode works. The linear mode does not work.

Found: Integration checks the frame start on NIC RX timestamps and the ST 2110-21 narrow thresholds. Acceptance runs the linear mode in 9 IDs, and these IDs expect a pass. This does not agree with the feature list note.

<details><summary>Cases: 65 unit, 19 integration, 27 acceptance</summary>

Unit (65):

- `Formats/St20TxRlVrxFaults` (45)
- `Rows/St20TxRlVrxFaultRows` (6)
- `Formats/St20TxRlVrxDetectWire` (8)
- `St20TxPreFillSnap` (5)
- `St20TxRlPlanTest` (1, cases with "WidePacing")

Integration (19):

- `NoCtxTest.st20p_default_timestamps`
- `NoCtxTest.st20p_default_timestamps_1080p59_94`
- `NoCtxTest.st20p_default_timestamps_1080p60`
- `NoCtxTest.st20p_default_timestamps_2160p59_94`
- `NoCtxTest.st20p_default_timestamps_480p59_94`
- `NoCtxTest.st20p_default_timestamps_576p50`
- `NoCtxTest.st20p_default_timestamps_720p25`
- `NoCtxTest.st20p_default_timestamps_720p50`
- `NoCtxTest.st20p_default_timestamps_720p59_94`
- `NoCtxTest.st20p_exact_user_pacing`
- `NoCtxTest.st20p_redundant_1080p59_s8_equal_vrx_margin`
- `NoCtxTest.st20p_rl_staged_overload_is_loud`
- `NoCtxTest.st20p_user_pacing`
- `NoCtxTest.st20p_user_pacing_interlaced`
- `NoCtxTest.st20p_user_pacing_offset_jitter`
- `St20p.query_params` (also kernel_lo)
- `St20_tx.query_params`
- `St20p.rx_timing_parser_critical` (also kernel_lo)
- `St20_rx.timing_parser_critical`

Acceptance (27), in `tests/acceptance/tests/`:

- `single/st20p/test_pacing.py::test_st20p_pacing` (9): narrow, wide, linear at 1080p59, 2160p59, 2160p119
- `dual/st20p/pacing/test_pacing.py::test_pacing_dual` (9): narrow, wide, linear at 720p, 1080p, 4K
- `single/st20p/test_pacing_way.py::test_st20p_pacing_way_x_pacing` (9): narrow, wide, linear x rl, tsc, tsc_narrow

</details>

[Back to the summary](#summary)

### REDUNDANT_2022_7: redundant

✅ covered | Priority: p0 | Feature list: no (differs)

Test need: Simulate packet loss on one path and a delay between the two paths.

Found: Integration delays the redundant path by 10 ms, drops even and odd packets on the two paths, and stops the primary path (failover).

<details><summary>Cases: 104 unit, 7 integration, 79 acceptance</summary>

Unit (104):

- `St20RxRedundancyTest` (21)
- `St20RxRedundancyWideTest` (6)
- `St30RxRedundancyTest` (14)
- `St40RxRedundancyTest` (25)
- `St30TxRedundantAllocTest` (2)
- `St40TxRedundantAllocTest` (2)
- `Frames/St20TxRedundantLegTest` (6)
- `Rules/RxRedundantIpTest` (25)
- `St20RxDmaRedundantTest` (1)
- `St20pRxPktConvertRedundantTest` (2)

Integration (7):

- `St20p.redundant_stats`
- `St30p.redundant_stats`
- `St40p.redundant_stats`
- `NoCtxTest.st20p_redundant_1080p59_s8_equal_vrx_margin`
- `NoCtxTest.st20p_redundant_latency_drops_even_odd`
- `NoCtxTest.st30p_redundant_latency`
- `NoCtxTest.st30p_redundant_latency2`

Acceptance (79), in `tests/acceptance/tests/`:

- `single/st20p/test_redundant.py::test_st20p_redundant` (1): st20p, 1080p59, two paths
- `single/st22p/test_redundant.py::test_st22p_redundant` (1): st22p JPEG-XS, two paths
- `single/gstreamer/anc_format/test_anc_format.py::test_st40p_redundant_progressive` (1): st40p, two paths
- `single/gstreamer/anc_format/test_anc_format.py::test_st40p_redundant_progressive_gap` (1): st40p, sequence gaps on one path
- `single/gstreamer/anc_format/test_anc_format.py::test_st40p_redundant_progressive_split` (1): st40p split ANC, two paths
- `single/gstreamer/anc_format/test_anc_format.py::test_st40p_redundant_progressive_split_gap` (1): st40p split ANC, sequence gaps
- `single/gstreamer/anc_format/test_anc_format.py::test_st40i_redundant_split` (1): interlaced st40p split ANC
- `single/gstreamer/anc_format/test_anc_format.py::test_st40i_redundant_split_gap` (1): interlaced st40p split ANC, sequence gaps
- `dual/performance/test_vf_perf_dualhost.py::test_tx_redundant` (24): capacity sweep, TX
- `dual/performance/test_vf_perf_dualhost.py::test_rx_redundant` (47): capacity sweep, RX, with and without DMA

</details>

[Back to the summary](#summary)

### USER_MAC: destination MAC

❌ not covered | Priority: p2 | Feature list: no

Gap: No case tests the feature.

<details><summary>Cases: 0 unit, 0 integration, 0 acceptance</summary>

Related, not counted:

- The companion TX of the dual-host RX performance cases sets the destination MAC (--p_tx_dst_mac) to skip ARP. No case checks the MAC.
- Unit harnesses set ST20_TX_FLAG_USER_P_MAC and ST40_TX_FLAG_USER_P_MAC only to build a header without ARP.

</details>

[Back to the summary](#summary)

### RX_SOURCE_FILTER: source IP

❌ not covered | Priority: p2 | Feature list: no

Feature list note: MTL does not filter the received data by the source IP address.

Gap: No case tests the feature.

<details><summary>Cases: 0 unit, 0 integration, 0 acceptance</summary>

Related, not counted:

- The public API has mcast_sip_addr (a source-specific multicast filter) for each RX session type. No case sets it.
- The UPDATE_SOURCE integration cases change the RX address. They do not filter by source IP.

</details>

[Back to the summary](#summary)

### USER_PACING: User pacing

✅ covered | Priority: p0 | Feature list: no (differs)

Test need: Test the lip sync of video, audio, and ANC sessions that use user pacing.

Found: TxUserTimestampSync.st20_st30_st40_stay_in_sync checks that video, audio, and ANC stay in sync (lip sync).

<details><summary>Cases: 45 unit, 25 integration, 6 acceptance</summary>

Unit (45):

- `St20TxRtpUserPacingTest` (18)
- `St20TxSyncPacingTest` (8, cases with "UserPacing")
- `St30TxPacingTest` (4, cases with "UserPacing")
- `St40TxPacingTest` (6, cases with "UserPacing")
- `FractionalPacketTimes/St30TxExactEpochTest` (5, cases with "UserPacing")
- `St20TxRtpGateSnapTest` (4, cases with "ExactUserPacing")

Integration (25):

- `NoCtxTest.st20_tx_tasklet_sleep_idle_peer`
- `NoCtxTest.st20p_redundant_latency_drops_even_odd`
- `NoCtxTest.st20p_user_pacing`
- `NoCtxTest.st20p_user_pacing_interlaced`
- `NoCtxTest.st20p_user_pacing_offset_jitter`
- `NoCtxTest.st30p_redundant_latency`
- `NoCtxTest.st30p_redundant_latency2`
- `NoCtxTest.st30p_user_pacing`
- `NoCtxTest.st40p_user_pacing`
- `NoCtxTest.st40p_user_pacing_59fps`
- `NoCtxTest.st40p_user_pacing_offset_jitter`
- `St20_tx.rtp_exact_user_pacing_repeatable`
- `St20_tx.tx_user_pacing`
- `St20p.tx_user_pacing_no_epoch_drop` (also kernel_lo)
- `St22_tx.put_mbuf_validation`
- `St22_tx.rtp_user_pacing_nearest_epoch`
- `St22_tx.tx_user_pacing`
- `St22p.tx_drop_when_late`
- `St30_rx.frame_user_timestamp`
- `St30p.tx_user_pacing_no_epoch_drop`
- `St40_rx.frame_user_timestamp`
- `St40p.tx_user_pacing_no_epoch_drop`
- `NoCtxTest.st20p_exact_user_pacing`
- `NoCtxTest.st40p_exact_user_pacing`
- `TxUserTimestampSync.st20_st30_st40_stay_in_sync`

Acceptance (6), in `tests/acceptance/tests/`:

- `single/st20/test_rtp_user_pacing.py::test_st20_rtp_user_pacing` (2): RTP level, user_pacing and exact_user_pacing
- `single/st20p/test_drop_when_late.py::test_st20p_drop_when_late` (4): user pacing 2 s late at 25, 30, 50, 60 fps

Related, not counted:

- single/st20/test_rtp_user_pacing.py: the ID rxtxapp-default is the baseline without user pacing.

</details>

[Back to the summary](#summary)

### USER_TIMESTAMP: User timestamp

✅ covered | Priority: p0 | Feature list: no (differs)

Found: No acceptance case sets the user timestamp.

<details><summary>Cases: 17 unit, 5 integration, 0 acceptance</summary>

Unit (17):

- `MultiEssenceUserTimestampSyncTest` (2)
- `St20TxSyncPacingTest` (8, cases with "UserTimestamp")
- `St30TxPacingTest` (4, cases with "UserTimestamp")
- `St40TxPacingTest` (2, cases with "UserTimestamp")
- `St20TxRtpUserPacingTest` (1, cases with "UserTimestamp")

Integration (5):

- `St20p.ext_digest_1080p_convert_s2` (also kernel_lo)
- `St20p.tx_user_pacing_no_epoch_drop` (also kernel_lo)
- `St22_tx.rtp_user_pacing_nearest_epoch`
- `St22p.digest_st22_s2`
- `TxUserTimestampSync.st20_st30_st40_stay_in_sync`

</details>

[Back to the summary](#summary)

### ENABLE_STATIC_PAD_P: static pad - this is turned off

🟡 partly | Priority: p4 | Feature list: no (differs)

Gap: Only unit cases test the feature.

<details><summary>Cases: 1 unit, 0 integration, 0 acceptance</summary>

Unit (1):

- `St20TxRlPlanTest` (1, cases with "StaticPad")

</details>

[Back to the summary](#summary)

### SIMULATE_PKT_LOSS: lost packets simulation

✅ covered | Priority: p1 | Feature list: no (differs)

Test need: MTL has a parameter that simulates packet loss. A better test makes the loss outside of MTL.

Found: NoCtxTest.st40i_split_seq_gap_reports_loss and the ST 2110-40 acceptance cases make the loss at the TX application, outside of the RX library.

<details><summary>Cases: 2 unit, 7 integration, 4 acceptance</summary>

Unit (2):

- `Features/St20RxBurstSelectFeatureTest` (1, cases with "simulated_loss")
- `St20RxBurstSelectAttachTest` (1, cases with "SimulatedLoss")

Integration (7):

- `St30p.rx_simulate_pkt_loss`
- `NoCtxTest.st20p_redundant_latency_drops_even_odd`
- `NoCtxTest.st40i_split_seq_gap_reports_loss`
- `St20p.digest_rtcp_s1` (also kernel_lo)
- `St20_rx.digest_rtcp_s3`
- `St22_rx.digest_rtcp_s2`
- `St22p.digest_st22_s2_rtcp`

Acceptance (4), in `tests/acceptance/tests/`:

- `single/gstreamer/anc_format/test_anc_format.py::test_st40p_redundant_progressive_gap` (1): TX sequence-gap injection
- `single/gstreamer/anc_format/test_anc_format.py::test_st40p_redundant_progressive_split_gap` (1): TX sequence-gap injection
- `single/gstreamer/anc_format/test_anc_format.py::test_st40i_redundant_split_gap` (1): TX sequence-gap injection
- `single/gstreamer/anc_format/test_anc_format.py::test_st40p_rx_seq_loss_logged` (1): RX logs the lost sequence numbers

</details>

[Back to the summary](#summary)

### FORCE_NUMA: Force NUMA

🟡 partly | Priority: p4 | Feature list: no (differs)

Feature list note: This feature is a candidate for removal.

Gap: Only a unit case checks the NUMA node of the session. Integration sets the flag or checks its reject path.

<details><summary>Cases: 2 unit, 4 integration, 0 acceptance</summary>

Unit (2):

- `St30PipelineTxCreate` (2)

Integration (4):

- `St40p.tx_create_expect_fail`
- `St40p.rx_create_expect_fail`
- `St20_rx.no_dma_frame_sessions_per_sch`
- `St20_rx.no_dma_slice_sessions_per_sch`

</details>

[Back to the summary](#summary)

### DATA_PATH_ONLY: DATA_PATH_ONLY

🟡 partly | Priority: p4 | Feature list: no (differs)

Feature list note: This feature is a candidate for removal.

Gap: Only ST 2110-40 RX sessions use the flag, to count the RX queues. No case sends data to such a session.

<details><summary>Cases: 2 unit, 6 integration, 0 acceptance</summary>

Unit (2):

- `MtRxqNoFlowTest` (2)

Integration (6):

- `NoCtxTest.init_32_queues`
- `NoCtxTest.init_64_queues`
- `NoCtxTest.init_128_queues`
- `NoCtxTest.init_asymmetric_queues_tx_heavy`
- `NoCtxTest.init_asymmetric_queues_rx_heavy`
- `NoCtxTest.uninit_rx_only_64_queues_is_fast`

</details>

[Back to the summary](#summary)

### PERF_SESSIONS_PER_CORE: performance: sessions per core w/ mem monitoring

🟡 partly | Priority: p1 | Feature list: no (differs)

Found: The dual-host cases find the highest session count on one core and on more cores, with and without DMA. The single-host cases find the highest replica count for 1 to 8 ports.

Gap: No case monitors the memory use.

<details><summary>Cases: 25 unit, 2 integration, 196 acceptance</summary>

Unit (25):

- `St20RxQuotaTest` (15)
- `St20RxQuotaTopUpTest` (2)
- `Hosts/St20RxQuotaHostTest` (8)

Integration (2):

- `St20_rx.no_dma_frame_sessions_per_sch`
- `St20_rx.no_dma_slice_sessions_per_sch`

Acceptance (196), in `tests/acceptance/tests/`:

- `dual/performance/test_vf_perf_dualhost.py::test_tx` (24): capacity sweep, single core and multi core
- `dual/performance/test_vf_perf_dualhost.py::test_rx` (47): capacity sweep, single core and multi core, with and without DMA
- `dual/performance/test_vf_perf_dualhost.py::test_tx_redundant` (24): capacity sweep, ST 2022-7
- `dual/performance/test_vf_perf_dualhost.py::test_rx_redundant` (47): capacity sweep, ST 2022-7
- `single/performance/test_1tx_1nic_1port.py::test_perf_1tx_1nic_1port` (9): replicas sweep, 1080p to 4320p
- `single/performance/test_1tx_1rx_2nics_2ports.py::test_perf_1tx_1rx_2nics_2ports` (9): replicas sweep
- `single/performance/test_2tx_2nics_2ports.py::test_perf_2tx_2nics_2ports` (9): replicas sweep
- `single/performance/test_2tx_2rx_4nics_4ports.py::test_perf_2tx_2rx_4nics_4ports` (9): replicas sweep
- `single/performance/test_4tx_4nics_4ports.py::test_perf_4tx_4nics_4ports` (9): replicas sweep
- `single/performance/test_4tx_4rx_4nics_8ports.py::test_perf_4tx_4rx_4nics_8ports` (9): replicas sweep

Related, not counted:

- dual/performance/test_perf_compare.py::test_perf_compare runs only with --perf_compare_slots (4 IDs).

</details>

[Back to the summary](#summary)

## Video

### VIDEO_FPS: fps

✅ covered | Priority: p0 | Feature list: yes

<details><summary>Cases: 18 unit, 20 integration, 151 acceptance</summary>

Unit (18):

- `StFrameRateToStFps` (3)
- `StFramePeriodNs` (2)
- `OneThousandOneRates/St20TxExactEpochTest` (12)
- `Main` (1, cases with "frame_rate")

Integration (20):

- `NoCtxTest.st20p_default_timestamps`
- `NoCtxTest.st20p_default_timestamps_1080p59_94`
- `NoCtxTest.st20p_default_timestamps_1080p60`
- `NoCtxTest.st20p_default_timestamps_2160p59_94`
- `NoCtxTest.st20p_default_timestamps_480p59_94`
- `NoCtxTest.st20p_default_timestamps_576p50`
- `NoCtxTest.st20p_default_timestamps_720p25`
- `NoCtxTest.st20p_default_timestamps_720p50`
- `NoCtxTest.st20p_default_timestamps_720p59_94`
- `St20_rx.after_start_frame_720p_fps29_97_s1_r2`
- `St20_rx.after_start_frame_720p_fps50_s1_r1`
- `St20_rx.digest_frame_1080p_fps59_94_s1`
- `St20_rx.digest_frame_4096_2160_fps59_94_12bit_yuv444_s1`
- `St20_rx.digest_rtp_1080p_fps59_94_s1_pkt1396`
- `St20_rx.digest_rtp_1080p_fps59_94_s1_pkt1452`
- `St20_rx.frame_meta_1080p_fps59_94_s1`
- `St20_tx.frame_720p_fps60_fps30_s2`
- `St20_tx.mix_s3`
- `St20_rx.mix_s2`
- `St20_rx.digest_frame_s4_8bit`

Acceptance (151), in `tests/acceptance/tests/`:

- `single/st20p/test_fps.py::test_st20p_fps` (33): 11 frame rates, p23 to p120, 3 applications
- `dual/st20p/fps/test_fps.py::test_fps_dual` (11): 11 frame rates, two hosts
- `single/st22p/test_fps.py::test_st22p_fps` (22): JPEG-XS at 11 frame rates
- `single/rx_timing/video/test_video_format_refactored.py::test_rx_timing_video_video_format_refactored` (7): 1080p25 to 1080p120 and 2160p60
- `dual/gstreamer/video_resolution/test_video_resolution_dual.py::test_video_resolutions_dual` (42): GStreamer, 23 to 120 fps at 720p to 4320p
- `dual/ffmpeg/test_rx_ffmpeg_tx_ffmpeg_dual.py::test_rx_ffmpeg_tx_ffmpeg_dual` (8): 1080p25, 1080p50, 1080p60, 2160p60, yuv and h264 output
- `dual/ffmpeg/test_rx_ffmpeg_tx_rxtxapp_dual.py::test_rx_ffmpeg_tx_rxtxapp_dual` (16): 1080p and 2160p at 25, 30, 60, one and more sessions
- `dual/ffmpeg/test_rx_ffmpeg_tx_ffmpeg_rgb24_dual.py::test_rx_ffmpeg_tx_ffmpeg_rgb24_dual` (5): RGB24 at 1080p and 2160p
- `dual/ffmpeg/test_rx_ffmpeg_tx_ffmpeg_rgb24_multiple_dual.py::test_rx_ffmpeg_tx_ffmpeg_rgb24_multiple_dual` (7): two RGB24 sessions, mixed frame rates

</details>

[Back to the summary](#summary)

### VIDEO_FORMAT: format

✅ covered | Priority: p0 | Feature list: yes

<details><summary>Cases: 125 unit, 26 integration, 99 acceptance</summary>

Unit (125):

- `Cvt` (19)
- `St20pNtConvertErrorTest` (1)
- `AllDirections/St20pNtConvertTest` (24)
- `V210Directions/St20pNtConvertV210WidthTest` (6)
- `AllDirections/St20pNtConvertLayoutTest` (20)
- `St20pTxNtConvertTest` (1)
- `St20pRxNtConvertTest` (1)
- `SourceFormats/St20pTxConvertBlockTest` (12)
- `St20pRxPktConvertTest` (10)
- `FmtsWidths/St20pRxPktConvertRowTest` (12)
- `Fmts/St20pRxPktConvertStageTest` (12)
- `StFmtNameToCodec` (2)
- `St10Conversions` (1)
- `Main` (4, cases with "fmt")

Integration (26):

- `St20p.digest_1080i_s2` (also kernel_lo)
- `St20p.digest_1080p_convert_block_no_nt_s1` (also kernel_lo)
- `St20p.digest_1080p_convert_block_s1` (also kernel_lo)
- `St20p.digest_1080p_fail_interval` (also kernel_lo)
- `St20p.digest_1080p_internal_s2` (also kernel_lo)
- `St20p.digest_1080p_packet_convert_s2` (also kernel_lo)
- `St20p.digest_1080p_s1` (also kernel_lo)
- `St20p.digest_1080p_timeout_interval` (also kernel_lo)
- `St20p.digest_user_meta_s2` (also kernel_lo)
- `St20p.ext_digest_1080p_convert_s2` (also kernel_lo)
- `St20p.ext_digest_1080p_convert_with_padding_s2` (also kernel_lo)
- `St20p.ext_digest_1080p_packet_convert_with_padding_s2` (also kernel_lo)
- `St20p.rx_dedicated_ext_digest_1080p_convert_s2` (also kernel_lo)
- `St20p.rx_dedicated_ext_digest_1080p_convert_with_padding_s2` (also kernel_lo)
- `St20p.digest_1080p_no_convert_s2` (also kernel_lo)
- `St20p.ext_digest_1080p_no_convert_s2` (also kernel_lo)
- `St20p.rx_ext_digest_1080p_no_convert_s2` (also kernel_lo)
- `St20p.transport_yuv422p10le` (also kernel_lo)
- `St20p.rx_create_expect_fail_packet_convert_ext_frame` (also kernel_lo)
- `Cvt.dma_auto`
- `Cvt.dma_avx512`
- `Cvt.dma_avx512_vbmi2`
- `St20_rx.digest_frame_s4_8bit`
- `St20_rx.digest_frame_s4_10bit`
- `St20_rx.digest_frame_4096_2160_fps59_94_12bit_yuv444_s1`
- `St20_rx.uframe_mix_s2`

Acceptance (99), in `tests/acceptance/tests/`:

- `single/st20p/test_format.py::test_format` (8): FFmpeg, yuv and h264 output
- `single/st20p/test_format_conversion.py::test_st20p_422p10le` (6): 4:2:2 10-bit planar, 3 applications
- `single/st20p/test_format_conversion.py::test_st20p_convert_on_rx` (3): RX conversion to UYVY, 4:2:2 and 4:2:0 8-bit
- `single/st20p/test_format_conversion.py::test_st20p_tx_rx_conversion` (7): 7 formats converted on TX and RX
- `single/st20p/test_input_formats.py::test_st20p_input_format` (20): 10 input pixel formats
- `single/st20p/test_transport_format.py::test_st20p_transport_format` (7): 7 transport formats
- `single/st20p/test_rgb24.py::test_rgb24` (5): RGB24 through FFmpeg
- `single/st20p/test_rgb24_multiple.py::test_rgb24_multiple` (7): two RGB24 sessions
- `single/st20p/test_integrity.py::test_integrity` (8): frame integrity, two file formats
- `dual/st20p/integrity/test_integrity.py::test_integrity_dual` (4): frame integrity, two hosts
- `dual/gstreamer/video_format/test_video_format_dual.py::test_video_format_dual` (2): GStreamer v210 and I422_10LE
- `single/st22p/test_format.py::test_st22p_format` (4): st22p, 4:2:2 10-bit planar
- `single/st22p/test_format.py::test_st22p_input_format` (6): st22p, 6 input formats
- `dual/ffmpeg/test_rx_ffmpeg_tx_ffmpeg_rgb24_dual.py::test_rx_ffmpeg_tx_ffmpeg_rgb24_dual` (5): RGB24 at 1080p and 2160p
- `dual/ffmpeg/test_rx_ffmpeg_tx_ffmpeg_rgb24_multiple_dual.py::test_rx_ffmpeg_tx_ffmpeg_rgb24_multiple_dual` (7): two RGB24 sessions, mixed frame rates

</details>

[Back to the summary](#summary)

### VIDEO_RESOLUTION: resolution

✅ covered | Priority: p0 | Feature list: yes

<details><summary>Cases: 0 unit, 14 integration, 105 acceptance</summary>

Integration (14):

- `NoCtxTest.st20p_default_timestamps`
- `NoCtxTest.st20p_default_timestamps_1080p59_94`
- `NoCtxTest.st20p_default_timestamps_1080p60`
- `NoCtxTest.st20p_default_timestamps_2160p59_94`
- `NoCtxTest.st20p_default_timestamps_480p59_94`
- `NoCtxTest.st20p_default_timestamps_576p50`
- `NoCtxTest.st20p_default_timestamps_720p25`
- `NoCtxTest.st20p_default_timestamps_720p50`
- `NoCtxTest.st20p_default_timestamps_720p59_94`
- `St20_rx.digest_frame_4096_2160_fps59_94_12bit_yuv444_s1`
- `St20_rx.digest_ooo_slice_4320p`
- `St20_rx.digest_frame_s3`
- `St22p.digest_st22_4k_s1`
- `St20_tx.ext_frame_mix_s3`

Acceptance (105), in `tests/acceptance/tests/`:

- `single/st20p/test_resolutions.py::test_st20p_resolutions` (21): 720p to 8K, RxTxApp and GStreamer
- `dual/st20p/resolutions/test_resolutions.py::test_resolutions_dual` (18): 720p to 8K, two hosts
- `dual/gstreamer/video_resolution/test_video_resolution_dual.py::test_video_resolutions_dual` (42): GStreamer, 480i to 4320p
- `dual/ffmpeg/test_rx_ffmpeg_tx_ffmpeg_dual.py::test_rx_ffmpeg_tx_ffmpeg_dual` (8): 1080p25, 1080p50, 1080p60, 2160p60, yuv and h264 output
- `dual/ffmpeg/test_rx_ffmpeg_tx_rxtxapp_dual.py::test_rx_ffmpeg_tx_rxtxapp_dual` (16): 1080p and 2160p at 25, 30, 60, one and more sessions

</details>

[Back to the summary](#summary)

### VIDEO_PLUGINS: plugins

✅ covered | Priority: p2 | Feature list: no (not sure) (differs)

Found: The integration codec cases use a mock JPEG-XS codec. They check the register path, the fault path, and the timeout path.

<details><summary>Cases: 7 unit, 19 integration, 6 acceptance</summary>

Unit (7):

- `StPlugin` (1)
- `Devs/StPluginSession` (6)

Integration (19):

- `St20p.plugin_register_fail` (also kernel_lo)
- `St20p.plugin_register_single` (also kernel_lo)
- `St22p.codec_plugin_register_unregister`
- `St22p.digest_st22_1080i`
- `St22p.digest_st22_1080p_fail_interval`
- `St22p.digest_st22_1080p_rand_size`
- `St22p.digest_st22_1080p_timeout_interval`
- `St22p.digest_st22_4k_s1`
- `St22p.digest_st22_s2`
- `St22p.digest_st22_s2_ext`
- `St22p.digest_st22_s2_rtcp`
- `St22p.put_frame_abort`
- `St22p.rx_pcapng_dump`
- `St22p.rx_update_source`
- `St22p.tx_drop_when_late`
- `St22p.tx_update_destination`
- `St20p.digest_1080p_fail_interval` (also kernel_lo)
- `St20p.digest_1080p_timeout_interval` (also kernel_lo)
- `NoCtxTest.init_mode_pacing_tsc_iova_pa_st20p_timeout`

Acceptance (6), in `tests/acceptance/tests/`:

- `single/st22p/test_codec.py::test_st22p_codec` (2): the JPEG-XS codec plugin
- `single/cross_app/test_cross_app.py::test_cross_app` (4): FFmpeg and GStreamer plugins against RxTxApp

Related, not counted:

- Each ST 2110-22 acceptance case loads the JPEG-XS codec plugin (see ST22_JPEGXS_PLUGIN).
- Each acceptance ID with application = ffmpeg or gstreamer runs the MTL plugin of that framework.

</details>

[Back to the summary](#summary)

### SESSION_MIGRATE: session migration

🟡 partly | Priority: p3 | Feature list: no (differs)

Gap: The integration case turns the migration on, but no scheduler gets busy, so no session moves.

<details><summary>Cases: 14 unit, 1 integration, 0 acceptance</summary>

Unit (14):

- `Sessions/MtAdminMigrateTest` (6)
- `Sessions/MtAdminMigrateReplacedTest` (6)
- `RxOptOut/MtAdminMigrateReplacedTest` (1)
- `Calls/St20TxSessionLockMigratedTest` (1)

Integration (1):

- `NoCtxTest.init_mode_migrate_quota_across_numa`

Related, not counted:

- The dual-host performance cases turn the migration off (disable_migrate).

</details>

[Back to the summary](#summary)

### VIDEO_INTERLACED: interlaced

✅ covered | Priority: p0 | Feature list: yes, stream not checked

Found: NoCtxTest.st20p_user_pacing_interlaced checks the field parity and the field timing on NIC RX timestamps. St20p.digest_1080i_s2 checks the field balance and the phase.

<details><summary>Cases: 24 unit, 11 integration, 16 acceptance</summary>

Unit (24):

- `St20TxInterlacedFieldEpochTest` (13)
- `St20RxInterlacedTpPhaseTest` (2)
- `St22RxFieldBudgetInterlacedTest` (2)
- `St20pTxConvertBlockFieldTest` (2)
- `FieldsAnd16Bit/St20TxRlTrainPadTest` (5)

Integration (11):

- `NoCtxTest.st20p_user_pacing_interlaced`
- `St20_rx.detect_mix_frame_s3`
- `St20_rx.detect_mix_slice_s3`
- `St20_rx.digest20_field_slice_s3`
- `St20_rx.digest_rtcp_s3`
- `St20_rx.ext_frame_s3`
- `St20_rx.linesize_digest_crosslines_s3`
- `St20_rx.linesize_digest_ext_s3`
- `St20_rx.linesize_digest_s3`
- `St20p.digest_1080i_s2` (also kernel_lo)
- `St22p.digest_st22_1080i`

Acceptance (16), in `tests/acceptance/tests/`:

- `single/st20p/test_interlace.py::test_st20p_interlace` (4): 480i, 576i, 1080i, compliance on TX
- `dual/st20p/interlace/test_interlace.py::test_interlace_dual` (4): 480i, 576i, 1080i, two hosts
- `single/st22p/test_interlace.py::test_st22p_interlace` (4): st22p, 480i, 576i, 1080i
- `dual/gstreamer/video_resolution/test_video_resolution_dual.py::test_video_resolutions_dual` (4): GStreamer, 480i59, 576i50, 1080i50, 1080i59

</details>

[Back to the summary](#summary)

### EXT_FRAME: Ext frame

✅ covered | Priority: p1 | Feature list: no (differs)

Found: The GStreamer st20p plugin sets ST20P_TX_FLAG_EXT_FRAME and ST20P_RX_FLAG_EXT_FRAME when the pixel format is not a transport format (zero copy). Each GStreamer st20p acceptance ID uses such a format, so it runs the external frame path. No RxTxApp or FFmpeg acceptance case uses external frames.

<details><summary>Cases: 16 unit, 16 integration, 69 acceptance</summary>

Unit (16):

- `St20TxExtFrameDoneTest` (7)
- `St20RxExtFrameTest` (5)
- `St20PipelineTxExtFrameRelease` (4)

Integration (16):

- `St20_rx.dynamic_ext_frame_s3`
- `St20_rx.ext_frame_mix_s2`
- `St20_rx.ext_frame_s3`
- `St20_rx.linesize_digest_ext_s3`
- `St20_tx.ext_frame_mix_s3`
- `St20_tx.set_ext_frame_expect_fail`
- `St20p.ext_digest_1080p_convert_s2` (also kernel_lo)
- `St20p.ext_digest_1080p_convert_with_padding_s2` (also kernel_lo)
- `St20p.ext_digest_1080p_no_convert_s2` (also kernel_lo)
- `St20p.ext_digest_1080p_packet_convert_with_padding_s2` (also kernel_lo)
- `St20p.rx_create_expect_fail_packet_convert_ext_frame` (also kernel_lo)
- `St20p.rx_dedicated_ext_digest_1080p_convert_with_padding_s2` (also kernel_lo)
- `St20p.rx_ext_digest_1080p_no_convert_s2` (also kernel_lo)
- `St20p.tx_ext_frame_manual_release_two_phase` (also kernel_lo)
- `St22p.digest_st22_s2_ext`
- `St20p.rx_dedicated_ext_digest_1080p_convert_s2` (also kernel_lo)

Acceptance (69), in `tests/acceptance/tests/`:

- `single/st20p/test_fps.py::test_st20p_fps` (11): GStreamer, 11 frame rates
- `single/st20p/test_format_conversion.py::test_st20p_422p10le` (2): GStreamer, 720p and 1080p
- `single/st20p/test_input_formats.py::test_st20p_input_format` (2): GStreamer, yuv422p10le and v210
- `single/st20p/test_integrity.py::test_integrity` (2): GStreamer, frame integrity
- `single/st20p/test_multicast.py::test_st20p_multicast` (2): GStreamer, 720p and 1080p
- `single/st20p/test_resolutions.py::test_st20p_resolutions` (3): GStreamer, 720p, 1080p, 4K
- `single/dma/test_dma.py::test_dma_auto_st20p` (1): GStreamer with DMA
- `single/cross_app/test_cross_app.py::test_cross_app` (2): GStreamer against RxTxApp
- `dual/gstreamer/video_format/test_video_format_dual.py::test_video_format_dual` (2): GStreamer v210 and I422_10LE
- `dual/gstreamer/video_resolution/test_video_resolution_dual.py::test_video_resolutions_dual` (42): GStreamer, 480i to 4320p

</details>

[Back to the summary](#summary)

### VSYNC_CALLBACK: Vsync + callback

✅ covered | Priority: p3 | Feature list: no (differs)

Found: The integration cases count the TX and RX vsync callbacks. No unit case and no acceptance case tests vsync.

<details><summary>Cases: 0 unit, 28 integration, 0 acceptance</summary>

Integration (28):

- `St20p.digest_1080i_s2` (also kernel_lo)
- `St20p.digest_1080p_convert_block_no_nt_s1` (also kernel_lo)
- `St20p.digest_1080p_convert_block_s1` (also kernel_lo)
- `St20p.digest_1080p_fail_interval` (also kernel_lo)
- `St20p.digest_1080p_internal_s2` (also kernel_lo)
- `St20p.digest_1080p_no_convert_s2` (also kernel_lo)
- `St20p.digest_1080p_packet_convert_s2` (also kernel_lo)
- `St20p.digest_1080p_s1` (also kernel_lo)
- `St20p.digest_1080p_timeout_interval` (also kernel_lo)
- `St20p.digest_rtcp_s1` (also kernel_lo)
- `St20p.digest_user_meta_s2` (also kernel_lo)
- `St20p.ext_digest_1080p_convert_s2` (also kernel_lo)
- `St20p.ext_digest_1080p_convert_with_padding_s2` (also kernel_lo)
- `St20p.ext_digest_1080p_no_convert_s2` (also kernel_lo)
- `St20p.ext_digest_1080p_packet_convert_with_padding_s2` (also kernel_lo)
- `St20p.rx_dedicated_ext_digest_1080p_convert_s2` (also kernel_lo)
- `St20p.rx_dedicated_ext_digest_1080p_convert_with_padding_s2` (also kernel_lo)
- `St20p.rx_ext_digest_1080p_no_convert_s2` (also kernel_lo)
- `St20p.transport_yuv422p10le` (also kernel_lo)
- `St22p.digest_derive_s2`
- `St22p.digest_st22_1080i`
- `St22p.digest_st22_1080p_fail_interval`
- `St22p.digest_st22_1080p_rand_size`
- `St22p.digest_st22_1080p_timeout_interval`
- `St22p.digest_st22_4k_s1`
- `St22p.digest_st22_s2`
- `St22p.digest_st22_s2_ext`
- `St22p.digest_st22_s2_rtcp`

</details>

[Back to the summary](#summary)

### RTCP: RTCP

🟡 partly | Priority: p3 | Feature list: no (differs)

Test need: Test the RTCP retransmission of lost packets (NACK).

Found: Integration checks the NACK retransmission under simulated loss on the session API and on the pipeline API of ST 2110-20 and ST 2110-22.

Gap: No case turns RTCP on for an ST 2110-30 session.

<details><summary>Cases: 51 unit, 7 integration, 3 acceptance</summary>

Unit (51):

- `MtRtcpTxParseNack` (11)
- `RtcpNackAttack` (20)
- `RtcpCopyPoolTest` (2)
- `RtcpTxBufferResetTest` (4)
- `Queues/RtcpCopyPoolParityTest` (4)
- `NbTxDesc/St20TxRtcpPoolTest` (4)
- `Pkts/St20TxSessionVisitRtcpTest` (5)
- `Features/St20RxBurstSelectFeatureTest` (1, cases with "rtcp")

Integration (7):

- `NoCtxTest.init_mode_iova_pa_dma_reject_and_st20p`
- `NoCtxTest.init_mode_pacing_rl_va_rss_l3_l4_multi_src`
- `NoCtxTest.init_mode_pacing_tsc_va_rss_l3_l4_multi_src`
- `St20_rx.digest_rtcp_s3`
- `St20p.digest_rtcp_s1` (also kernel_lo)
- `St22_rx.digest_rtcp_s2`
- `St22p.digest_st22_s2_rtcp`

Acceptance (3), in `tests/acceptance/tests/`:

- `single/kernel_socket/kernel_lo_st20p/test_kernel_lo_st20p_rtcp_nack.py::test_kernello_st20p_rtcp_nack` (2): stock and crafted NACKs, kernel socket
- `single/st40p/test_st40p.py::test_st40p_rtcp` (1): st40p with RTCP

</details>

[Back to the summary](#summary)

### RTP_TIMESTAMP_FIRST_PKT: RTP_TIMESTAMP_FIRST_PKT

❌ not covered | Priority: p3 | Feature list: no

Gap: No case tests the feature.

<details><summary>Cases: 0 unit, 0 integration, 0 acceptance</summary>

Related, not counted:

- The public headers have no flag of this name.

</details>

[Back to the summary](#summary)

### RTP_TIMESTAMP_EPOCH: RTP_TIMESTAMP_EPOCH

🟡 partly | Priority: p3 | Feature list: no (differs)

Gap: Only unit cases test the feature.

<details><summary>Cases: 2 unit, 0 integration, 0 acceptance</summary>

Unit (2):

- `St20TxSyncPacingTest` (1, cases with "RtpTimestampEpoch")
- `St20TxEpochTest` (1, cases with "RequiredTaiRoundingToZero")

</details>

[Back to the summary](#summary)

### DISABLE_BULK: tx Disable bulk

🟡 partly | Priority: p1 | Feature list: no (differs)

Test need: Test it in the performance tests.

Gap: Only unit cases test the feature.

<details><summary>Cases: 1 unit, 0 integration, 0 acceptance</summary>

Unit (1):

- `St20TxPreFillSnap` (1, cases with "SnappedStartKeepsNarrowVrxOnEveryPhase")

</details>

[Back to the summary](#summary)

### RX_BURST_SIZE: rx burst size

❌ not covered | Priority: p1 | Feature list: no

Test need: Test it in the performance tests.

Gap: No case tests the feature.

<details><summary>Cases: 0 unit, 0 integration, 0 acceptance</summary>

Related, not counted:

- The unit harness sets the burst size of the session itself. No case sets rx_burst_size of struct st20_rx_ops.

</details>

[Back to the summary](#summary)

### RECEIVE_INCOMPLETE_FRAME: RECEIVE_INCOMPLETE_FRAME

✅ covered | Priority: p1 | Feature list: no (differs)

<details><summary>Cases: 5 unit, 3 integration, 0 acceptance</summary>

Unit (5):

- `St20RxSlotTest` (1, cases with "Incomplete")
- `St20RxCallbackRefusalTest` (1, cases with "Incomplete")
- `St20PipelineRxTest` (1, cases with "Incomplete")
- `St20pRxPktConvertTest` (2, cases with "Incomplete")

Integration (3):

- `St22_rx.fps_1080p_s2`
- `St20_rx.frame_meta_1080p_fps59_94_s1`
- `St30p.rx_simulate_pkt_loss`

Related, not counted:

- Many ST 2110-20 slice and digest cases set the flag. These three cases check the incomplete frames.

</details>

[Back to the summary](#summary)

### TIMING_PARSER: TIMING PARSER STAT + META

✅ covered | Priority: p2 | Feature list: no (differs)

<details><summary>Cases: 14 unit, 7 integration, 11 acceptance</summary>

Unit (14):

- `St20RxTpBurstTest` (2)
- `St20RxTpLatencyTest` (3)
- `St20RxTpRtpTsDeltaTest` (2)
- `St20RxTpStatTest` (2)
- `St20RxInterlacedTpPhaseTest` (2)
- `St20RxBurstSelectTest` (1, cases with "TimingParser")
- `St20RxBurstSelectAttachTest` (1, cases with "TimingParser")
- `Features/St20RxBurstSelectFeatureTest` (1, cases with "timing_parser")

Integration (7):

- `NoCtxTest.st20p_tx_packets_are_spread_over_frame_pf_tsn_pacing` (PF, e830_pf)
- `St20p.digest_1080i_s2` (also kernel_lo)
- `St20p.digest_1080p_s1` (also kernel_lo)
- `St20p.query_params` (also kernel_lo)
- `St20p.rx_timing_parser_critical` (also kernel_lo)
- `St30_rx.timing_parser_meta`
- `St20_rx.timing_parser_critical`

Acceptance (11), in `tests/acceptance/tests/`:

- `single/rx_timing/video/test_video_format_refactored.py::test_rx_timing_video_video_format_refactored` (7): 7 formats
- `single/rx_timing/video/test_replicas_refactored.py::test_rx_timing_video_replicas_refactored` (1): 1080p60 replicas
- `single/st20/test_rtp_user_pacing.py::test_st20_rtp_user_pacing` (3): the parser measures the first packet time

</details>

[Back to the summary](#summary)

## ST 2110-20

### ST20_PACKING: packing

🟡 partly | Priority: p0 | Feature list: partially, stream not checked

Gap: Acceptance checks the packing on the wire only through the EBU LIST compliance check. Integration checks the frame digest, not the packet layout.

<details><summary>Cases: 182 unit, 9 integration, 27 acceptance</summary>

Unit (182):

- `Builders/St20TxBuildOracleTest` (132)
- `Builders/St20TxBuildOracleFrameTest` (14)
- `GpmSl/St20TxRlTrainLineTailTest` (36)

Integration (9):

- `St20_rx.digest_frame_s3`
- `St20_rx.digest_frame_rtp_s3`
- `St20_rx.digest_rtp_s3`
- `St20_rx.digest_ooo_frame_s3`
- `St20_rx.digest_slice_s3`
- `St20_rx.digest_ooo_slice_s3`
- `St20_rx.detect_mix_frame_s3`
- `St20_rx.detect_mix_slice_s3`
- `St20_rx.linesize_digest_crosslines_s3`

Acceptance (27), in `tests/acceptance/tests/`:

- `single/st20p/test_packing.py::test_st20p_packing` (12): BPM, GPM, GPM_SL at 720p to 8K
- `dual/st20p/packing/test_packing.py::test_packing_dual` (6): GPM, GPM_SL, two hosts
- `single/st20p/test_transport_format.py::test_st20p_packing_transport_format` (9): BPM, GPM, GPM_SL x 7 transport formats

</details>

[Back to the summary](#summary)

### ST20_OFFLOADS: offloads

✅ covered | Priority: p3 | Feature list: no (differs)

Feature list note: The offloads are: attached external buffers on TX, DMA on RX, and header split on RX.

<details><summary>Cases: 102 unit, 7 integration, 52 acceptance</summary>

Unit (102):

- `St20TxZeroCopyTest` (8)
- `St20TxZeroCopyReclaimTest` (16)
- `Formats/St20TxZeroCopyLazyTest` (16)
- `St20TxFrameIovaTest` (3)
- `St20RxDmaTest` (4)
- `St20RxDmaOffloadTest` (2)
- `St20RxDmaRedundantTest` (1)
- `Dma/St20RxSessionVisitTest` (2)
- `St20RxHdrSplitTest` (14)
- `Rows/St20RxHdrSplitSecondRowTest` (2)
- `St20CvtDmaFallbackTest` (1)
- `Frames/St20CvtDmaSkeletonTest` (2)
- `MtDmaAutoProbeTest` (16)
- `IoatAndIdxd/MtDmaAutoIdTest` (15)

Integration (7):

- `NoCtxTest.init_mode_st20_rx_hdr_split`
- `St20_rx.digest_ooo_slice_4320p`
- `St20_rx.linesize_digest_ext_s3`
- `Cvt.dma_auto`
- `Cvt.dma_avx512`
- `Cvt.dma_avx512_vbmi2`
- `Dma.auto_each_port`

Acceptance (52), in `tests/acceptance/tests/`:

- `single/dma/test_dma.py::test_dma_auto_st20p` (3): DMA auto, 3 applications
- `single/dma/test_dma.py::test_dma_setup_get` (1): DMA device setup
- `dual/performance/test_vf_perf_dualhost.py::test_rx` (24): RX capacity with DMA
- `dual/performance/test_vf_perf_dualhost.py::test_rx_redundant` (24): RX capacity with DMA

</details>

[Back to the summary](#summary)

### AUTO_DETECT: AUTO_DETECT

✅ covered | Priority: p3 | Feature list: no (differs)

<details><summary>Cases: 9 unit, 6 integration, 1 acceptance</summary>

Unit (9):

- `Burst/St20RxBurstSelectDetectTest` (4)
- `Cases/St20RxDetectEndTest` (4)
- `St20RxBurstSelectAttachTest` (1, cases with "Detect")

Integration (6):

- `St20_rx.detect_mix_frame_s3`
- `St20_rx.detect_mix_slice_s3`
- `St20_rx.detect_uframe_mix_s2`
- `St20p.digest_1080p_s1` (also kernel_lo)
- `St20p.rx_ext_digest_1080p_no_convert_s2` (also kernel_lo)
- `NoCtxTest.st40p_rx_auto_detect_interlace`

Acceptance (1), in `tests/acceptance/tests/`:

- `single/gstreamer/anc_format/test_anc_format.py::test_st40p_interlace_auto_detect_reset` (1): st40p RX detects interlaced ANC

</details>

[Back to the summary](#summary)

### USE_MULTI_THREADS: USE_MULTI_THREADS

🟡 partly | Priority: p1 | Feature list: no (differs)

Test need: Test the performance with this flag.

Gap: Only unit cases test the feature.

<details><summary>Cases: 1 unit, 0 integration, 0 acceptance</summary>

Unit (1):

- `St20pRxPktConvertTest` (1, cases with "SessionsWithPktLcoreRefusedAtCreate")

Related, not counted:

- NoCtxTest.st20p_tx_multithread_stability runs 8 application threads on one session. It does not set the flag.

</details>

[Back to the summary](#summary)

## ST 2110-22

### ST22_JPEGXS_PLUGIN: jpegxs plugin

❔ to define | Priority: p? | Feature list: unknown

To define: the feature list gives the priority "p?". The cases below test the feature now.

<details><summary>Cases: 0 unit, 0 integration, 49 acceptance</summary>

Acceptance (49), in `tests/acceptance/tests/`:

- `single/st22p/test_codec.py::test_st22p_codec` (2): JPEG-XS on RxTxApp and FFmpeg
- `single/st22p/test_fps.py::test_st22p_fps` (22): JPEG-XS at 11 frame rates, RxTxApp and FFmpeg
- `single/st22p/test_format.py::test_st22p_format` (4): 720p and 1080p 4:2:2 10-bit planar
- `single/st22p/test_format.py::test_st22p_input_format` (6): 6 input pixel formats
- `single/st22p/test_interlace.py::test_st22p_interlace` (4): 480i, 576i, 1080i
- `single/st22p/test_quality.py::test_st22p_quality` (3): quality and speed
- `single/st22p/test_redundant.py::test_st22p_redundant` (1): ST 2022-7, 1080p
- `single/st22p/test_unicast.py::test_st22p_unicast` (2): unicast, RxTxApp and FFmpeg
- `single/kernel_socket/kernel_lo_st22p/test_kernel_lo_st22p_refactored.py::test_kernello_st22p_video_format_refactored` (2): kernel socket, 1 and 4 replicas
- `single/backends/test_backends.py::test_backend_kernel_socket` (1): st22p over the kernel socket
- `single/backends/test_backends.py::test_backend_af_xdp` (2): st22p over AF_XDP, unicast and multicast

Related, not counted:

- The integration codec cases use a mock JPEG-XS codec, not the plugin.

</details>

[Back to the summary](#summary)

### ST22_CODEC_API: Encoder and decoder interfaces. sync and async

❔ to define | Priority: p? | Feature list: no

To define: the feature list gives the priority "p?". The cases below test the feature now.

<details><summary>Cases: 26 unit, 14 integration, 2 acceptance</summary>

Unit (26):

- `St22PipelineTxEncodeBlocking` (6)
- `St22PipelineRxBlocking` (12)
- `St22PipelineTxBlocking` (2)
- `St22PipelineTxCreate` (1)
- `St22PipelineRxCreate` (1)
- `St22PipelineConcurrency` (2)
- `St22PipelineConcurrencyStress` (1)
- `St22pRxVideoCallbackTest` (1)

Integration (14):

- `St22p.codec_plugin_register_unregister`
- `St22p.digest_st22_1080i`
- `St22p.digest_st22_1080p_fail_interval`
- `St22p.digest_st22_1080p_rand_size`
- `St22p.digest_st22_1080p_timeout_interval`
- `St22p.digest_st22_4k_s1`
- `St22p.digest_st22_s2`
- `St22p.digest_st22_s2_ext`
- `St22p.digest_st22_s2_rtcp`
- `St22p.put_frame_abort`
- `St22p.rx_pcapng_dump`
- `St22p.rx_update_source`
- `St22p.tx_drop_when_late`
- `St22p.tx_update_destination`

Acceptance (2), in `tests/acceptance/tests/`:

- `single/st22p/test_codec.py::test_st22p_codec` (2): JPEG-XS

</details>

[Back to the summary](#summary)

### DISABLE_BOXES: DISABLE_BOXES

🟡 partly | Priority: p4 | Feature list: no (differs)

Gap: The integration cases set the flag on the ST 2110-22 session API only, not on the pipeline API.

<details><summary>Cases: 11 unit, 2 integration, 0 acceptance</summary>

Unit (11):

- `St22RxBoxParseTest` (11)

Integration (2):

- `St22_rx.digest_rtcp_s2`
- `St22_rx.digest_s2`

</details>

[Back to the summary](#summary)

### ST22_QUALITY: quality

✅ covered | Priority: not set | Feature list: yes

Test need: The codec plugins have a quality parameter. Test each value of it.

Found: FFmpeg runs speed in test_st22p_codec, so test_st22p_quality skips that ID.

<details><summary>Cases: 0 unit, 0 integration, 3 acceptance</summary>

Acceptance (3), in `tests/acceptance/tests/`:

- `single/st22p/test_quality.py::test_st22p_quality` (3): quality and speed, RxTxApp and FFmpeg

</details>

[Back to the summary](#summary)

## ST 2110-30

### ST30_SAMPLING: sampling

✅ covered | Priority: p0 | Feature list: yes

<details><summary>Cases: 1 unit, 7 integration, 42 acceptance</summary>

Unit (1):

- `Misc` (1, cases with "MClkToTaiHandlesAudioSamplingRates")

Integration (7):

- `St30_tx.mix_48k_96_mix`
- `St30_rx.digest_mix`
- `St30_rx.digest_st31_mix`
- `St30p.digest_s3`
- `St30p.digest_s3_block`
- `St30_rx.frame_digest_max_channel_96k_24bit_ptime_mix_s5`
- `St30_rx.rtp_digest_sub_ms_ptime_mix_s2`

Acceptance (42), in `tests/acceptance/tests/`:

- `single/st30p/test_st30p.py::test_st30p_sampling` (18): 48 and 96 kHz x PCM8, PCM16, PCM24, 3 applications
- `dual/st30p/st30p_sampling/test_st30p_sampling.py::test_st30p_sampling_dual` (6): 48 and 96 kHz, two hosts
- `dual/gstreamer/audio_format/test_audio_format_dual.py::test_audio_format_dual` (18): GStreamer, 44.1, 48, 96 kHz

</details>

[Back to the summary](#summary)

### ST30_FORMAT: format

✅ covered | Priority: p0 | Feature list: yes

Found: Integration also covers the ST 2110-31 AM824 format. No acceptance case uses AM824.

<details><summary>Cases: 4 unit, 8 integration, 36 acceptance</summary>

Unit (4):

- `St30FormatHelpers` (4)

Integration (8):

- `St30_tx.mix_48k_96_mix`
- `St30_rx.digest_mix`
- `St30_rx.digest_st31_mix`
- `St30p.digest_s3`
- `St30p.digest_s3_block`
- `St30_rx.frame_digest_stereo_ptime_mix_s5`
- `St30_rx.frame_digest_max_channel_48k_16bit_ptime_mix_s5`
- `St30_rx.frame_digest_max_channel_48k_24bit_ptime_mix_s5`

Acceptance (36), in `tests/acceptance/tests/`:

- `single/st30p/test_st30p.py::test_st30p_format` (9): PCM8, PCM16, PCM24, 3 applications
- `single/st30p/test_st30p.py::test_st30p_integrity` (4): PCM8, PCM24, integrity
- `dual/st30p/st30p_format/test_st30p_format.py::test_st30p_format_dual` (3): PCM8, PCM16, PCM24, two hosts
- `dual/st30p/integrity/test_integrity.py::test_integrity_dual` (2): PCM8, PCM24, two hosts
- `dual/gstreamer/audio_format/test_audio_format_dual.py::test_audio_format_dual` (18): GStreamer S8, S16BE, S24BE

</details>

[Back to the summary](#summary)

### ST30_PTIME: packet time

✅ covered | Priority: p0 | Feature list: yes

<details><summary>Cases: 11 unit, 7 integration, 51 acceptance</summary>

Unit (11):

- `St30PacketTime` (1)
- `FractionalPacketTimes/St30TxExactEpochTest` (10)

Integration (7):

- `St30_rx.frame_digest_max_channel_48k_16bit_ptime_mix_s5`
- `St30_rx.frame_digest_max_channel_48k_24bit_ptime_mix_s5`
- `St30_rx.frame_digest_max_channel_96k_24bit_ptime_mix_s5`
- `St30_rx.frame_digest_stereo_ptime_mix_s5`
- `St30_rx.rtp_digest_sub_ms_ptime_mix_s2`
- `St30p.digest_s3`
- `St30p.digest_s3_block`

Acceptance (51), in `tests/acceptance/tests/`:

- `single/st30p/test_st30p.py::test_st30p_ptime` (36): 1, 0.12, 0.25, 0.33, 4 ms (FFmpeg: 1 and 0.12 only)
- `dual/st30p/st30p_ptime/test_st30p_ptime.py::test_st30p_ptime_dual` (15): 5 packet times, two hosts

</details>

[Back to the summary](#summary)

### ST30_CHANNELS: channel

✅ covered | Priority: p0 | Feature list: yes

<details><summary>Cases: 0 unit, 5 integration, 107 acceptance</summary>

Integration (5):

- `St30_rx.frame_digest_max_channel_48k_16bit_ptime_mix_s5`
- `St30_rx.frame_digest_max_channel_48k_24bit_ptime_mix_s5`
- `St30_rx.frame_digest_max_channel_96k_24bit_ptime_mix_s5`
- `St30p.digest_s3`
- `St30p.digest_s3_block`

Acceptance (107), in `tests/acceptance/tests/`:

- `single/st30p/test_st30p.py::test_st30p_channel` (65): M, DM, ST, LtRt, 51, 71, 222, SGRP x 3 formats
- `dual/st30p/st30p_channel/test_st30p_channel.py::test_st30p_channel_dual` (24): 8 channel orders, two hosts
- `dual/gstreamer/audio_format/test_audio_format_dual.py::test_audio_format_dual` (18): GStreamer, 1 and 2 channels

</details>

[Back to the summary](#summary)

### DEDICATE_QUEUE: DEDICATE_QUEUE

🟡 partly | Priority: p1 | Feature list: no (differs)

Gap: The cases set the flag on TX only (ST 2110-30 pipeline and ST 2110-40). No case sets the RX flag.

<details><summary>Cases: 12 unit, 2 integration, 0 acceptance</summary>

Unit (12):

- `Rings/St40TxPoolStallTest` (4, cases with "Dedicated")
- `LazyRings/St40TxPoolBoundTest` (3, cases with "Dedicated")
- `LazyRings/St30TxPoolBoundTest` (3, cases with "Dedicated")
- `Rings/St30TxPoolStallTest` (2, cases with "Dedicated")

Integration (2):

- `St30p.digest_s3`
- `St40_rx.mix_s2`

</details>

[Back to the summary](#summary)

### ST30_FRAMEBUFF_CNT: framebuff_cnt

🟡 partly | Priority: p0 | Feature list: no (differs)

Gap: Only the ST 2110-30 TX frame buffer API uses two counts (3 and 1000). No RX case and no pipeline case changes the count.

<details><summary>Cases: 1 unit, 2 integration, 0 acceptance</summary>

Unit (1):

- `St30RxFramePoolTest` (1)

Integration (2):

- `St30_tx.get_framebuffer`
- `St30_tx.get_framebuffer_expect_fail`

</details>

[Back to the summary](#summary)

### ST30_FRAMEBUFF_SIZE: framebuff_size

🟡 partly | Priority: p0 | Feature list: no (differs)

Gap: The cases get the size from the audio format. The ST 2110-30 session cases use one packet for each frame buffer. No case sets a size of more packets or checks the reject path.

<details><summary>Cases: 0 unit, 8 integration, 0 acceptance</summary>

Integration (8):

- `St30_rx.digest_mix`
- `St30_rx.digest_st31_mix`
- `St30_rx.frame_digest_stereo_ptime_mix_s5`
- `St30_rx.frame_digest_max_channel_48k_16bit_ptime_mix_s5`
- `St30_rx.frame_digest_max_channel_48k_24bit_ptime_mix_s5`
- `St30_rx.frame_digest_max_channel_96k_24bit_ptime_mix_s5`
- `St30p.digest_s3`
- `St30p.digest_s3_block`

</details>

[Back to the summary](#summary)

## ST 2110-40

### ST40: To be defined

❔ to define | Priority: not set | Feature list: -

To define: the feature list does not define the ST 2110-40 features yet. The cases below test ST 2110-40 now.

<details><summary>Cases: 337 unit, 61 integration, 108 acceptance</summary>

Unit (337):

- 40 suites `St40*` (337):
  `Builders/St40TxFmdBuildTest`, `Builders/St40TxRtpLevelFmdTest`, `LazyRings/St40TxPoolBoundTest`, `Ranges/St40TxFmdDitCheckTest`, `Rings/St40TxPoolStallTest`, `St40PipelineConcurrency`, `St40PipelineRxBlocking`, `St40PipelineRxTest`, `St40PipelineTxBlocking`, `St40PipelineTxFbs`, `St40Rfc8331CodecTest`,
  `St40Rfc8331PayloadBytesTest`, `St40RxBackpressureTest`, `St40RxBitmapSeqStatsTest`, `St40RxBitmapTest`, `St40RxErrPacketsTest`, `St40RxFBitsTest`, `St40RxFmdTest`, `St40RxFrameAssemblyTest`, `St40RxFrameLevelDispatchTest`, `St40RxHeaderValidationTest`, `St40RxMarkerTest`, `St40RxPrevWindowTest`, `St40RxRedundancyTest`,
  `St40RxReorderTest`, `St40RxStatsTest`, `St40RxTimestampTest`, `St40TxCorruptParityTest`, `St40TxExactEpochTest`, `St40TxFmdCapacityTest`, `St40TxFmdNcmTest`, `St40TxFmdPayloadTypeTest`, `St40TxFmdTaskletTest`, `St40TxFmdTest`, `St40TxPacingTest`, `St40TxPoolSizeTest`, `St40TxRedundantAllocTest`, `St40TxRtpGateSnapTest`,
  `St40TxRtpLevelTest`, `Values/St40TxFmdPayloadTypeCheckTest`

Integration (61), each case in its first group:

- Base stream (36):
  `St40_rx.after_start_mix_s2_r2`, `St40_rx.create_expect_fail`, `St40_rx.create_expect_fail_ring_sz`, `St40_rx.create_free_max`, `St40_rx.create_free_mix`, `St40_rx.fmd_mix_digest`, `St40_rx.frame_level_put_framebuff`, `St40_rx.frame_user_timestamp`, `St40_rx.mix_s2`, `St40_rx.rtp_fps50_fps59_94_digest`,
  `St40_rx.session_stats_reset`, `St40_rx.update_source_rtp`, `St40_tx.create_expect_fail`, `St40_tx.create_expect_fail_ring_sz`, `St40_tx.create_free_max`, `St40_tx.create_free_mix`, `St40_tx.frame_fps29_97_fps59_94`, `St40_tx.get_framebuffer`, `St40_tx.get_framebuffer_expect_fail`, `St40_tx.mix_fps50_fps29_97`,
  `St40_tx.rtp_fps50_s3`, `St40_tx.update_dest_rtp`, `St40p.digest_non_block`, `St40p.frame_is_late`, `St40p.put_frame_abort`, `St40p.redundant_stats`, `St40p.rx_create_expect_fail`, `St40p.rx_create_free_max`, `St40p.rx_create_free_mix`, `St40p.session_stats_reset`, `St40p.tx_create_expect_fail`, `St40p.tx_create_free_max`,
  `St40p.tx_create_free_mix`, `St40p.tx_no_epoch_drop`, `St40p.tx_user_pacing_no_epoch_drop`, `St40p.update_dest_and_source`
- Fast metadata, ST 2110-41 (7):
  `St40_rx.fmd_create_free_multi`, `St40_rx.fmd_frame_empty_keepalive_fps23_98`, `St40_rx.fmd_frame_interlaced_fps50_digest`, `St40_rx.fmd_rtp_annex_a_segments_digest`, `St40_rx.fmd_rtp_fps29_97_fps59_94_digest`, `St40_tx.fmd_create_free_multi`, `St40_tx.fmd_frame_oversize_aborted`
- Split ANC by packet (4):
  `NoCtxTest.st40i_split_flag_accepts_and_propagates`, `NoCtxTest.st40i_split_loopback`, `NoCtxTest.st40i_split_multi_packet_roundtrip`, `NoCtxTest.st40i_split_seq_gap_reports_loss`
- Interlaced ANC (3):
  `NoCtxTest.st40i_smoke`, `NoCtxTest.st40p_rx_auto_detect_interlace`, `St40_rx.frame_interlaced_empty`
- User pacing (4):
  `NoCtxTest.st40p_exact_user_pacing`, `NoCtxTest.st40p_user_pacing`, `NoCtxTest.st40p_user_pacing_59fps`, `NoCtxTest.st40p_user_pacing_offset_jitter`
- Other (7):
  `NoCtxTest.init_128_queues`, `NoCtxTest.init_32_queues`, `NoCtxTest.init_64_queues`, `NoCtxTest.init_asymmetric_queues_rx_heavy`, `NoCtxTest.init_asymmetric_queues_tx_heavy`, `NoCtxTest.uninit_rx_only_64_queues_is_fast`, `TxUserTimestampSync.st20_st30_st40_stay_in_sync`

Acceptance (108), in `tests/acceptance/tests/`, each test in its first group.
The files: `dual/gstreamer/anc_format/test_anc_format_dual.py`, `dual/st40p/test_mode/test_mode.py`, `single/gstreamer/anc_format/test_anc_format.py`, `single/st40p/test_st40p.py`.

- Redundancy (6):
  `test_st40i_redundant_split` (1), `test_st40i_redundant_split_gap` (1), `test_st40p_redundant_progressive` (1), `test_st40p_redundant_progressive_gap` (1), `test_st40p_redundant_progressive_split` (1), `test_st40p_redundant_progressive_split_gap` (1)
- Split ANC by packet (6):
  `test_st40i_split_mode_frame_info_logging` (1), `test_st40p_split_mode_frame_info_logging` (1), `test_st40p_split_mode_invalid_rtp_ring_rejected` (1), `test_st40p_split_mode_pacing_respected` (1), `test_st40p_split_padding_alignment_boundary` (1), `test_st40p_split_tx_mtu_guard_no_stall` (1)
- Interlaced ANC (15):
  `test_st40i_basic` (12), `test_st40i_interlace_flag_mismatch` (1), `test_st40i_rfc8331` (1), `test_st40p_interlace_auto_detect_reset` (1)
- RFC 8331 payload (28):
  `test_st40p_format_8331` (28)
- Frame rate, size, and frame buffers (28):
  `test_st40p_fps_size_dual` (10), `test_st40p_fps_size` (14), `test_st40p_framebuff` (4)
- RX error handling (5):
  `test_st40p_rx_bad_parity_drops_payload` (1), `test_st40p_rx_missing_marker_no_ready` (1), `test_st40p_rx_multi_packet_field_accumulates` (1), `test_st40p_rx_seq_loss_logged` (1), `test_st40p_rx_timeout` (1)
- RTCP (1):
  `test_st40p_rtcp` (1)
- Base stream, unicast and multicast (19):
  `test_st40p_dual_host_basic` (1), `test_mode_dual` (6), `test_st40p_basic` (6), `test_st40p_multicast_with_compliance` (6)

Related, not counted:

- Candidate features: the ANC base stream, ST 2110-41 fast metadata, split ANC by packet, interlaced ANC, ANC redundancy, and the RFC 8331 payload.

</details>

[Back to the summary](#summary)

## How to update this plan

Do these steps from the root of the MTL tree. Build the integration tests (`build/`) and the unit tests (`build_unit/`) first.

1. List the integration cases. The command does not touch the NIC.

   ```bash
   ./build/tests/KahawaiTest --nic=e810 --list_plan
   ./build/tests/KahawaiTest --nic=e830_pf --list_plan
   ```

   Each line has these columns, with a tab between them: case, setup, decision, needs, API, feature, checks, summary. The column "feature" has the `MTL_MARK` feature tags, for example `REDUNDANT` and `USER_PACING`.

2. List the unit cases:

   ```bash
   ./build_unit/tests/unit/UnitTest --gtest_list_tests
   ```

3. List the acceptance cases. Install `tests/acceptance/requirements.txt` in a virtual environment first.

   ```bash
   cd tests/acceptance
   python3 -m pytest --collect-only -q tests/
   ```

4. Read the acceptance test files for the parameters (formats, frame rates, resolutions, redundancy, pacing) and for the skips in the test body.
5. For each feature, find the cases that set or check the feature. Use the feature tags, the API names, and the test names.
6. Update the lists in the block of the feature, and the counts in the summary table.
7. Apply the status rule again, and update the sign and the column "Note".
8. Update the counts in the coverage chart and the date of the snapshot.
