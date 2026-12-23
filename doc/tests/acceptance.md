# Acceptance Tests

The acceptance tests are the pytest suite in `tests/acceptance/`. They run the MTL applications end-to-end on real NIC ports. They check the application output, the received media and the packets on the wire. This document gives the design of the suite. [Acceptance tests: setup and run](../development/acceptance_quickstart.md) tells how to set up a host and run the suite.

## Overview

### What the suite tests

- ST 2110-20 (the `st20p` pipeline API and the RTP-level `st20` API), ST 2110-22 (`st22p`), ST 2110-30 (`st30p`) and ST 2110-40 (`st40p`). The `st40p` suite also sends and receives ST 2110-41 fast metadata (`fast_metadata`).
- ST 2022-7 redundancy.
- The FFmpeg and GStreamer plugins of MTL.
- The DMA, kernel-socket, native AF_XDP and virtio-user backends.
- MtlManager, the internal PTP of MTL, the RSS modes, and the RX timing parser.
- Performance sweeps, and the comparison of two builds (perf-compare).
- The EBU LIST compliance verdict of the captured packets.

Three applications send and receive the streams: RxTxApp, FFmpeg with the MTL plugin, and GStreamer with the MTL plugin. An adapter in `mtl_engine/` drives each application. A test does not call the library API.
It starts the applications as processes, and reads their output, the received files and the captured packets. [Which tier for a new test](README.md#which-tier-for-a-new-test) compares the test tiers.

RxTxApp is the sample TX and RX application of MTL. MtlManager is the privileged daemon that each MTL application connects to. EBU LIST is the open-source ST 2110 analyzer that gives the compliance verdict. The SUT (system under test) is the host with the role `sut`.
The PHC is the PTP hardware clock of a NIC. PF and VF are the SR-IOV physical and virtual functions of a NIC. mfd is the Intel `mfd-*` family of test libraries that gives access to a host ([Remote execution](#remote-execution)).

### Hosts

Each host needs an Intel E810, E830 or E835 NIC. The suite connects to each host over SSH, also to the local host. CI also runs a low-bandwidth subset of the smoke tests on an i225 card (2.5 GbE).

| Requirement | Rule |
| --- | --- |
| Root access to each host | The NIC, VFIO, capture, clock and hugepage setup need it. No check runs before the tests |
| The build in `.local_install/` | Each application path is in it, not in `build/` (`mtl_engine/const.py`) |
| Hugepages, a supported NIC | The host fixtures prepare them |
| SR-IOV | VF mode needs it |
| A capture NIC on its kernel driver | The capture needs it |
| Separate IOMMU groups | PF mode with capture needs them. Else the test fails |
| The order and the cables of the topology | A convention. The automatic selection cannot verify a cable |
| The media files | A missing file skips the test |
| An EBU LIST server | A test with compliance needs it |
| FFmpeg and GStreamer builds | Only their tests need them |
| A PTP grandmaster | Only a real network PTP claim needs it |

`.github/scripts/acceptance_setup.sh status` checks these requirements, and `setup` prepares them: [Automated setup](../development/acceptance_quickstart.md#automated-setup).

| | Single host | Dual host |
| --- | --- | --- |
| Tests | `tests/single/` | `tests/dual/` |
| Topology | One host, role `sut` | Two hosts, roles `sut` and `client` |
| Traffic | TX on `network_interfaces[0]`, RX on `network_interfaces[1]` of the same host | TX on one host, RX on the other host, over the wire. The run validates the two applications |
| Capture and compliance | Yes, on the receive-side PF | No. A request for compliance fails at once, and does not skip. The performance sweep has its own EBU LIST pass (`--perf_compliance`) |
| CI | The PR smoke tests and the nightly | The performance and perf-compare workflows on a pair of performance hosts |

## Layout

| Path | Contains |
| --- | --- |
| `conftest.py` | Each fixture of the suite ([Fixtures](#fixtures)), and the command-line options |
| `pytest.ini` | The markers, the log file `pytest.log`, and the pytest cache directory |
| `requirements.txt` | The Python packages of the suite |
| `tests/single/`, `tests/dual/` | The single-host and dual-host suites, one directory for each protocol or backend |
| `tests/xfail.py` | Checks for known MTL issues. Each check marks the case `xfail` and records the issue for the report |
| `mtl_engine/` | The adapters, the media registry, the compliance and the integrity sessions: [Test engine](#test-engine) |
| `common/` | Host control, the integrity tools, the FFmpeg handler, the reports: [Common helpers](#common-helpers) |
| `configs/` | The two configuration files, their examples and their generator: [Configuration](#configuration) |
| `compliance/` | The EBU LIST client (`compliance_client.py`, `upload_pcap.py`): it uploads a pcap file and reads the report |
| `create_pcap_file/` | The packet capture: `netsniff.py` (`NetsniffRecorder`) and `tcpdump.py` |
| `fuzzing/` | `test_fuzzing.py`: runs each libFuzzer target of `tests/fuzz` as one pytest case ([fuzz tests](fuzz.md)) |
| `tools/` | `gen_acceptance_assets.py`: synthetic media for a local diagnostic run |
| `docs/` | A link to the [test strategy](#test-strategy) |

### Single-host suites

Each directory of `tests/single/` tests one protocol or one backend. One source sends to one destination on the same host.

| Directory | What it tests |
| --- | --- |
| `backends/` | The kernel-socket, native AF_XDP (also zero copy) and virtio-user backends. Each case asserts the port type that MTL resolved, because MTL can fall back to another backend and still start |
| `cross_app/` | One TX application to a different RX application (RxTxApp, FFmpeg, GStreamer) at one baseline ST 2110-20 stream |
| `dma/` | DMA (DSA) offload: with `--dma_auto`, the st20p RX copies with a DMA device of its NUMA node. Also `mtl_dma_setup.sh get` |
| `gstreamer/` | `anc_format/`: the ST 2110-40 GStreamer elements: frame rates, sizes, and redundant progressive streams |
| `kernel_socket/` | The kernel-socket backend: kernel loopback with mixed media, with st20p and with st22p, RTCP NACK on st20p, and PMD and kernel-socket ports in one run |
| `manager/` | MtlManager runtime files: the modes of the directory and the socket, and no socket after a stop |
| `performance/` | Capacity sweeps on 1 to 4 NICs, TX only and TX with RX. `test_rx_two_ports.py`: receive at the rate of two 100GbE ports. `test_rx_gpu.py`: process each received frame on a GPU |
| `ptp/` | The internal PTP of MTL, with ST 2110-20 across interface profiles |
| `rss_mode/` | The RSS modes, for audio and for video |
| `rx_timing/` | The RX timing parser (ST 2110-21) for video formats and replicas, in an exclusive CPU partition |
| `st20/` | ST 2110-20 RTP-level TX user pacing |
| `st20p/` | ST 2110-20 pipeline: formats, format conversion, input formats, frame rates, resolutions, interlace, pacing, pacing way, packing, ST 2022-7 redundancy, multicast, many sessions, RSS, RGB24, integrity, drop when late, mono pool, transport format |
| `st22p/` | ST 2110-22 compressed video: codec, format, frame rate, interlace, quality, ST 2022-7 redundancy, unicast |
| `st30p/` | ST 2110-30 audio: integrity, channels, formats, packet time, sampling, multicast |
| `st40p/` | ST 2110-40 ancillary data: unicast, multicast with compliance, RTCP. ST 2110-41 fast metadata: DIT, K-bit, frame rate, payload type, byte-exact data items, multicast, ST 2022-7 redundancy, and the refusal of reserved DITs and static payload types. FFmpeg and GStreamer at both ends, and RxTxApp with GStreamer in each direction ([st40p streamer integrity check](#st40p-streamer-integrity-check)). `test_fast_metadata_workflows.py`: bit patterns of the DIT, the K-bit, the Length and the contents, a large object, sparse events with and without keep-alive packets (`fastmetadata_frame_every`, `fastmetadata_keep_alive`, RxTxApp only), lip sync with video, audio and ANC, and an outage of one ST 2022-7 path. Each multicast case that sends has the [ST 2110-41 wire check](#st-2110-41-wire-check), except the large object and the outage case |
| `virtio_user/` | No test file. The virtio-user cases are in `backends/` |
| `xdp/` | Native AF_XDP with mixed media (st20p, st30p and ancillary) |

There is no `single/ffmpeg/`, `single/udp/` or `invalid/` directory. The single-host FFmpeg and GStreamer cases are legs of the `st20p`, `st22p`, `st30p` and `st40p` suites: their `application` parameter selects the application. The ST 2022-7 cases are single-host: `st20p/test_redundant.py`, `st22p/test_redundant.py`, and the redundant cases of `gstreamer/anc_format/`.

### Dual-host suites

Each test of `tests/dual/` sends from one host to the other host. All tests except the performance sweep have the `dual` marker.

| Directory | What it tests |
| --- | --- |
| `ffmpeg/` | FFmpeg RX with FFmpeg TX or with RxTxApp TX, also RGB24 with one or many sessions |
| `gstreamer/` | GStreamer: ancillary formats, audio formats, video formats, video resolutions |
| `performance/` | `test_vf_perf_dualhost.py`: capacity sweeps. `test_perf_compare.py`: two builds side by side ([perf_compare.md](../development/perf_compare.md)) |
| `st20p/` | ST 2110-20: frame rates, integrity, interlace, pacing, packing, resolutions, multicast |
| `st30p/` | ST 2110-30: integrity, channels, formats, packet time, sampling, multicast |
| `st40p/` | ST 2110-40: test modes |

`mtl_engine/tests/` holds the tests of the engine itself: the oracles, the RxTxApp configuration and the [ST 2110-41 wire check](#st-2110-41-wire-check).

## Configuration

Two YAML files in `configs/` describe a run. Each pytest command names them with `--topology_config` and `--test_config`. [Configuration](../development/acceptance_quickstart.md#configuration) lists the keys and their defaults.

| File | Tells | Holds |
| --- | --- | --- |
| `topology_config.yaml` | Which hardware the run uses | The hosts and their roles (`sut`, `client`), the NIC ports of each host (`pci_device` and `interface_index`), the SSH connections, and `extra_info` for each host (`mtl_path`, `media_path`) |
| `test_config.yaml` | How the run behaves | `session_id`, `test_time`, `interface_type`, the RAM disks, `capture_cfg` (the capture and its NIC), `ebu_server` |

- `configs/gen_config.py` makes the two files from command-line arguments. It changes each PCI address (BDF) to its vendor:device ID. The setup script runs it.
- `configs/examples/` holds a minimal example of each file.
- The framework reads only the two files that the options name.
- The `test_config` fixture gives `test_config.yaml` to a test as a dictionary. A test reads it, and does not write to it.
- `session_id` selects the addresses of the run (`192.168.<session_id>.x`, multicast `239.1.<session_id>.x`), so two runs can share one network.

## Test engine

### Application adapters

`Application` (`application_base.py`) is the abstract base class. It holds all that does not depend on the application: the parameters, the start and the stop of the processes, the timeouts, the start time of PTP, and the oracle dispatch after the run. It does not know the JSON schema of RxTxApp or the arguments of FFmpeg. Each adapter implements four abstract methods:

| Method | Does |
| --- | --- |
| `get_app_name()`, `get_executable_name()` | Give the names of the application |
| `_create_command_and_config()` | Changes `self.params` into `(command, config_dict or None)` |
| `validate_results(fail_on_error)` | The application result oracle: [Application result](#application-result) |

`RxTxApp`, `FFmpeg` and `GStreamer` are siblings, not variants. They share the process control, not the behavior. RxTxApp writes a JSON configuration and runs one process. FFmpeg uses command arguments only, and runs one RX process and N TX processes.
GStreamer runs one RX and one TX `gst-launch-1.0` pipeline. An adapter cannot see the internals of another adapter, so a new adapter does not change the others.

### The run of a test

`execute_test()` is the one entry point. Three of its steps are not obvious from the code:

1. It makes a `CaptureIntent` one time. This is a frozen copy of what MTL must send, and the verdict compares it with the analyzer report. `self.params` can change, so the run does not read it again.
2. `_run_proc_group()` starts each `ProcSpec` (the command, the log path, and whether the process stops by itself) in sequence. It calls the hooks `after_first_start` and `after_last_start`, which start the capture. It stops an unbounded process with SIGINT, then SIGKILL. SIGINT lets DPDK run `rte_eal_cleanup` and release its VFIO group file descriptor.
3. `_finalize_run()` runs the compliance verdict and `validate_results()` independently, so a crash is reported also when the capture is not compliant. Then it raises one error.

An adapter that differs overrides a concrete method, and a comment tells why. `FFmpeg.execute_test()` and `GStreamer.execute_test()` override all of it. Their traffic starts only when the last process is up, so they start the capture on `after_last_start`.

### Legacy modules

`RxTxApp.py`, `ffmpeg_app.py` and `GstreamerApp.py` are procedural modules from before the adapters. The migration is not complete:

- `RxTxApp.py` (`execute_test()`, `execute_perf_test()`, `execute_dual_test()` and the output checks): all of `tests/dual/st20p`, `st30p`, `st40p` and `tests/single/performance/` use it. Do not confuse it with `rxtxapp.py`, the adapter.
- `ffmpeg_app.py`: `tests/dual/ffmpeg/` uses it, and `ffmpeg.py` still calls its command builders.
- `GstreamerApp.py`: `tests/dual/gstreamer/` and `tests/single/gstreamer/anc_format/` use it. The shared st20p, st30p and st40p tests use `gstreamer.py`.

Do not extend these modules, and do not add a test that imports `RxTxApp.py`. Use `Application`.

### perf-compare

`mtl_engine/perf_compare/` is the one engine that starts its processes itself. A round runs two builds at the same time on two hosts, each build with a TX and an RX instance.
Each instance needs what `execute_test()` does not give: a systemd unit with the cpuset and the memory nodes of its slot, its own L3 ways (CAT) when the two builds share a socket, and bpftrace collectors for each measurement window.
So it takes only the command and the configuration of `RxTxApp`, and `records.py` reads the stat dumps of libmtl window by window. Its test uses the `perf_compare` fixture and the steps of [What a test owns](#what-a-test-owns). [perf_compare.md](../development/perf_compare.md) gives the design.

### Modules

| Module | What it holds |
| --- | --- |
| `application_base.py`, `rxtxapp.py`, `ffmpeg.py`, `gstreamer.py` | `Application` and the adapters. `rxtxapp.py` also checks the RxTxApp output (`check_tx_output()`, `check_rx_output()`, the converter checks) |
| `config/universal_params.py`, `config/mappings.py` | The one vocabulary of the test parameters, and how each application translates it |
| `rxtxapp_config.py` | The template of the RxTxApp JSON configuration |
| `RxTxApp.py`, `ffmpeg_app.py`, `GstreamerApp.py` | The [legacy modules](#legacy-modules) |
| `execute.py` | Process control: `RaisingThread` (a thread that gives its exception to the caller), `AsyncProcess`, `call()`, `calls()`, `run()`, `run_in_background()`, `wait()`, `waitall()`, `killproc()`, `kill_stale_processes()`, `read_remote_log()`, and `log_fail()`, `log_info()`, `log_warn()`, `log_result_note()` |
| `const.py` | The log directories (`logs`, `logs/performance`), the `TESTCMD` log level, `FRAMES_CAPTURE`, the NIC family of each device ID, the TxPP families, and the `.local_install` path of each binary and library |
| `media_files.py` | The media registry: [Media](#media) |
| `media_creator.py` | Makes media files: video (GStreamer), audio (SoX), text, and an RFC 8331 ancillary file |
| `ramdisk.py` | `Ramdisk`: mounts, checks and unmounts a tmpfs RAM disk |
| `integrity.py` | Frame comparison by MD5 (`check_st20p_integrity()`, `check_st30p_integrity()`), frame and sample sizes, and the minimum frame count of a recording. A new validation method goes here, or into a new module |
| `integrity_session.py`, `pcap_compliance.py` | `IntegritySession` ([Media integrity](#media-integrity)), and `CaptureIntent`, `ComplianceSession`, `NO_COMPLIANCE` ([Packet compliance](#packet-compliance)) |
| `wire_compliance.py` | The EBU LIST pass of the performance sweep and of perf-compare, on the wire |
| `st2110_41_pcap.py` | The [ST 2110-41 wire check](#st-2110-41-wire-check) of the fast metadata streams in a pcap file |
| `performance_monitoring.py` | The performance oracle: frame rate, frames, throughput and cores |
| `cpu_layout.py` | The CPUs of the senders, the receivers and the application on the socket of a NIC |
| `gpu_perf.py` | The `gpu_perf` process, its result and the faults in it |
| `csv_report.py` | The CSV report: `csv_add_test()`, `csv_write_report()`, `update_compliance_result()`, `get_compliance_result()`. A new report format goes here |
| `stash.py` | The data of the current test: the result media and their cleanup, the result log, the issue, the result note |
| `ip_pools.py` | The IP address pools that `session_id` selects |
| `dma.py` | DMA devices: detection, NUMA check, setup (DSA, CBDMA and the other DMA engines that DPDK supports) |
| `rtcp_nack.py` | Crafted RTCP NACK datagrams for the TX retransmit path |
| `perf_compare/` | Two builds side by side: [perf-compare](#perf-compare) |

## Fixtures

The `pytest-mfd-config` plugin gives `topology`, `test_config` and `hosts`, the root of all other fixtures. Each arrow is a fixture argument. `nic_port_list` and `setup_interfaces` are independent, and a test requests each one directly.

```mermaid
flowchart TD
    A[topology / test_config / hosts<br/><i>pytest-mfd-config</i>] --> B[nic_port_list<br/>session VF pool -> host.vfs]
    A --> C[setup_interfaces<br/>InterfaceSetup, per test]
    A --> D[media_ramdisk / prepare_ramdisk<br/>tmpfs for media and pcaps]
    A --> E[mtl_manager<br/>MtlManager per host]
    A --> F[ptp_sync<br/>only for @pytest.mark.ptp]
    D --> G[media_file<br/>stage asset to ramdisk]
    G --> H[pcap_capture<br/>ComplianceSession]
    F --> H
    D --> H
```

The fixtures hold these rules, so a test does not:

- **Session VF pool.** `nic_port_list` makes up to six VFs on each PF of the run one time, and keeps them in `host.vfs` and `host.vfs_r`. A repeated SR-IOV teardown is slow, and can hang on a VFIO group that a process holds.
- **Ports for each test.** `setup_interfaces` gives an `InterfaceSetup`. A test asks for `"VF"`, `"PF"`, `"KERNEL"`, `"<n>VFxPF"`, mixed TX and RX types, a PMD and kernel-socket pair, or native AF_XDP ports. Its `cleanup()` releases only the ports that the test made, and binds the PFs to the kernel driver again.
- **Clean start.** Before the first test, the fixtures stop stray `ptp4l` and `phc2sys` daemons, kill old DPDK processes that hold `/dev/vfio/*`, remove the hugepage mappings, and register the libraries with `ldconfig`.
- **Cleanup.** A test calls `output_files.register(path)` to have a file removed. `--keep all|failed|none` selects the files that stay.
- **Media staging.** The media is on a shared mount, usually NFS at `/mnt/media`, that `media_path` or `extra_info.media_path` of a hostnames. A local host and a remote host use the same path.
  The `media_file` fixture copies the file to the tmpfs RAM disk, so disk I/O does not limit a test, and gives `(info_dict, staged_path)`. A missing source file skips the test, because it is a gap of the environment, not a product defect. A failed copy fails the test.

### Media

`mtl_engine/media_files.py` is the registry. Each entry has `filename`, `width`, `height`, `fps`, `file_format` (the pixel format) and `format` (the transport format). An NTSC rate is a rational string (`"5994/100"`). `parse_fps_to_pformat()` cuts it to the `pXX` label (`"p59"`), so compare with care when an analyzer reports the exact rational.

## Oracles

An oracle is a check that proves a pass. A pass of one oracle does not show that another oracle ran.

- Each test declares its oracles: the application result, the media integrity, the packet compliance, or a focused assertion of the selected behavior.
- A test that selects a path asserts the path that MTL resolved. A request for a pacing way, an RSS mode or a backend is not sufficient, because MTL can fall back to another path and continue to send.
- An oracle that is not available is explicit. Do not omit integrity or compliance silently to make a failing case pass. A lossy codec can use the application and compliance results when byte-exact integrity is not a valid property.

| Oracle | Code | Proves |
| --- | --- | --- |
| Application result | `validate_results()` of each adapter | The process ran, and its log and result markers are good |
| Media integrity | `mtl_engine/integrity_session.py`, `common/integrity/` | The received payload is the same as the source |
| Packet compliance | `mtl_engine/pcap_compliance.py`, `compliance/`, `mtl_engine/st2110_41_pcap.py` | The stream on the wire is valid ST 2110, with the expected schedule |
| Performance | `mtl_engine/performance_monitoring.py` | A workload holds a target session count or frame rate |

`csv_report.py` and `stash.py` record the results. They are not oracles.

### Application result

The adapter owns this check. RxTxApp parses the result markers of each session type from its output. FFmpeg checks the output of its mode (frame counts, file sizes). GStreamer checks the frame count of the RX recording and the RX rate that MTL logs for each interval.
The check proves the operation, not the payload or the compliance. The st40p recordings of FFmpeg and GStreamer have their own check: [st40p streamer integrity check](#st40p-streamer-integrity-check).

### Media integrity

`IntegritySession` gives one integrity verdict for one test, with the interface of `ComplianceSession`: `enabled`, `skip(reason)`, `evaluate(intent)`, `close()`. The `media_integrity` fixture makes the session, and a test gives it to `execute_test(integrity=media_integrity)`.
`Application._finalize_run()` evaluates it before `validate_results()` removes the RX file, so a test does not keep the output for the check. A test that does not request the fixture gets `NO_INTEGRITY`, an object that does nothing.

- `IntegrityIntent.kind` comes from the `session_type` of the application. It selects `FileVideoIntegrityRunner` (MD5 of each frame) for video, or `FileAudioIntegrityRunner` (sample buffers) for audio. The sizes come from `mtl_engine/integrity.py`.
- RxTxApp makes one intent for each st20p and st30p recording, and evaluates all of them, so one bad recording cannot hide another. st22p is lossy, and the other types have no check.
- Replica `k` of a receiver records to `<url>_<k>`, with its own intent. A test with `replicas > 1` divides `rx_max_file_size` by `replicas`, so the recordings fit the RAM disk together. FFmpeg with many sessions does the same: session `k` records to `<url>_<k>`.
- A test that requests `media_integrity` and does not dispatch it fails in teardown.
- The fixture is single-host only, because a dual-host run has no one `Application` that can own the verdict. The two dual-host integrity tests (`tests/dual/st20p/integrity/`, `tests/dual/st30p/integrity/`) call `check_st20p_integrity()` and `check_st30p_integrity()` of `mtl_engine/integrity.py` directly.

### Packet compliance

`ComplianceSession` gives one capture and one verdict for one test: `enabled`, `skip(reason)`, `arm(intent)`, `evaluate(intent)`, `close()`. `NO_COMPLIANCE` is the object that does nothing, so a caller does not check for `None`. `NetsniffRecorder` only captures, and holds no compliance state.

- The capture uses `netsniff-ng` on a NIC that stays on its kernel driver. It writes nanosecond pcap files with the hardware RX timestamps, so the packet spacing shows the wire and not the interrupts.
- The capture holds the packets of 4 frames (`FRAMES_CAPTURE`) by default. `capture_cfg.frames_number` or `capture_cfg.capture_time` changes it.
- `evaluate()` uploads the pcap file to EBU LIST. It fails the test when the report does not agree with the `CaptureIntent`: the ST 2110-21 schedule (narrow or narrow linear, also wide with the `allow_wide_compliance` marker), the packing mode, the resolution and the frame rate. It does not check the sampling and the bit depth, because EBU LIST reports YCbCr-4:2:2 10-bit for each video stream.
- A failed upload, a response that cannot be parsed, or a missing pcap file fails the test. The check never passes silently.
- A test that requests `pcap_capture` needs a verdict. It fails when `ebu_server` is not set. Only `capture_cfg.enable: false` turns the check off for the run. `pcap_capture.skip(reason)` turns it off for one test and records the reason.
- The fixture turns off the capture for media that EBU LIST cannot judge: 8K, 119.88 fps, and PCM8 audio.
- EBU LIST does not parse ST 2110-41. When the run sends fast metadata (`CaptureIntent.fast_metadata_streams`, "IP:PORT" of each stream), `evaluate()` gives the [ST 2110-41 wire check](#st-2110-41-wire-check) instead, and needs no `ebu_server`.
- A test that requests `pcap_capture` and does not dispatch it fails in teardown.

### Compliance is a TX-side oracle

EBU LIST measures what the TX side put on the wire. It tells nothing about how RX processes the traffic. So only a test of a TX-side parameter requests `pcap_capture`. A compliance verdict for each value of an RX-side parameter (for example `rss_mode`) wastes CI time and analyzer load, because the verdict is the same for each value.

Each test has one of the markers `tx_side`, `rx_side` or `tx_and_rx`. The marker names the property that the test validates, not the data flow: almost each single-host test sends and receives. An `rx_side` test must not request `pcap_capture`. No fixture enforces this rule, so the review enforces it.

### ST 2110-41 wire check

EBU LIST does not check ST 2110-41 (fast metadata). `mtl_engine/st2110_41_pcap.py` is the oracle of these streams. It reads the Ethernet frames of a pcap file (microseconds or nanoseconds) or of a pcapng file (Enhanced Packet Blocks), as `netsniff-ng` and `--pcapng_dump` write them. It keeps each timestamp in integer nanoseconds. A stream fails when it has one of these errors:

| Check | Clause | Error |
| --- | --- | --- |
| K1 | ST 2110-41:2024 §5.1 (p5) | Two packets are more than 500 ms apart, or the last packet of the stream is more than 500 ms before the stop time of the capture (`capture_end_ns`). With no stop time the checker takes the last packet; `pcap_capture` fails K1 for a timed capture with no stop time. The gap before the first packet of the stream is information only |
| K2 | ST 2110-41:2024 §5.2 (p5) | A marker bit is 1 |
| K3 | ST 2110-41:2024 §5.2 (p5) | A payload type is not 96-127 |
| K4 | ST 2110-10:2022 §6.3 (p9) | A UDP size, with the 8-octet UDP header, is more than 1460 octets, or an IP datagram is a fragment |
| K5 | ST 2110-41:2024 §5.4 (p6-7) | A payload is not a sequence of whole Data Item Packages: a Data Item Length of 0, a partial package, or bytes after the last package. The check skips the CSRC list, the RFC 8285 header extension and the RTP padding |
| K6 | ST 2110-41:2024 §8.5 (p9), §2 (p4) | A Data Item Type is in the reserved range 0x300000-0x3FEFFF. A reserved value "shall not be used" |
| K7 | ST 2110-41:2024 §7 (p8) | CINST is more than CMAX in the network compatibility model |
| RTP | ST 2110-41:2024 §5.2 (p5-6) | A packet has no RTP version 2 header, a header extension that is not RFC 8285, or a header or padding that goes past the end of the packet |
| capture | | The snap length cut a packet, so the check cannot read its payload |

The model of K7 uses exact fractions:

- Rnominal = (packets − 1) / (time of the last packet − time of the first packet). §7 says that the average "should" be taken over at least 10 s. A shorter capture gives a warning.
- TDRAIN = 1 / MAX(800, Rnominal × 1.1), and CMAX = MAX(4, INT(Rnominal / 43200)), with INT the integer part.
- The bucket drains one packet at each instant N × TDRAIN. A drain at the instant of an arrival comes before the arrival. The bucket is empty before the first packet.
- The capture fixture holds the capture clock on TAI (`capture_cfg.phc_sync`), so N × TDRAIN counts from the PTP epoch. `timescale="first"` counts from the first packet of the stream, for a capture clock that is not PTP.

Gaps in the RTP sequence numbers also give a warning: the capture can lose packets.

- `check_st2110_41(pcap_path, streams=["239.1.1.1:30000"])` gives one `StreamResult` for each stream: `ok`, `errors`, `warnings`, and the measurements. A test asserts `result.ok` and puts `result.report()` in the message.
- Capture at least 10 s. The checker reads a local file, so copy the pcap file from a remote capture host first.
- In a test, the `pcap_capture` fixture runs the check. `evaluate()` runs `python3 -m mtl_engine.st2110_41_pcap --json` on the capture host, and fails the test on an error of a stream. Then `pcap_capture.fast_metadata_results` holds the JSON result of each stream ("IP:PORT"), and the test compares `dit_counts`, `k_counts`, `item_len_min` and `item_len_max` with the values that TX sets.
- `NetsniffRecorder` reads the PHC of the capture interface (`phc_ctl get`) when the capture stops, and the check takes it as `--capture-end-ns`. A run with video or audio as well gets no EBU LIST verdict, and the session logs it.
- The capture of a run that sends fast metadata ends 5 s before the run, so that the stream lasts to the end of the capture (K1).
- With GStreamer the capture ends 10 s before the run. `mtl_st40p_rx` cannot stop while it waits for a frame (SDBQ-4575), so its TX must still send when the run stops it. An RxTxApp RX starts 5 s before the GStreamer TX and leaves the group at its end, and then the capture port gets no packet. `Application.fmd_test_time()` gives the run length for 13 s of capture.
- The fixture puts the capture clock on TAI (`capture_cfg.phc_sync`), and sets `capture_on_tai`. When it does not, the check uses `timescale="first"`.
- `pcap_capture.rtp_timestamps(["IP:PORT", ...])` gives `[capture ns, RTP timestamp]` at each change of the RTP timestamp of each stream, of any media type (`--rtp-timestamps`). The lip sync case compares the streams with it. The capture stays on the host until the teardown of the fixture.
- From the shell: `python3 -m mtl_engine.st2110_41_pcap file.pcap --dst 239.1.1.1:30000 --json`. The exit code is 0 when each stream passes. Its tests need no host: `python3 -m pytest --noconftest mtl_engine/tests/test_st2110_41_pcap.py`.

## Remote execution

The framework does not start a command directly. Each command goes through a host object of the `pytest-mfd-config` plugin.

| Package | Gives |
| --- | --- |
| `pytest-mfd-config` | The `topology`, `test_config` and `hosts` fixtures, and `TopologyModel` |
| `mfd-connect` | `SSHConnection`, `LocalConnection`, `execute_command`, `start_process`, `path` |
| `mfd-network-adapter` | `NetworkInterface`: `.name`, `.pci_address`, `.virtualization.get_current_vfs()` |
| `mfd-common-libs` | The log levels `TEST_FAIL`, `TEST_INFO` and `TEST_PASS` |

To move a suite to another machine, change `connection_type: LocalConnection` to `SSHConnection` in `topology_config.yaml`. No test changes. A dual-host test uses two host objects in place of one. So do not use `subprocess` or a fixed interface name: both fail when the host is not local. `host.topology.role` (`sut` or `client`) tells a dual-host test and the capture which host does what.

## Topology and interface rules

- **Single-host order.** `network_interfaces[0]` is the primary (TX) port, and `network_interfaces[1]` is the redundant (RX) port. Some fixtures use this order. Add other ports after these two, never before them.
- **Capture host.** The capture host is the host with the name `client`, else the first host.
- **Capture NIC.** The marker `@pytest.mark.sniff_interface_index(n)` has the first priority. Then come the `capture_cfg` keys `sniff_interface`, `sniff_interface_index` and `sniff_pci_device`, in this sequence. Without them, the fixture selects a NIC:
  - Single host: the highest-index PF, which is the receive side. The NIC puts a hardware RX timestamp only on a packet that it receives, and ST 2110-21 timing needs these timestamps. A host with one PF uses `network_interfaces[0]`.
  - Dual host: a PF of the capture host that has no VFs. This prevents contention between DPDK and the kernel-mode `netsniff-ng`.
- **Explicit capture NIC.** Set the capture NIC in CI, and on a host with a more complex layout. The setting also records the cables.
- **PHC test.** `test_st20p_pacing_way_phc` swaps the two roles and sets its capture NIC with the marker, so the first function, which owns the PHC, stays on the kernel driver. It skips unless interfaces 0 and 1 are two functions of one PCI device, with 0 the lower.
- **VF and PF mode.** VF mode (the default) uses the session VF pool. PF mode removes the VFs, binds the PF to `vfio-pci`, and binds it to the kernel driver again at cleanup.
- **PF mode with capture needs separate IOMMU groups.** The capture NIC stays on its kernel driver, so a PF that DPDK uses must not share its IOMMU group. `InterfaceSetup._check_pf_not_capture_group()` compares the two groups, and calls `pytest.fail()` when they are the same.
  It does not use another PF. The test fails and does not skip, because a PF test that asks for capture states that the host has the hardware.

## Clock model

Four independent mechanisms control the clocks:

| Mechanism | Owner | Purpose | Needs a grandmaster |
| --- | --- | --- | --- |
| The default clock of the application | MTL application | Normal operation | No |
| `enable_ptp=True` | MTL application | Selects the PTP and PHC path of MTL, and adds start time | Only to prove a network PTP sync |
| `@pytest.mark.ptp` | Fixture | Runs `ptp4l` in slave-only mode on the capture NIC, and stops `phc2sys` there | Yes, for a real lock |
| `capture_cfg.phc_sync` | Capture fixture | Disciplines the capture PHC from `CLOCK_REALTIME` and the TAI-UTC offset of the kernel | No |

A normal compliance run uses no PTP daemon. The framework gives the capture timestamps a correct absolute time base on the host: UTC from `CLOCK_REALTIME`, the leap seconds from the offset `CLOCK_TAI − CLOCK_REALTIME`, and `phc2sys` on the capture PHC. This does not synchronize the SUT, and does not prove a network PTP lock.

- The `ptp_sync` fixture checks only at the start that `ptp4l` started. So the `ptp` marker is not a PTP conformance oracle. A test that claims a sync must check the lock or the offset itself.
- `ptp_sync` does nothing unless `capture_cfg.enable` is `true`.
- The fixtures stop each `ptp4l` and `phc2sys` process by its process name, at the test and session boundaries. The SSH and sudo wrapper is not the daemon. A stop of only the wrapper leaves a clock owner that disturbs a later NIC change.

## Common helpers

`common/` holds the helpers that the suites share.

| Path | What it holds |
| --- | --- |
| `nicctl.py` | `Nicctl` and `InterfaceSetup` |
| `host_setup.py` | Host checks: hugepages, turbo boost, the CPU performance governor, CPU isolation, and a PF that is up |
| `mtl_manager/mtlManager.py` | `MtlManager`: starts and stops the MtlManager process of a host (the `mtl_manager` fixture) |
| `integrity/` | The video and audio integrity checks: [Integrity checks](#integrity-checks) |
| `ffmpeg_handler/` | FFmpeg command classes: [FFmpeg handler](#ffmpeg-handler) |
| `collect_platform_info.py` | Reads the software and hardware configuration of a host over SSH. The `collect_platform_config` fixture writes one JSON file for each host into the log directory |
| `generate_report.py` | Makes an HTML performance report from the log directories |
| `gen_frames.sh` | Makes YUV test frames with a frame number for the video integrity check |

`Nicctl` wraps `script/mtl_nicctl.sh` of the MTL tree. It makes and removes VFs, and binds a port to the DPDK PMD (`vfio-pci`) or to the kernel driver. It also gives the test account access to VFIO, reads the IOMMU group of a port, and binds a DMA device. `InterfaceSetup` gives each test its ports ([Fixtures](#fixtures)).

## Integrity checks

`common/integrity/` holds the scripts that check the video and audio data that MTL transports. [Integrity checks by hand](../development/acceptance_quickstart.md#integrity-checks-by-hand) tells how to run them.

- **Video** (`video_integrity.py`). The check compares the MD5 sum of each received frame with the frames of the source. OCR (OpenCV and pytesseract) reads the frame number in the first received frame, and the check aligns the source to it.
  Without OCR, or without a frame number, the check aligns by the MD5 sum of the first received frame. `common/gen_frames.sh` writes the frame number at X=0, Y=20, where the OCR reads it.
- **Audio** (`audio_integrity.py`). The check compares the received frames byte for byte with the looped source, from the point where the receiver joined the loop. RxTxApp loops whole frames and FFmpeg loops the whole file, so the check tries the two periods.
  It accepts up to two lost whole frames in the first five frames. A source of silence or of a flat pattern matches at almost each position, so the check does not accept it as a pass.
- **File mode** checks one output file. **Stream mode** checks the segment files of a stream, with a segment number in each name, for example `out_name_001.yuv`. `ffmpeg -f segment` makes such files.
- The `media_integrity` fixture has no ancillary check. The st40p recordings of FFmpeg and GStreamer have the check below.

`integrity_runner.py` runs a check from a test: `FileVideoIntegrityRunner`, `StreamVideoIntegrityRunner`, `FileAudioIntegrityRunner` and `StreamAudioIntegrityRunner`. Each runner starts the script on the host that holds the file, over the host connection, with a limit of 600 seconds.
A test usually uses the `media_integrity` fixture ([Media integrity](#media-integrity)). To use a runner directly, make it with the host, `test_repo_path`, `src_url`, `out_name` and the media arguments. Then call `setup()` and `run()`. `run()` gives `True` for a pass.

`test_audio_integrity.sh` and `test_audio_runner.py` test the audio check on generated PCM files.

### st40p streamer integrity check

When FFmpeg or GStreamer is at RX, `st40p_recording_errors()` in `mtl_engine/integrity.py` gives the verdict, for RFC 8331 ancillary data and for ST 2110-41 fast metadata. When RxTxApp is at RX, RxTxApp checks the data items itself.

- Each TX starts each pass over the input at byte 0. It cuts the pass into frames of at most 255 bytes (RFC 8331), or into data items of `fastmetadata_item_bytes` (fast metadata; 1024, the size that RxTxApp and FFmpeg send; GStreamer takes up to 1436). The last frame of a pass is shorter.
- RX writes the bytes of each frame to the recording, and one line per frame to `<recording>.info`. RX pads each data item with zeros to a 32-bit word.
- The host compares the recording with the input in two or three `cmp` calls. The recording must be the passes in order, and only the last pass can be cut.
- The host reduces the log with `sort | uniq -c`. Each frame must have `seq_discont=0 seq_lost=0`. Each data item must also have `rtp_marker=0`, and the `fmd_dit=` and `fmd_k_bit=` that the test sets.

```mermaid
flowchart LR
  IN[input file] -->|"each pass from byte 0"| TX["TX: RxTxApp, mtl_st40p_tx or ffmpeg -f mtl_st40p"]
  TX -->|"ST 2110-40 or ST 2110-41"| RX["RX: mtl_st40p_rx or ffmpeg -f mtl_st40p -i"]
  RX -->|"bytes of each frame"| REC[recording]
  RX -->|"one line per frame"| INFO[recording.info]
  REC --> CMP["cmp with the input, on the host"]
  INFO --> UNIQ["sort and uniq -c, on the host"]
  CMP --> V["st40p_recording_errors()"]
  UNIQ --> V
```

## FFmpeg handler

`common/ffmpeg_handler/` holds classes that build and run FFmpeg commands for the MTL plugin and for the Media Communications Mesh (MCM) plugin.

> **Note:** No test of this tree imports `common/ffmpeg_handler/`. Its `ffmpeg.py` imports `mcm.Engine`, a module of the MCM test framework, which is not in this tree. The FFmpeg tests of this suite use the adapter `mtl_engine/ffmpeg.py`.

| Module | What it holds |
| --- | --- |
| `ffmpeg_io.py`, `mtl_ffmpeg.py`, `mcm_ffmpeg.py` | `FFmpegIO`, `FFmpegVideoIO` and `FFmpegAudioIO`. The `FFmpegMtl*` classes: the input and output of the MTL plugin (st20p, st22p, st30p). The `FFmpegMcm*` classes: the input and output of the MCM plugin |
| `ffmpeg.py` | `FFmpeg` (builds the command), `FFmpegExecutor` (starts and stops the process), and `no_proxy_to_prefix_variables()` |
| `ffmpeg_enums.py` | The format enumerations (`FFmpegAudioFormat`, `FFmpegAudioRate`, `FFmpegVideoFormat`, `MtlPcmFmt`, `MtlFAudioFormat`, `McmFAudioFormat`, `PacketTime`, `McmConnectionType`, `McmTransport`, `McmTransportPixelFormat`) and their helpers |
| `mtl_st30p.py` | No code: the license header only |

### FFmpegIO class and subclasses

The source of each class lists its attributes.

```mermaid
classDiagram
    direction LR
    FFmpegIO <|-- FFmpegVideoIO
    FFmpegIO <|-- FFmpegAudioIO
    FFmpegIO <|-- FFmpegMcmMemifAudioIO
    FFmpegIO <|-- FFmpegMcmMemifVideoIO
    FFmpegIO <|-- FFmpegMcmST2110CommonIO
    FFmpegMcmST2110CommonIO <|-- FFmpegMcmST2110AudioIO
    FFmpegMcmST2110AudioIO <|-- FFmpegMcmST2110AudioRx
    FFmpegMcmST2110AudioIO <|-- FFmpegMcmST2110AudioTx
    FFmpegMcmST2110CommonIO <|-- FFmpegMcmST2110VideoIO
    FFmpegMcmST2110VideoIO <|-- FFmpegMcmST2110VideoRx
    FFmpegMcmST2110VideoIO <|-- FFmpegMcmST2110VideoTx
    FFmpegIO <|-- FFmpegMtlCommonIO
    FFmpegMtlCommonIO <|-- FFmpegMtlCommonRx
    FFmpegMtlCommonIO <|-- FFmpegMtlCommonTx
    FFmpegMtlCommonRx <|-- FFmpegMtlSt20pRx
    FFmpegMtlCommonTx <|-- FFmpegMtlSt20pTx
    FFmpegMtlCommonRx <|-- FFmpegMtlSt22pRx
    FFmpegMtlCommonTx <|-- FFmpegMtlSt22pTx
    FFmpegMtlCommonRx <|-- FFmpegMtlSt30pRx
    FFmpegMtlCommonTx <|-- FFmpegMtlSt30pTx
```

`mcm_ffmpeg.py` also has `FFmpegMcmMultipointGroupCommonIO` (a child of `FFmpegIO`) and its two children `FFmpegMcmMultipointGroupAudioIO` and `FFmpegMcmMultipointGroupVideoIO`. The diagram does not show them.

### FFmpeg and FFmpegExecutor classes

| Class | Attributes | Methods |
| --- | --- | --- |
| `FFmpeg` | `prefix_variables: dict`, `ffmpeg_path: str = "ffmpeg"` (the `ffmpeg` of `$PATH`), `ffmpeg_input: FFmpegIO = None`, `ffmpeg_output: FFmpegIO = None`, `yes_overwrite: bool = False` | `get_items()`. `get_command()`: each `key=value` of `prefix_variables` and a space, then `ffmpeg_path`, the input, the output, and `-y` when `yes_overwrite` is true |
| `FFmpegExecutor` | `host`, `ff: FFmpeg`, `log_path = None`, `_processes = []` | `start()`: starts the command of `ff` on the host, and saves its output to a log file. `stop(wait=0.0)`: waits up to `wait` seconds for each process to end, then stops it, and kills it if it does not stop |

One `FFmpeg` object takes one input and one output only. The handler has no filters for more inputs or outputs.

### Audio format value matrix

| PCM format | FFmpeg `-f` (`FFmpegAudioIO`) | MCM `-f` (`FFmpegMcmMemifAudioIO`, `FFmpegMcmMultipointGroupAudioIO`, `FFmpegMcmST2110AudioIO`) | MTL TX `-pcm_fmt` (`FFmpegMtlSt30pTx`) | MTL RX `-pcm_fmt` (`FFmpegMtlSt30pRx`) | MTL TX `-f` (`FFmpegMtlSt30pTx`) | MTL RX `-f` (`FFmpegMtlCommonRx`) |
| --- | --- | --- | --- | --- | --- | --- |
| PCM16 | `s16be` (`FFmpegAudioFormat.pcm16.value`) | `mcm_audio_pcm16` (`McmFAudioFormat.pcm16.value`) | None | `pcm16` (`MtlPcmFmt.pcm16.value`) | `mtl_st30p_pcm16` (`MtlFAudioFormat.pcm16.value`) | `mtl_st30p` (`"mtl_st30p"`) |
| PCM24 | `s24be` (`FFmpegAudioFormat.pcm24.value`) | `mcm_audio_pcm24` (`McmFAudioFormat.pcm24.value`) | None | `pcm24` (`MtlPcmFmt.pcm24.value`) | `mtl_st30p` (`MtlFAudioFormat.pcm24.value`) | `mtl_st30p` (`"mtl_st30p"`) |

"None" in the MTL TX `-pcm_fmt` column means: do not use this option for a transmission.

## Test strategy

### Test behavior, not adapters

A test verifies an MTL behavior, for example the packet pacing, a format conversion, the stream integrity, or the backend selection. The adapters are the means to show the behavior. They are not a normal Cartesian test dimension, but their capability coverage must stay visible.

- Use RxTxApp for the parameter sweeps of the library. Use FFmpeg and GStreamer in focused adapter-conformance and interoperability cases.
- Run each behavior only through the applications that can express it.
- When an adapter cannot express a behavior, keep an application leg that skips. The collected skip is the coverage record, and its reason names the missing capability.
- Keep the capability skips few. Use the smallest representative input, and do not repeat one gap across unrelated media or parameter axes. Remove the skip when the support is available.
- Do not use a skip to hide a reachable behavior that is not complete or that fails. That case needs a test that runs, or a bug investigation.

### Parameter depth

Select the sweep depth from the implementation that the parameter selects.

| Class | Meaning | Coverage |
| --- | --- | --- |
| Path selector | Selects another tasklet, backend, queue model, codec or hardware engine | A representative load ladder and the coupled arithmetic axes |
| Arithmetic modifier | Changes the packetization, pacing, timestamp or buffer calculations | The boundary values and the axis that the calculation uses |
| Value parameter | Copied or compared, with no change of the implementation | Two or three representative values |
| Deployment parameter | Controls placement, logging or capacity | Performance tests or dedicated deployment tests |

Do not make full Cartesian products. Add a second axis only when the source code shows that the two values share control flow or arithmetic. For larger coupled sets, use pairwise cases.

### Pinned inputs

A test changes one named behavior and pins the unrelated inputs. A media filename must not hide a change of resolution, frame rate, format or interlace state. Use these entries of `mtl_engine/media_files.py` as load rungs:

| Rung | Media | Purpose |
| --- | --- | --- |
| LS | `i576i50` | Interlaced SD and the pacing fallback |
| L0 | `i720p59` | A low-cost progressive stream |
| L1 | `i1080p59` | The baseline functional stream |
| L2 | `i2160p59` | High bandwidth |
| L3 | `i2160p119` | High packet cadence |
| L4 | `i4320p29` | Large frames at a throughput near L3 |

Use the smallest subset that reaches the mechanism under test. An expensive rung needs a reason from the mechanism. A test that needs a specific pixel or transport format, codec, interlace state, audio layout, ancillary payload or metadata item uses its specialized registry. The generic video ladder does not replace these inputs.

### Interoperability, redundancy and assets

- **Interoperability.** `tests/single/cross_app/` has one baseline case for each meaningful pair of TX and RX applications. The resolution, frame rate and codec matrices stay in their functional suites, unless the negotiation depends on them. Each application is paired with RxTxApp in the two directions, and its adapter runs the pair. GStreamer puts RxTxApp in place of its own element on one end.
- **Redundancy.** The suite tests ST 2022-7 as one session with two independent member streams. Each member uses a different interface path, and the compliance analysis includes each captured destination. A redundant result is valid only when each member stream satisfies its oracle.
- **Assets.** Each asset is deterministic and registered in `mtl_engine/media_files.py`. Its generation metadata agrees with its pixel and transport formats. A new test must not depend on an undocumented media corpus of one host.

### Review checklist

Before you merge a change of the matrix, make sure that:

1. The test names one behavior, and each additional axis has a mechanism in the source code.
2. Each parameter is in the universal vocabulary (`mtl_engine/config/universal_params.py`), and only the adapters that support it translate it.
3. An unsupported application combination has a precise, collected skip at a representative input. A supported combination stays executable.
4. Each case has a meaningful oracle. A path selector also asserts the resolved path.
5. The collection succeeds, and the change of the matrix size is intentional.
6. Representative hardware cases pass on each required NIC family, or have a precise capability marker (`requires_txpp`, `requires_dsa`, `requires_nic_family`).

## Add a test

### What a test owns

A test declares its intent. It is not a script. It holds only these items:

- The markers: a suite marker and a side marker ([Compliance is a TX-side oracle](#compliance-is-a-tx-side-oracle)).
- `parametrize` over the dimension under test, with `media_file` requested indirectly.
- The fixture requests.
- A `config_params` dictionary from the media metadata and the dimension.
- `create_command()`, then `execute_test()`.
- An extra oracle that the scenario needs.

The fixtures and the adapter own all other work: the VFs, the hugepages, the IP addresses, the media staging, the capture, the processes, the logs and the CSV rows. A test that changes the NIC state, sleeps to wait for a process, or removes its own files does framework work in the wrong place.
[mtl-acceptance-authoring.instructions.md](../../.github/instructions/mtl-acceptance-authoring.instructions.md) holds the authoring rules.

### Steps

1. Make the test file in the directory of its protocol or backend: `tests/single/<suite>/` or `tests/dual/<suite>/`.
2. Request the fixtures for the setup and the cleanup.
3. Add a suite marker (`smoke`, `nightly`, `dual`, ...) and a side marker (`tx_side`, `rx_side`, `tx_and_rx`).
4. If the test needs hardware that some hosts do not have, add a capability marker (`requires_txpp`, `requires_dsa`, `requires_nic_family(...)`).
5. Write the purpose and the expected result of the test in its docstring.
6. Apply the [test strategy](#test-strategy) and its [review checklist](#review-checklist).

[Markers](../development/acceptance_quickstart.md#markers) tells what each marker means. `tests/single/st20p/test_fps.py` is the reference test. `tests/single/st20p/test_resolutions.py` is another complete example.

### Verified tests

A test can have `@pytest.mark.verified` only when these three conditions are true:

1. The telemetry agrees with the inputs. For a 60 fps input, the logs and the metrics report 60 fps within a documented tolerance. The configuration flags in the logs (for example `rss_enabled`) agree with the inputs.
2. The test checks its stated goal. Its docstring gives the objective, the steps, the expected result and the metrics. The test enables each check that it can use.
3. The test passes in CI on a host that the framework prepared, with no manual setup. The CI artifacts include the logs and the metrics of condition 1.

## CI

Each CI job runs `task ci:pytest-run -- <mode>`, which is `.github/scripts/ci/pytest/pytest-run.sh`. The script adds `--test_config`, `--topology_config` and an HTML report (`--template=html/index.html --report=<file>`).
Before the run, the `pytest-setup` action prepares the virtual environment, checks the SSH login, makes the session ID and generates the configuration files. After the run, the `pytest-collect` action uploads the reports and kills the test processes. [CI](README.md#ci) lists the jobs of all tiers.

| Workflow and job | Starts | Runs on | pytest selection |
| --- | --- | --- | --- |
| `cicd-pr-check.yml`, `run-smoke-tests` | A PR that matches the `smoke_tests` filter of `.github/path_filters.yml` (for example `tests/acceptance/**`), and a manual run. Only in the upstream repository | `e810`, `e830`, `e835`: blocks the PR, 90 min. `i225`: does not block (`continue-on-error`), 45 min | `./tests -m smoke -x`. On `i225`: `./tests -m low_bandwidth`, 60 s of traffic for each case |
| `nightly.yml`, `run-pytest` | A `workflow_dispatch` for `main`, and a manual run | `e810`, `e830`, `e835`, 720 min | `./tests/single/<dir> -m nightly` for `cross_app`, `st40p`, `gstreamer`, `kernel_socket`, `rss_mode`, `rx_timing`, `st20p`, `st22p`, `st30p`, `xdp` |
| `performance.yml` | Each day at 22:00 UTC, and by hand | `[self-hosted, perf, sut]` | `./tests/dual/performance -k "1080p and 59fps"` by default, with `-m`, `--num_sessions`, `--sch_quota` and `--sut_app_args` from the inputs. The scheduled run, or a run that asks for it, adds `--perf_compliance` |
| `perf-compare.yml` | By hand | The pair of performance hosts | `./tests/dual/performance/test_perf_compare.py` with the `--perf_compare_*` options |
| `custom-pytest.yml` | By hand | `e810`, `e830`, `e825` or `e835` | `./<dir>` with `-m <marker>` and `-k <filter>` from the inputs |

- `-x` stops a smoke leg at the first failure. The `i225` leg does not stop, so one failure does not hide the others. The card of the `i225` leg has no port for the capture.
- The smoke legs check the disk space, the media share and the EBU LIST server before the run. Each leg writes `report.html` and `report.json` at the repository root, uploads them as `smoke-test-report-<nic>`, and adds the result to the job summary.
- The nightly `st20p` directory takes about 6 hours on one runner, so it runs as 4 shards (`--shard K/4`). A manual nightly run can set `pytest` (run the pytest legs or not), `pytest_dir` (one directory of `tests/single/`) and `pytest_filter` (a `-k` expression for each directory).
- Each nightly leg uploads `nightly-test-report-<nic>-<dir>` (with `-<shard>` for a shard) and `system-info-<nic>-<dir>`. `aggregate-python-reports` combines them into `nightly-pytest-combined-report`. `combined-report` writes `combined_nightly_report.html`: [The nightly report](README.md#the-nightly-report).
- The nightly does not run `backends`, `dma`, `manager`, `performance`, `ptp`, `st20` and `virtio_user` of `tests/single/`, or `tests/dual/`. The PR smoke run includes the `smoke` cases of all directories.
