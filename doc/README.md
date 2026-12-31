# Documentation Map

Start here. Find your task in the table. Below it is a list of all folders.

## I Want To

| I want to | Start here |
| --- | --- |
| try MTL now, without a network card | [Your first stream in 10 minutes](guide/first_stream.md) |
| write a program that sends or receives | [Guide to the session API](guide/README.md) |
| copy a program: player, recorder, live source, forwarder, monitor | [Recipes](guide/recipes.md) |
| keep video, audio and captions in step | [Time](guide/time.md) |
| send on two network paths | [Two network paths](guide/redundancy.md) |
| find out why there is no picture | [Errors and numbers](guide/errors.md) |
| move an old program (`st20p_*`, `st20_*` and the like) | [From the old API](guide/from_old_api.md) |
| set up a computer with a network card | [Build Guide](getting_started/build.md), then [Run Guide](getting_started/run.md). The [NIC Driver Guide](getting_started/nic_drivers.md) tells which driver a card uses |
| solve a problem of the setup | [Troubleshooting and FAQ](getting_started/troubleshooting.md) |
| use FFmpeg, GStreamer or OBS | [The plugins](../ecosystem/) |
| use Python or Rust | [Python](../python/README.md), [Rust](../rust/README.md) |
| know how MTL works inside | [Design Guide](design.md) |
| change MTL | [Coding standard](development/coding_standard.md), [tests](tests/README.md) |

## The API

![New programs call the session API. The old API, pipeline and session-level, will be deprecated. All of them use the same MTL core.](png/guide/which_api.svg)

| API | State | For |
| --- | --- | --- |
| [Session API](guide/README.md), `mtl_session.h` | recommended. Still marked experimental: build your program again with each release | all new programs: all media with the same calls |
| [Old API](old_api/README.md), `st20p_*`, `st20_*` and others | will be deprecated in the next release | only what the session API [does not have yet](guide/limits.md#not-there-yet) |

## Folders

| Folder | Documents |
| --- | --- |
| [guide/](guide/) | **[Session API](guide/README.md)**, recommended: [first stream](guide/first_stream.md), [how it works](guide/how_it_works.md), [send](guide/sending.md), [receive](guide/receiving.md), [time](guide/time.md), [video](guide/video.md), [compressed video](guide/compressed.md), [audio](guide/audio.md), [ancillary data](guide/anc.md), [two network paths](guide/redundancy.md), [errors and numbers](guide/errors.md), [threads](guide/threads.md), [recipes](guide/recipes.md), [from the old API](guide/from_old_api.md), [limits](guide/limits.md) |
| [old_api/](old_api/) | **[Old API](old_api/README.md)**, will be deprecated: [pipeline API](old_api/pipeline.md), [session-level API](old_api/session_level.md), [options](old_api/options.md) |
| [getting_started/](getting_started/) | [Build Guide](getting_started/build.md), [NIC Driver Guide](getting_started/nic_drivers.md), [Run Guide](getting_started/run.md), [Troubleshooting and FAQ](getting_started/troubleshooting.md), [Advanced Build Guide](getting_started/build_advanced.md), [I226-V Guide](getting_started/i226.md), [JSON Configuration Guide](getting_started/configuration_guide.md) of the sample application |
| [platforms/](platforms/) | Other places to run the library: [Windows build](platforms/build_WIN.md) and [Windows run](platforms/run_WIN.md), [Linux VM](platforms/vm.md), [Windows VM](platforms/vm_WIN.md), [AWS](platforms/aws.md), [Intel® SDM appliance](platforms/sdm_appliance.md) |
| [features/](features/) | Optional functions of the library: [color format convert](features/convert.md), [DMA for video RX](features/dma.md), [external frame API](features/external_frame.md), [GPU frame buffers](features/gpu.md), [PTP time](features/ptp.md), [plugins](features/plugin.md), [RTCP retransmission](features/rtcp.md) |
| [performance/](performance/) | [CPU isolation](performance/isolation.md), [lcore guide without the Manager](performance/shm_lcore.md), [ST 2110 compliance result](performance/compliance.md), [benchmark](performance/performance.md) |
| [debugging/](debugging/) | [Session statistics](debugging/stats_guide.md), [USDT probes](debugging/usdt.md), [AddressSanitizer](debugging/asan.md) |
| [experimental/](experimental/) | Other network backends and features: [kernel socket](experimental/kernel_socket.md), [native AF_XDP](experimental/xdp.md), [DPDK AF_XDP PMD](experimental/af_xdp.md), [DPDK AF_PACKET PMD](experimental/af_packet.md), [header split](experimental/header_split.md), [kernel network tuning](experimental/performance_optimizations.md) |
| [tests/](tests/) | The design of the tests: [overview and CI](tests/README.md), [unit](tests/unit.md), [integration](tests/integration.md), [acceptance](tests/acceptance.md), [fuzz](tests/fuzz.md), [test plan](tests/test_plan.md) |
| [development/](development/) | For contributors: [coding standard](development/coding_standard.md), [how a video session works](development/video_session.md), how to run the [unit](development/unit_quickstart.md), [integration](development/integration_quickstart.md), [acceptance](development/acceptance_quickstart.md) and [fuzz](development/fuzz_quickstart.md) tests and the [test tools](development/test_tools.md), [CI runner setup](development/ci_runner_setup.md), [comparison of the performance of two versions](development/perf_compare.md), [Doxygen API documentation](development/doxygen.md) |

## Other Folders

- [`doxygen/`](doxygen/): the pages of the API documentation.
- [`png/`](png/): the images of the documents.
- [`sphinx/`](sphinx/): the build of the documentation site. See the [Build Documentation Guide](sphinx/build_docs.md).

The plugins of FFmpeg, GStreamer and OBS have their documents in [ecosystem/](../ecosystem/).
