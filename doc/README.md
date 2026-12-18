# Documentation Map

Start here. Each folder holds the documents of one topic.

## First Steps

To run your first ST 2110 stream on Linux, read these documents in this order:

1. [Build Guide](getting_started/build.md): on Ubuntu, `./script/mtl_install.sh --quickstart` installs the build packages, DPDK, the NIC drivers, the Media Transport Library and the sample applications in one command.
2. [Run Guide](getting_started/run.md): set up the IOMMU, the NIC ports and hugepages, then run the sample application.
3. The [NIC Driver Guide](getting_started/nic_drivers.md) tells which driver each NIC uses, and the few cases where you must act. For an Intel® I226-V, read the [I226-V Guide](getting_started/i226.md).

If a step fails, see [Troubleshooting and FAQ](getting_started/troubleshooting.md). The [scripts README](../script/README.md) tells what each script of `script/` does.

The [Design Guide](design.md) tells how the library works inside.

## Folders

| Folder | Documents |
| --- | --- |
| [getting_started/](getting_started/) | [Build Guide](getting_started/build.md), [NIC Driver Guide](getting_started/nic_drivers.md), [Run Guide](getting_started/run.md), [Troubleshooting and FAQ](getting_started/troubleshooting.md), [Advanced Build Guide](getting_started/build_advanced.md), [I226-V Guide](getting_started/i226.md), [JSON Configuration Guide](getting_started/configuration_guide.md) of the sample application |
| [platforms/](platforms/) | Other places to run the library: [Windows build](platforms/build_WIN.md) and [Windows run](platforms/run_WIN.md), [Linux VM](platforms/vm.md), [Windows VM](platforms/vm_WIN.md), [AWS](platforms/aws.md), [Intel® SDM appliance](platforms/sdm_appliance.md) |
| [features/](features/) | Optional functions of the library: [color format convert](features/convert.md), [DMA for video RX](features/dma.md), [external frame API](features/external_frame.md), [GPU frame buffers](features/gpu.md), [PTP time](features/ptp.md), [plugins](features/plugin.md), [RTCP retransmission](features/rtcp.md) |
| [IPMX/](IPMX/) | [IPMX user guide](IPMX/IPMX.md): IPMX (VSF TR-10) senders and receivers of ST 2110-20 and JPEG XS video, the build, the API, RxTxApp and the validation |
| [performance/](performance/) | [CPU isolation](performance/isolation.md), [lcore guide without the Manager](performance/shm_lcore.md), [ST 2110 compliance result](performance/compliance.md), [benchmark](performance/performance.md) |
| [debugging/](debugging/) | [Session statistics](debugging/stats_guide.md), [USDT probes](debugging/usdt.md), [AddressSanitizer](debugging/asan.md) |
| [experimental/](experimental/) | Other network backends and features: [kernel socket](experimental/kernel_socket.md), [native AF_XDP](experimental/xdp.md), [DPDK AF_XDP PMD](experimental/af_xdp.md), [DPDK AF_PACKET PMD](experimental/af_packet.md), [header split](experimental/header_split.md), [kernel network tuning](experimental/performance_optimizations.md) |
| [tests/](tests/) | The design of the tests: [overview and CI](tests/README.md), [unit](tests/unit.md), [integration](tests/integration.md), [acceptance](tests/acceptance.md), [fuzz](tests/fuzz.md), [test plan](tests/test_plan.md) |
| [development/](development/) | For contributors: [coding standard](development/coding_standard.md), [how a video session works](development/video_session.md), how to run the [unit](development/unit_quickstart.md), [integration](development/integration_quickstart.md), [acceptance](development/acceptance_quickstart.md) and [fuzz](development/fuzz_quickstart.md) tests and the [test tools](development/test_tools.md), [CI runner setup](development/ci_runner_setup.md), [comparison of two builds in CI](development/perf_compare.md) and [its metrics](development/perf_compare_metrics.md), [CI/CD proposal](development/cicd_setup_proposition.md), [Doxygen API documentation](development/doxygen.md) |

## Other Folders

- [`doxygen/`](doxygen/): the pages of the API documentation.
- [`png/`](png/): the images of the documents.
- [`sphinx/`](sphinx/): the build of the documentation site. See the [Build Documentation Guide](sphinx/build_docs.md).

The plugins of FFmpeg, GStreamer and OBS have their documents in [ecosystem/](../ecosystem/).
