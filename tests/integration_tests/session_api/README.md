# Integration tests of the session API

The suites `SessionVideo`, `SessionCompressed`, `SessionAudio` and `SessionAnc` test `include/experimental/mtl_session.h`. They are part of `KahawaiTest` and use no pipeline call. `session_plugins.cpp` still needs `st20p_test.cpp` and `st22p_test.cpp`: see [When the pipelines go away](#when-the-pipelines-go-away). How to run them is in [Integration Tests: Build and Run](../../../doc/development/integration_quickstart.md).

| File | What it holds |
| --- | --- |
| `session_harness.hpp` | The harness for all media: `Stream`, `Session`, `Sender`, `Receiver`, `Loop()`, `Relay`, and `SESSION_COMMON_CASES()` |
| `session_harness.cpp` | What a frame contains, how it is checked, and the wire that loses packets |
| `session_cases.cpp` | The cases that each media has |
| `session_plugins.cpp` | A codec plugin and a converter plugin that carry the content |
| `session_*_test.cpp` | The cases of one media, and its wrong settings |

A receiver compares each byte of each frame with the frame that was sent. It finds the number of the frame from its content, so it also sees a lost frame, a frame that comes twice, and a wrong order.

It also checks `media_index`, `media_time` and the RTP time of each frame. The RTP time must be exactly that of the frame number, rounded down to a tick, and interlaced fields must have even and odd numbers in turn. So a stream of 60 fps is not taken for one of 59.94.

At the end of each `digest` case, `mtl_session_get_status()` of both sides must add up and say as many frames as the test counted. If the kernel dropped nothing on `kernel:lo`, no packet may be missing there.

## Limits

- `two_legs` needs four ports, or two kernel ports of different names, for example `--port_list=kernel:lo,kernel:docker0`.
- The API cannot simulate a loss. `incomplete_frames`, `frames_without_an_end`, `timing_parser_after_an_early_loss` and `retransmit` send through a `Relay` on `kernel:lo`, and skip on a network card. `--nic` runs them in its `kernel_lo` setup, `--pr` skips them.
- On `kernel:lo` a busy CPU makes the stream slow and lets the kernel drop packets. So there a tenth of the frame rate is enough. If the kernel dropped a packet of the stream, a tenth of the frames is enough too.
- Without a drop, and always on a network card, the frames must arrive as each case says, mostly nine tenths of them. Two of them must be exactly one frame time apart in RTP, and no pause may reach 500 ms. Content, order and RTP time are always exact.
- On `kernel:lo` a run needs three CPUs of its own. Two runs at the same time use different UDP ports, but on the same CPUs the large streams lose too many packets. `MTL_LCORE_ARGUMENT` and `taskset` give each run its CPUs.
- `--pr` leaves out the long cases `digest_each_fps`, `digest_each_format`, `digest_each_wire_format` and `digest_each_conversion`. The nightly runs them.
- `media_time` and `one_programme_of_all_media` see when a program gets a frame, not when the card got its packets. No frame may come before its time, a picture not in the first half of its frame time, and the median frame must come soon after it.
- During a suite, the plugins of the old tests and of `kahawai.json` are not registered. The session API takes the first plugin that fits.

## When the pipelines go away

| Path | What to do |
| --- | --- |
| `st20p_test.cpp`, `st22p_test.cpp`, `st30p_test.cpp`, `st40p_test.cpp` | Delete, after the cases marked "stays" below have moved |
| `st_test_convert_plugin_*()`, `st_test_st22_plugin_*()`, and their calls in `test_runtime.cpp` and `session_plugins.cpp` | Delete. `init_mode_pacing_tsc_iova_pa_st20p_timeout` uses the converter of `st20p_test.cpp`: device `ST_PLUGIN_DEVICE_TEST`, and a digest at the end of the frame. `ConverterPlugin` has neither. So move this converter to that case, or change the case |
| `noctx/handlers/`, `noctx/strategies/` | Move to the session API. The cases of `noctx/testcases/` test the engine with frames of a pipeline |
| `noctx/testcases/*user_pacing*`, `*redundant*`, `st40i_tests.cpp`, `st40p_auto_detect_tests.cpp` | Move when the API has the feature: see [NoCtx cases](#noctx-cases) |
| `st_test.cpp`, `st20/`, `st22_test.cpp`, `st30_test.cpp`, `st40_test.cpp`, `tx_timestamp_sync_test.cpp` | Stay: they test the `st20_*`, `st22_*`, `st30_*` and `st40_*` sessions |
| `dma_test.cpp`, `cvt_test.cpp`, `sch_test.cpp`, `harness/` | Stay. Only the pipeline types in `harness/` go away. `measure_pipeline_window()` stays: `st20/st20_user_pacing.cpp` and `st22_test.cpp` use it |

## Old cases

The second column has the new case, or one of these:

- **later**: the API does not have the feature yet.
- **stays**: it tests something other than the pipeline API. No second copy is here.
- **not doubled**: the new API has no such thing.
- **partly**: the new case has less load, checks less, or skips on a network card. The old case stays. Those with lost packets wait until the API can simulate loss.

Many old cases check more than their name says. No new case checks these:

- The vsync events and automatic format detection: see [Features that are missing](#features-that-are-missing).
- The time when a field arrives (`digest_1080i_s2`). The new cases check the RTP time of the field, and the field parity of the timing parser.
- A TX queue for one audio session (`St30p.digest_s3`): the API has no such flag.

### `St20p`

| Old case | New case |
| --- | --- |
| `plugin_register_single`, `plugin_register_fail` | **stays**: plugin registration |
| `plugin_unregister_busy` | **stays**: plugin registration |
| `tx_create_free_mix`, `rx_create_free_mix` | `SessionVideo.create_and_free` |
| `tx_create_free_max`, `rx_create_free_max` | `SessionVideo.most_sessions` |
| `tx_create_expect_fail`, `rx_create_expect_fail` | `SessionVideo.wrong_settings`. There is no `num_port` |
| `tx_create_expect_fail_fb_cnt`, `rx_create_expect_fail_fb_cnt` | `SessionVideo.wrong_settings` |
| `digest_1080p_s1` | `SessionVideo.digest_each_conversion`, `SessionVideo.payload_type_and_ssrc`, `SessionVideo.timing_parser` |
| `digest_1080i_s2` | `SessionVideo.digest_1080i_s2`, `SessionVideo.timing_parser`. Not the time when a field arrives |
| `digest_1080p_fail_interval` | `SessionVideo.converter_plugin_fails` |
| `digest_1080p_timeout_interval` | `SessionVideo.converter_plugin_is_late` |
| `digest_1080p_internal_s2` | `SessionVideo.digest_convert_s2`, on `kernel:lo` at half the rate |
| `digest_1080p_no_convert_s2` | `SessionVideo.digest_no_convert_s2` |
| `digest_1080p_packet_convert_s2` | **later**: slices. There is no choice of how MTL converts |
| `digest_1080p_convert_block_s1`, `digest_1080p_convert_block_no_nt_s1` | **later**: slices |
| `rx_ext_digest_1080p_no_convert_s2` | **later**: memory of the program |
| `rx_create_expect_fail_packet_convert_ext_frame` | **later**: memory of the program |
| `ext_digest_1080p_no_convert_s2`, `ext_digest_1080p_convert_s2` | **later**: memory of the program |
| `rx_dedicated_ext_digest_1080p_convert_s2` | **later**: memory of the program |
| `ext_digest_1080p_convert_with_padding_s2` | **later**: memory of the program. `SessionVideo.digest_line_gap` has gaps between the lines without conversion |
| `rx_dedicated_ext_digest_1080p_convert_with_padding_s2` | **later**: memory of the program |
| `ext_digest_1080p_packet_convert_with_padding_s2` | **later**: memory of the program |
| `digest_user_meta_s2` | **later**: user metadata. `SessionVideo.digest_each_packing` has the packing |
| `digest_rtcp_s1` | **partly**: `SessionVideo.retransmit` has 320x180 at 25 fps and loses 2 % on `kernel:lo`, the old case has 1080p59.94 and 10 %. `SessionVideo.digest_each_packing` has the packing |
| `transport_yuv422p10le` | `SessionVideo.digest_planar_on_the_wire` |
| `tx_ext_frame_manual_release_two_phase` | **later**: memory of the program |
| `put_frame_abort` | `SessionVideo.release_without_submit` |
| `redundant_stats` | `SessionVideo.two_legs` |
| `rx_get_stats_concurrent_free_no_uaf`, `rx_reset_stats_concurrent_free_no_uaf` | **not doubled**: the free must be the last call of a session, and there is no reset |
| `tx_no_epoch_drop` | **partly**: the API does not count frame times in which nothing was sent. The `digest` cases check the rate, and that no frame was late |
| `tx_user_pacing_no_epoch_drop` | `SessionVideo.media_time` |
| `query_params` | `SessionVideo.frames_and_info`. The pacing values and the scheduler: **not doubled** |
| `frame_cpuva_memcpy` | **stays**: only test of `st_frame_addr_cpuva()` and `mtl_memcpy_action()` |
| `session_stats_reset` | **not doubled**: there is no reset. The `digest` cases check the frames, packets and bytes |
| `update_source_and_destination` | `SessionVideo.update_destination`, `SessionVideo.update_source` |
| `rx_timing_parser_critical` | **later**: the limits of the timing parser. `SessionVideo.timing_parser` has the measurement |
| `rx_pcapng_dump` | **later**: packet dump |

### `St22p`

| Old case | New case |
| --- | --- |
| `codec_plugin_register_unregister` | **stays**: plugin registration |
| `plugin_unregister_busy_tx`, `plugin_unregister_busy_rx` | **stays**: plugin registration |
| `tx_create_free_mix`, `rx_create_free_mix` | `SessionCompressed.create_and_free` |
| `tx_create_free_max`, `rx_create_free_max` | `SessionCompressed.most_sessions` |
| `tx_create_expect_fail`, `rx_create_expect_fail` | `SessionCompressed.wrong_settings`. There is no `num_port` |
| `tx_create_expect_fail_fb_cnt`, `rx_create_expect_fail_fb_cnt` | `SessionCompressed.wrong_settings` |
| `tx_query_params`, `rx_query_params` | `SessionCompressed.frames_and_info` |
| `digest_st22_1080i` | `SessionCompressed.digest_plugin_1080i`, `SessionCompressed.digest_codestream_1080i` |
| `digest_st22_4k_s1` | `SessionCompressed.digest_plugin_4k`, on `kernel:lo` at 25 fps |
| `digest_st22_s2` | `SessionCompressed.digest_plugin_s2`. The user timestamps: `SessionCompressed.media_time`, without a plugin |
| `digest_st22_1080p_fail_interval` | `SessionCompressed.plugin_fails` |
| `digest_st22_1080p_timeout_interval` | `SessionCompressed.plugin_is_late` |
| `digest_st22_1080p_rand_size` | `SessionCompressed.plugin_changes_the_size` |
| `digest_st22_s2_rtcp` | **partly**: `SessionCompressed.retransmit` has one stream of 200 kB frames at 50 fps on `kernel:lo`, the old case has two of 1080p with a codec plugin, on a card too |
| `St22pRtcp.digest_s2_2pct_burst_loss` | `SessionCompressed.retransmit` loses 2 %, but not in bursts. The bursts are a known bug of the engine: **stays** |
| `St22pRtcp.digest_s2_after_two_tx_sessions_freed` | **stays**: the queues of the engine |
| `digest_st22_s2_ext` | **later**: memory of the program |
| `receive_incomplete_derive` | **partly**: `SessionCompressed.incomplete_frames` needs `kernel:lo` |
| `digest_derive_s2` | `SessionCompressed.digest_codestream_s2`. A receiver of codestreams has no default size |
| `rx_update_source` | `SessionCompressed.update_source` |
| `tx_update_destination` | `SessionCompressed.update_destination` |
| `rx_pcapng_dump` | **later**: packet dump |
| `put_frame_abort` | `SessionCompressed.release_without_submit` |
| `tx_drop_when_late` | `SessionCompressed.plugin_late_frames` |

### `St30p`

| Old case | New case |
| --- | --- |
| `tx_create_free_mix`, `rx_create_free_mix` | `SessionAudio.create_and_free` |
| `tx_create_free_max`, `rx_create_free_max` | `SessionAudio.most_sessions` |
| `tx_create_expect_fail`, `rx_create_expect_fail` | `SessionAudio.wrong_settings`. There is no `num_port` |
| `digest_s3` | `SessionAudio.digest_s6`, `SessionAudio.frames_and_info`, `SessionAudio.wake_fd`. Not the TX queue for one session |
| `digest_s3_block` | `SessionAudio.digest_s6` |
| `put_frame_abort` | `SessionAudio.release_without_submit` |
| `frame_is_late` | `SessionAudio.late_frames`. There is no call that asks before the submit |
| `redundant_stats` | `SessionAudio.two_legs` |
| `rx_simulate_pkt_loss` | **partly**: `SessionAudio.incomplete_frames` needs `kernel:lo` |
| `tx_no_epoch_drop` | **partly**: the API does not count frame times in which nothing was sent. The `digest` cases check the rate, and that no frame was late |
| `tx_user_pacing_no_epoch_drop` | `SessionAudio.media_time` |
| `session_stats_reset` | **not doubled**: there is no reset. The `digest` cases check the frames, packets and bytes |
| `update_source_and_destination` | `SessionAudio.update_destination`, `SessionAudio.update_source` |

### `St40p`

| Old case | New case |
| --- | --- |
| `put_frame_abort` | `SessionAnc.release_without_submit` |
| `frame_is_late` | `SessionAnc.late_frames`. There is no call that asks before the submit |
| `redundant_stats` | `SessionAnc.two_legs` |
| `tx_no_epoch_drop` | **partly**: the API does not count frame times in which nothing was sent. The `digest` cases check the rate, and that no frame was late |
| `tx_user_pacing_no_epoch_drop` | `SessionAnc.media_time` |
| `session_stats_reset` | **not doubled**: there is no reset. The `digest` cases check the frames, packets and bytes |
| `update_dest_and_source` | `SessionAnc.update_destination`, `SessionAnc.update_source` |
| `tx_create_free_mix`, `rx_create_free_mix` | `SessionAnc.create_and_free` |
| `tx_create_free_max`, `rx_create_free_max` | `SessionAnc.most_sessions` |
| `tx_create_expect_fail`, `rx_create_expect_fail` | `SessionAnc.wrong_settings`. There is no NUMA setting |
| `digest_non_block` | `SessionAnc.digest`, `SessionAnc.frames_and_info`, `SessionAnc.wake_fd` |

### NoCtx cases

These cases start MTL in a special way, or check the time of packets on a network card. None of them has a second copy here.

| Old cases | What they wait for |
| --- | --- |
| `init_mode_*`, `init_*_queues*`, `uninit_rx_only_64_queues_is_fast`, `tx_queue_cnt_24`, `st20_tx_tiny_frame_*`, `st20_tx_rl_130_rates_one_at_a_time`, `st20_tx_tasklet_sleep_idle_peer` | Nothing: they test the engine |
| `st20p_*_mono_pool_*`, `st20p_tsc_pacing_*`, `st20p_tx_packets_are_spread_*` | Nothing: they test the engine. Their frames can come from this API |
| `st20p_tx_epoch_*`, `st20p_redundant_1080p59_s8_equal_vrx_margin`, `st20p_rl_staged_overload_is_loud` | The number of frame times in which nothing was sent |
| `st20p_default_timestamps*`, `st30p_default_timestamps`, `st20p_user_pacing*`, `st30p_user_pacing` | The time when the card got the first packet: `mtl_frame` does not have it. `Session*.media_time` checks the frame number and the RTP time |
| `st40p_user_pacing*` | The same, for its limit of 1 ms. The rest is in `SessionAnc.media_time`, with the jitter |
| `st20p_exact_user_pacing`, `st40p_exact_user_pacing` | **Not doubled**: the API sends video and ANC only at frame times |
| `st20p_tx_multithread_stability` | Nothing: many threads can acquire frames of one session. The unit tests cover this |
| `st20p_redundant_latency_*`, `st30p_redundant_latency*` | `st20p_redundant_latency_*`: simulated loss. `st30p_redundant_latency*`: nothing, `delay_ns` can make one leg later. They need four ports of network cards |
| `st40p_rx_auto_detect_interlace` | Automatic format detection |
| `st40i_*` | ANC in more than one packet |

## Features that are missing

An old case comes back as a `Session*` case when the API has the feature:

- The time when the card got the first packet of a frame, and the number of frame times in which nothing was sent.
- Memory of the program for frames.
- Slices: a part of a frame before the rest is there.
- User metadata, automatic format detection, vsync events, packet dump, simulated loss, and the limits of the timing parser.
