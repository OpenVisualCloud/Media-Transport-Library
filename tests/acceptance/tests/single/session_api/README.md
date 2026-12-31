# Tests of the session API

These tests run the same streams as the older ones, but through `mtl_session.h`. RxTxApp gets the option `--session_api`. The old tests stay until the old API goes away.

| File | Tests |
| --- | --- |
| `test_video.py` | ST 2110-20 |
| `test_compressed.py` | ST 2110-22, JPEG XS |
| `test_audio.py` | ST 2110-30 |
| `test_anc.py` | ST 2110-40 |
| `test_mixed.py` | Video, audio and ANC in one instance of MTL |
| `test_result.py` | RxTxApp ends with an error if a stream has the wrong rate |
| `test_ffmpeg_devices.py` | The FFmpeg devices `mtl_session_*` |
| `test_gstreamer.py` | The GStreamer elements `mtl_session_*` |
| `conftest.py` | `SessionRxTxApp`, the fixture `stream` that runs one stream, and `Loopback` for the FFmpeg and GStreamer tests |

`SessionRxTxApp` checks the exit code and the result line of each sender in each run. The receiver alone is not enough: MTL drops late frames, and the rate of the others is right. So the receiver says OK when a sender with a wrong clock drops its frames.

No case has the mark `smoke` yet, so a pull request does not run them. After the first good run on the cards, these get it:

- `test_video.py::test_fps`, p29
- `test_audio.py::test_channels`, PCM16-M
- `test_anc.py::test_unicast`, text_p59

The nightly runs this directory on each card.

## Old cases without a new one

Only the RxTxApp cases have a new version. The API of the FFmpeg and GStreamer plugins does not change with `--session_api`.

| Old cases of `tests/single/` | Number | Reason |
| --- | --- | --- |
| Each case with `application = ffmpeg` or `gstreamer`; `gstreamer/`, `cross_app/`, `st20p/test_format.py`, `test_rgb24.py`, `test_rgb24_multiple.py` | all | They test the plugins on the old API. `cross_app/` starts RxTxApp from the FFmpeg and GStreamer adapters, which cannot add the option |
| `backends/`, `xdp/`, `kernel_socket/pmd_kernel/`, `kernel_lo_st20p/test_kernel_lo_st20p_refactored.py`, `kernel_lo_st22p/` | 19 | They test the backend. `test_rtcp` and `test_mixed.py` use `kernel:lo` |
| `st20p/test_pacing_way.py` | 24 | It tests the engine. `test_interlace` has the SD stream |
| `st20p/test_rss_mode.py`, `rss_mode/` | 20 | They test the engine |
| `st20p/test_mono_pool.py` | 1 | It tests the engine. `test_multisession` has the parallel sessions |
| `ptp/`, all but ParkJoy_1080p on VFs | 5 | They test the engine. `test_ptp` is the one case here |
| `dma/`: `test_dma_setup_get` | 1 | It tests a script |
| `test_quick_perf.py` | 3 | It is a performance test, and the time of a PR is short |
| `st20p/test_pacing.py`, `linear` | 3 | The API has narrow and wide only |
| `rx_timing/` | 8 | `--rx_timing_parser` is refused: the API gives the values of each frame, but the library logs no statistics |
| `st20/` | 3 | The API has no RTP level and no exact send time. `test_media_time` tests the send times |
| `st40p/test_st40p.py`: `test_st40p_rtcp` | 1 | Only video sends lost packets again |
| `st22p/`, `H264_CBR` | 12 | The old cases always skip. `test_h264_copy` in `test_ffmpeg_devices.py` sends H.264 |

These cases have a new version that differs:

| Old cases | Difference |
| --- | --- |
| `st20p/test_integrity.py`, `test_interlace.py` | They use linear pacing. Here it is narrow. `test_interlace` also compares the content |
| `kernel_socket/kernel_lo_st20p/test_kernel_lo_st20p_rtcp_nack.py` | It runs for 90 s. `test_rtcp` runs for the time of the test configuration, 60 s |
| `st20p/test_multisession.py` | RxTxApp skips there. Here it runs two sessions |
| `st20p/test_format_conversion.py`: 8K | The old case asks for a compliance check, which 8K never gets |
| `st20p/test_multicast.py`, `test_st20p_422p10le`; `st22p/test_codec.py`; `st30p`: format, integrity, multicast, 48 kHz | They send the same stream as another old case. Here each stream runs once |

No case has the mark `low_bandwidth`, so the i225 card runs none. These old cases have it: `st20p/test_fps.py` p29, `st22p/test_fps.py` p29, `test_st30p_format` PCM8 and `test_st40p_basic` text_p59.

## What can go with the old API

- All of `st20p/`, `st22p/`, `st30p/`, `st40p/`, `st20/`, `rx_timing/`, `kernel_socket/kernel_lo/` and `kernel_socket/kernel_lo_st20p/test_kernel_lo_st20p_rtcp_nack.py`, except the files of the next item. The FFmpeg and GStreamer cases in them go when the plugins use the new API.
- Not the tests of the engine: `backends/`, `xdp/`, `rss_mode/`, `dma/`, `ptp/`, the rest of `kernel_socket/`, `test_quick_perf.py`, `st20p/test_pacing_way.py`, `test_rss_mode.py` and `test_mono_pool.py`. They need `--session_api` first.
- Not `tests/dual/`. `st20p/`, `st30p/`, `st40p/` and `ffmpeg/` there use the old sessions, and have no new version yet. `mtl_engine/RxTxApp.py` and `ffmpeg_app.py` start RxTxApp for them, and need `--session_api` first. `performance/` can run the new sessions with `--sut_app_args=--session_api`.

These places name the old files and must change with them:

- `.github/workflows/nightly.yml`: the legs `st22p`, `st30p`, `st40p` and `rx_timing`, the 4 shards of `st20p`, and the list `no_capture`.
- `doc/tests/test_plan.md`, `doc/tests/acceptance.md` and `doc/development/acceptance_quickstart.md`.
- `.github/instructions/mtl-acceptance-authoring.instructions.md` (`st20p/test_fps.py` is its reference test) and `mtl-acceptance-tests.instructions.md`.
- The example commands in `.github/scripts/setup_acceptance.sh`, `.github/scripts/acceptance_setup.sh` and `.github/mcp/mtl_acceptance_mcp_server.py`.
