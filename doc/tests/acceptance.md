# Acceptance tests

The acceptance tests are the pytest suite in `tests/acceptance/`. They run the MTL applications end-to-end on real NIC ports and check the result: the application output, the received media, and the packets on the wire. This document tells what the suite tests, how the code is organized, how to configure and run the suite, and how CI runs it.

Two other documents give more detail. This document does not repeat them:

- [Acceptance tests: setup and run](../development/acceptance_quickstart.md): the host setup, the `.local_install` rule, the command-line options, the output, the troubleshooting table, and the criteria of the `verified` marker.
- [Acceptance tests: design](../development/acceptance-design.md): the modules, the application adapters, the fixtures, the oracles, the topology rules, and the clock model.

Contents:

- [Overview](#overview)
- [Quick start](#quick-start)
- [Layout](#layout)
- [Configuration](#configuration)
- [Test media](#test-media)
- [Run the tests](#run-the-tests)
- [Test engine](#test-engine)
- [Common helpers](#common-helpers)
- [Integrity checks](#integrity-checks)
- [FFmpeg handler](#ffmpeg-handler)
- [Test strategy](#test-strategy)
- [Add a test](#add-a-test)
- [CI](#ci)
- [Reports](#reports)

## Overview

### What the suite tests

The suite covers these features of MTL:

- The ST 2110-20 transport (the `st20p` pipeline API, and the RTP-level `st20` API), ST 2110-22 (`st22p`), ST 2110-30 (`st30p`) and ST 2110-40 (`st40p`). The RxTxApp adapter can also send ST 2110-41 fast metadata (`fast_metadata`), but no test uses it yet.
- ST 2022-7 redundancy.
- The FFmpeg and GStreamer plugins of MTL.
- The DMA, kernel-socket, native AF_XDP and virtio-user backends.
- MtlManager, the internal PTP of MTL, the RSS modes, and the RX timing parser.
- Performance sweeps, and the comparison of two builds (perf-compare).
- The EBU LIST compliance verdict of the captured packets.

Three applications send and receive the streams: RxTxApp (the sample application of MTL), FFmpeg with the MTL plugin, and GStreamer with the MTL plugin. An adapter in `mtl_engine/` drives each application.

### The hosts

Each host needs an Intel E810, E830 or E835 NIC, hugepages, and root access. The suite connects to each host over SSH, also when the host is the local machine.
The suite starts each binary from `.local_install/` of the MTL tree, not from `build/`: see [the `.local_install` rule](../development/acceptance_quickstart.md#the-local_install-rule--read-this-first). CI also runs a low-bandwidth subset of the smoke tests on an i225 card (2.5 GbE).

### Single host and dual host

| | Single host | Dual host |
| --- | --- | --- |
| Tests | `tests/single/` | `tests/dual/` |
| Topology | One host, role `sut` | Two hosts, roles `sut` and `client` |
| Traffic | TX and RX on the same host: TX on `network_interfaces[0]`, RX on `network_interfaces[1]` | TX on one host, RX on the other host, over the wire |
| Packet capture and compliance | Yes, on the receive-side PF of the host | Not in `execute_test()`: a dual-host run that asks for compliance fails at once. The performance sweep has its own EBU LIST pass (`--perf_compliance`) |
| Marker | A suite marker, for example `smoke` or `nightly` | `dual`. The performance sweep uses `performance` |
| CI | PR smoke tests and the nightly | The performance and perf-compare workflows on a pair of performance hosts |

### Acceptance, integration and unit tests

| Tier | Code | Runner | What a test checks | Document |
| --- | --- | --- | --- | --- |
| Unit | `tests/unit/` | `UnitTest` (GoogleTest), no NIC, no root | One function or module of the library, with its callers replaced | [unit.md](unit.md) |
| Integration | `tests/integration_tests/` | `KahawaiTest` (GoogleTest), NIC ports, root | The public API of the library on real ports, in one process | [integration.md](integration.md) |
| Acceptance | `tests/acceptance/` | pytest, root, SSH to each host | An application end to end: RxTxApp, FFmpeg or GStreamer, media integrity, compliance, performance | This document |

An acceptance test does not call the library API. It starts the applications as processes, with command-line options or a JSON configuration, and it reads their output, the received files and the captured packets. [Which tier for a new test](README.md#which-tier-for-a-new-test) helps you select the tier.

## Quick start

[Acceptance tests: setup and run](../development/acceptance_quickstart.md) has the full procedure. In short:

```bash
# From the repository root: one-command host setup
./.github/scripts/acceptance_setup.sh status   # read-only probe
./.github/scripts/acceptance_setup.sh setup    # interactive setup

# Then, from tests/acceptance:
cd tests/acceptance
sudo -E ./venv/bin/python3 -m pytest \
    --topology_config=configs/topology_config.yaml \
    --test_config=configs/test_config.yaml \
    -m smoke -v
```

Run pytest as root, from `tests/acceptance/`, with the interpreter of the virtual environment. The local `conftest.py` registers `--topology_config` and `--test_config`, so pytest does not know these options in another directory.

## Layout

| Path | Contains |
|---|---|
| `conftest.py` | Each fixture of the suite: topology, host preparation, VF pools, media staging, capture, clocks, logs, cleanup. Also the command-line options |
| `pytest.ini` | The markers, the log file `pytest.log`, and the pytest cache directory |
| `requirements.txt` | The Python packages of the suite |
| `tests/single/` | Single-host suites, one per protocol or backend: [Single-host suites](#single-host-suites) |
| `tests/dual/` | Two-host suites (`-m dual`): [Dual-host suites](#dual-host-suites) |
| `tests/xfail.py` | Checks for known MTL issues: each one marks the case `xfail` and records the issue for the report |
| `mtl_engine/` | Application adapters, media registry, compliance, integrity: [Test engine](#test-engine) |
| `common/` | Host control: NIC/VF setup, hugepages, integrity runners, reports: [Common helpers](#common-helpers) |
| `configs/` | `topology_config.yaml`, `test_config.yaml`, their examples, and their generator: [Configuration](#configuration) |
| `compliance/` | The EBU LIST client: it uploads a pcap file and reads the report |
| `create_pcap_file/` | Packet capture for compliance: `netsniff.py` (`NetsniffRecorder`) and `tcpdump.py` |
| `fuzzing/` | `test_fuzzing.py`: runs each libFuzzer target of `tests/fuzz` as one pytest case ([fuzz tests](fuzz.md)) |
| `tools/` | `gen_acceptance_assets.py`: synthetic media for a local diagnostic run ([Test media](#test-media)) |
| `docs/` | A link to this document |

### Single-host suites

Each directory of `tests/single/` tests one protocol or one backend. One source sends to one destination on the same host.

<details>
<summary>The directories of tests/single/</summary>

| Directory | What it tests |
| --- | --- |
| `backends/` | The transport backends: kernel socket, native AF_XDP (also zero copy), and virtio-user. Each case asserts the port type that MTL resolved, because MTL can fall back to another backend and still start |
| `cross_app/` | One TX application to a different RX application (RxTxApp, FFmpeg, GStreamer) at one baseline ST 2110-20 stream |
| `dma/` | DMA (DSA) offload: with `--dma_auto`, the st20p RX copies with a DMA device of its NUMA node. Also `mtl_dma_setup.sh get` |
| `gstreamer/` | `anc_format/`: the ST 2110-40 GStreamer elements: frame rates, sizes, and redundant progressive streams |
| `kernel_socket/` | The kernel-socket backend: kernel loopback with mixed media, with st20p and with st22p, RTCP NACK on st20p, and PMD and kernel-socket ports in one run |
| `manager/` | MtlManager runtime files: the modes of the directory and the socket, and no socket after a stop |
| `performance/` | Capacity sweeps on 1 to 4 NICs, TX only and TX with RX. The performance markers do not select these modules: select them by path |
| `ptp/` | The internal PTP of MTL, with ST 2110-20 across interface profiles (`ptp` marker) |
| `rss_mode/` | The RSS modes, for audio and for video |
| `rx_timing/` | The RX timing parser (ST 2110-21) for video formats and replicas. These tests need an exclusive CPU partition: [CPU isolation](#cpu-isolation) |
| `st20/` | ST 2110-20 RTP-level TX user pacing |
| `st20p/` | ST 2110-20 pipeline: formats, format conversion, input formats, frame rates, resolutions, interlace, pacing, pacing way, packing, ST 2022-7 redundancy, multicast, many sessions, RSS, RGB24, integrity, drop when late, mono pool, transport format |
| `st22p/` | ST 2110-22 compressed video: codec, format, frame rate, interlace, quality, ST 2022-7 redundancy, unicast |
| `st30p/` | ST 2110-30 audio: integrity, channels, formats, packet time, sampling, multicast |
| `st40p/` | ST 2110-40 ancillary data: unicast, multicast with compliance, RTCP |
| `virtio_user/` | No test file. The virtio-user cases are in `backends/` |
| `xdp/` | Native AF_XDP with mixed media (st20p, st30p and ancillary) |

</details>

There is no `single/ffmpeg/`, `single/udp/` or `invalid/` directory. The single-host FFmpeg and GStreamer cases are legs of the shared `st20p`, `st22p`, `st30p` and `st40p` suites: their `application` parameter selects the application. The ST 2022-7 cases are single-host: `st20p/test_redundant.py`, `st22p/test_redundant.py`, and the redundant cases of `gstreamer/anc_format/`.

### Dual-host suites

Each test of `tests/dual/` sends from one host to the other host. All of them, except the performance sweep, have the `dual` marker.

| Directory | What it tests |
| --- | --- |
| `ffmpeg/` | FFmpeg RX with FFmpeg TX or with RxTxApp TX, also RGB24 with one or many sessions |
| `gstreamer/` | GStreamer: ancillary formats, audio formats, video formats, video resolutions |
| `performance/` | `test_vf_perf_dualhost.py`: capacity sweeps (`performance`). `test_perf_compare.py`: two builds side by side (`perf_compare`, see [perf_compare.md](../development/perf_compare.md)). pytest deselects the perf-compare case when `--perf_compare_slots` is not set |
| `st20p/` | ST 2110-20: frame rates, integrity, interlace, pacing, packing, resolutions, multicast |
| `st30p/` | ST 2110-30: integrity, channels, formats, packet time, sampling, multicast |
| `st40p/` | ST 2110-40: test modes |

`mtl_engine/tests/` holds the tests of the engine itself: the oracles and the RxTxApp configuration. Select them by path, with the same pytest options as the other tests.

## Configuration

Two YAML files in `tests/acceptance/configs/` describe a run. Each pytest command names them with `--topology_config` and `--test_config`. The setup script makes both files with `configs/gen_config.py`. `configs/examples/` holds a minimal example of each file.

> **Note:** Replace each placeholder value of the examples with a value of your system before a run. The tests fail with the placeholder values.

### test_config.yaml

`test_config.yaml` tells how a run behaves: the paths, the time of each case, the capture and the compliance server. This is [the example](../../tests/acceptance/configs/examples/test_config.yaml):

```yaml
session_id: 0
mtl_path: path/to/Media-Transport-Library
media_path: /mnt/media
ramdisk:
  media:
    mountpoint: /mnt/ramdisk/media
    size_gib: 32
  pcap:
    mountpoint: /mnt/ramdisk/pcap
    size_gib: 768
compliance: false
capture_cfg:
  enable: false
  pcap_dir: /mnt/ramdisk/pcap
  # Optional: pick a different NIC for netsniff-ng capture than the one used by the test.
  # Priority: sniff_interface > sniff_interface_index > sniff_pci_device.
  # sniff_interface_index: 1
  # ST 2110-21 capture uses NIC hardware (on-wire) RX timestamps; the capture
  # PHC is disciplined to TAI (phc_sync) so the absolute-offset check passes.
  # phc_sync: false  # Remedy B: MTL paces from NIC PHC (enable_ptp); don't pull PHC to wall time.
  # interface_type: PF requires a second physical card on a different IOMMU
  # group than this capture NIC; auto-skipped when only one usable card
  # (no ACS isolation between ports) is detected on the host.
ebu_server:
  ebu_ip: ebu_ip
  user: user
  password: password
  proxy: false
interface_type: VF
```

<details>
<summary>The keys of test_config.yaml</summary>

| Key | Default | What it does |
| --- | --- | --- |
| `session_id` | Required | 0 to 255. It selects the IP addresses of the run: `192.168.<session_id>.x` and the multicast groups `239.1.<session_id>.x`. The redundant port uses `192.168.<session_id + 1>.x`. Two runs on one network need different values |
| `mtl_path` | `mtl_path` of the host in the topology, else the MTL tree that holds this `conftest.py` | The MTL tree. It holds `.local_install/` and `script/mtl_nicctl.sh` |
| `media_path` | `/mnt/media` | The directory of the test media |
| `test_time` | 30 | Seconds of traffic per case. Some cases use more time for large frames or high frame rates |
| `interface_type` | `VF` | How the tests attach to the NIC: `VF` (SR-IOV VFs), `PF`, `KERNEL` (the kernel-socket backend of MTL), or `<n>VFxPF` (`n` VFs on each PF) |
| `delay_between_tests` | 3 | The maximum wait in seconds for VFIO to become idle between two tests. 0 disables the wait |
| `capture_cfg` | Capture on | The packet capture: [Packet capture](#packet-capture) |
| `ebu_server` | None | The EBU LIST server: `ebu_ip`, `user`, `password`, and `proxy` |
| `compliance` | None | `gen_config.py` writes `true` when it has an EBU LIST server and a capture NIC. The setup scripts show the value. The `pcap_capture` fixture does not read it |
| `ramdisk.media.mountpoint`, `ramdisk.media.size_gib` | `/mnt/ramdisk/media`, 32 | The tmpfs RAM disk of the media. The `media_file` fixture copies each source file to it, so disk I/O does not limit a test |
| `ramdisk.pcap_dir`, `ramdisk.tmpfs_size_gib` | `/home/pcap_files`, 768 | The tmpfs RAM disk of the pcap files. The `prepare_ramdisk` fixture mounts it when `capture_cfg.enable` is `true` |

</details>

The code does not read `build`, `ramdisk.pcap.mountpoint` or `ramdisk.pcap.size_gib`. Use `mtl_path` for the MTL tree, and `ramdisk.pcap_dir` and `ramdisk.tmpfs_size_gib` for the pcap RAM disk.

### Packet capture

The `pcap_capture` fixture records the packets of a test with `netsniff-ng`. Then the EBU LIST server gives the compliance verdict. Install `netsniff-ng` on the capture host first.

> **Note:** When `capture_cfg` or its `enable` key is absent, the capture is on, and each test that uses `pcap_capture` requires a verdict. Such a test fails when `ebu_server` is not set. To run with no capture and no compliance check, set `capture_cfg.enable: false`.

<details>
<summary>The keys of capture_cfg</summary>

| Key | Default | What it does |
| --- | --- | --- |
| `enable` | On | `false` turns off the capture and the compliance check |
| `pcap_dir` | `/tmp` | The directory of the pcap files |
| `capture_time` | None | Seconds of capture |
| `frames_number` | None | The number of frames to capture. The fixture changes it to a packet count from the media file |
| None of the two above | 4 frames | The fixture captures the packets of 4 frames (`FRAMES_CAPTURE` in `mtl_engine/const.py`) |
| `sniff_interface` | None | The OS interface name of the capture NIC, for example `enp24s0f0` |
| `sniff_interface_index` | None | An index into `host.network_interfaces` |
| `sniff_pci_device` | None | The vendor:device ID of the capture NIC, for example `8086:12d2` |
| `phc_sync` | `true` | Disciplines the PHC of the capture NIC to TAI (`phc2sys`) for the capture. Set `false` when MTL paces from the NIC PHC (`enable_ptp`). A test with the `ptp` marker does not do it |
| `silent` | `true` | Runs `netsniff-ng` without its packet output |

</details>

The fixture names the pcap file after the test, and the `sniff_*` keys select the capture NIC. It does not read the older keys `capture_cfg.test_name` and `capture_cfg.interface`.

The capture host is the host with the name `client`, else the first host. To capture on a specific NIC, set one of `sniff_interface`, `sniff_interface_index` or `sniff_pci_device`. The priority is `sniff_interface` > `sniff_interface_index` > `sniff_pci_device`.
The marker `@pytest.mark.sniff_interface_index(n)` of a test has priority over all three. Without these keys, the fixture selects the capture NIC:

- Single host: the highest-index PF, which is the receive side. The NIC puts a hardware RX timestamp only on a packet that it receives, and ST 2110-21 timing needs these timestamps. A host with one PF uses `host.network_interfaces[0]`.
- Dual host: a PF of the capture host that has no VFs. This prevents contention between DPDK and the kernel-mode `netsniff-ng`.

The capture NIC must stay on its kernel driver. In PF mode, the PF of the test and the capture NIC must be in different IOMMU groups: see [Topology and interface rules](../development/acceptance-design.md#7-topology-and-interface-rules).

### topology_config.yaml

`topology_config.yaml` tells which hardware the run uses: the hosts, their NIC ports, and the SSH connection to each host. This is [the example](../../tests/acceptance/configs/examples/topology_config.yaml):

```yaml
---
metadata:
  version: '2.4'
hosts:
- name: host
  instantiate: true
  role: sut
  network_interfaces:
  # Test NIC(s)
  - pci_device: 8086:1592
    interface_index: 0
  # Optional: separate NIC for packet capture (netsniff-ng)
  - pci_device: 8086:1592
    interface_index: 1
  connections:
  - ip_address: 127.0.0.1
    connection_type: SSHConnection
    connection_options:
      port: 22
      username: user
      password: user
      key_path: None
```

<details>
<summary>The keys of topology_config.yaml</summary>

| Key | What it does |
| --- | --- |
| `metadata.version` | The format version of the file: `'2.4'` |
| `hosts` | The list of the hosts of the topology |
| `hosts[].name` | The name of the host. A dual-host run names its second host `client` |
| `hosts[].instantiate` | `true` makes a host object for this entry |
| `hosts[].role` | `sut` (system under test) or `client` (the other host of a dual-host run) |
| `hosts[].network_interfaces` | The NIC ports, in order. On a single host, entry 0 is the TX (primary) port and entry 1 is the RX (redundant) port. Add other ports, for example a capture NIC, after them |
| `hosts[].network_interfaces[].pci_device` | The vendor:device ID, for example `8086:1592`. Not a PCI address: a BDF gives `Incorrect format ... PCIDevice` |
| `hosts[].network_interfaces[].interface_index` | The index among the ports of the host with this `pci_device` |
| `hosts[].connections` | The connections to the host |
| `hosts[].connections[].ip_address` | The IP address of the host. Use `127.0.0.1` for the local host |
| `hosts[].connections[].connection_type` | `SSHConnection` |
| `hosts[].connections[].connection_options.port` | The SSH port, usually 22 |
| `hosts[].connections[].connection_options.username` | The SSH user: `root` |
| `hosts[].connections[].connection_options.password` | The SSH password, or `''` for a key login. The key must be present |
| `hosts[].connections[].connection_options.key_path` | The path of the SSH private key |
| `hosts[].extra_info.mtl_path` | The MTL tree of this host |
| `hosts[].extra_info.media_path` | The media directory of this host |
| `hosts[].extra_info.nicctl_path` | The directory of `mtl_nicctl.sh`, when it is not `<mtl_path>/script` |
| `hosts[].extra_info.custom_interface` | Fixed interfaces for the tests, in place of the VFs that the suite makes |

</details>

To prepare the topology file by hand:

1. Find the PCI device ID of the NIC. Use the ID in the last brackets:

   ```bash
   lspci -nn | grep Ethernet
   # Look for output like: 86:00.0 Ethernet controller [0200]: Intel Corporation ... [8086:1592]
   # Use format: 8086:XXXX (8086 = Intel vendor ID)
   ```

2. Replace the placeholder values:

   ```yaml
   # Replace placeholders with actual values:
   ip_address: 127.0.0.1        # For localhost, or your actual IP
   port: 22                     # SSH port
   username: root               # The suite logs in as root
   password: ''                 # Empty for a key login
   key_path: /home/your_user/.ssh/id_rsa  # Path to your SSH key
   ```

3. Make sure that the SSH key exists, and that its public key is in `/root/.ssh/authorized_keys` of each host:

   ```bash
   ls -la ~/.ssh/id_rsa
   # If missing, generate one: ssh-keygen -t rsa -b 4096
   ```

4. Make sure that the paths of `test_config.yaml` exist:

   ```bash
   ls /path/to/your/Media-Transport-Library/.local_install/mtl/bin
   ls /path/to/your/media/files/
   ```

### Generate the configuration files

`configs/gen_config.py` writes `test_config.yaml` and `topology_config.yaml` into the current directory. The setup script runs it for you. It takes PCI addresses (BDFs) and changes each one to its vendor:device ID with `lspci`. For a dual-host run, give one value per host: the last host is the `sut`, and each other host is a `client`.

```bash
cd tests/acceptance/configs
../venv/bin/python3 gen_config.py --session_id 0 \
    --mtl_path /path/to/Media-Transport-Library \
    --pci_device 0000:18:00.0 \
    --ip_address 127.0.0.1 --username root \
    --key_path /root/.ssh/id_rsa --no_capture
```

<details>
<summary>The arguments of gen_config.py</summary>

| Argument | What it does |
| --- | --- |
| `--session_id` | Required. 0 to 255 |
| `--mtl_path` | Required. The MTL tree, one per host |
| `--pci_device` | Required. The PCI addresses of the NIC ports, one comma-separated list per host. Without `--capture_pci_device`, the second address of the list is the capture NIC |
| `--ip_address` | Required. The IP address, one per host |
| `--username` | Required. The SSH user, one per host |
| `--password`, `--key_path` | The SSH password or the key, one per host. You must give one of them |
| `--ebu_ip`, `--ebu_user` | The EBU LIST server. The password comes from `--ebu_password` or from the `EBU_PASSWORD` environment variable, which keeps it out of the process list |
| `--test_time` | Seconds of traffic per case. The default is 60 |
| `--media_path` | The media directory. The default is `/mnt/media` |
| `--no_capture` | Writes `capture_cfg.enable: false`, so the second NIC port is free for the ST 2022-7 tests |
| `--interface_type` | `VF` (the default, SR-IOV cards), `PF` (cards without SR-IOV, for example a two-port i225 or i226), or `KERNEL` (the kernel-socket backend, the only one that a single-port card can serve) |
| `--capture_pci_device` | The PCI address of a capture NIC of the `sut` host, separate from the ports of `--pci_device` |

</details>

### Local copies and temporary changes

Git ignores `configs/test_config.yaml` and `configs/topology_config.yaml`, so a change of these files stays on your machine. Keep a copy before a temporary change. A git command cannot restore the old values.

To keep one configuration for each environment, copy the files and give the paths of the copies to pytest. The framework reads only the files that `--test_config` and `--topology_config` name. It does not look for a `.local.yaml` file. Git does not ignore other filenames, so keep the copies out of a commit: they can hold a password.

```bash
cd tests/acceptance

# Create a local configuration for your environment
cp configs/test_config.yaml configs/test_config.local.yaml
cp configs/topology_config.yaml configs/topology_config.local.yaml

# Edit local files with your settings
vim configs/test_config.local.yaml
vim configs/topology_config.local.yaml

# Run tests with local configurations
sudo -E ./venv/bin/python3 -m pytest \
  --topology_config=configs/topology_config.local.yaml \
  --test_config=configs/test_config.local.yaml \
  -m smoke -v
```

### Change the configuration in a test

A test reads the `test_config` fixture as a dictionary, for example `test_config.get("interface_type", "VF")`. A test does not write to it. To change the capture of one test, use one of these:

- The marker `@pytest.mark.sniff_interface_index(n)` captures on `host.network_interfaces[n]`.
- The call `pcap_capture.skip(reason)` turns off the compliance check of the test at runtime, and records the reason.

## Test media

CI uses the real-footage corpus mounted at `/mnt/media`. `mtl_engine/media_files.py` is the registry of these files, with the metadata of each file. When a source file is missing, the test skips. When the copy to the media RAM disk fails, the test fails. See [Media assets and NFS](../development/acceptance-design.md#43-media-assets-and-nfs).

Media generation is an optional, manual diagnostic task. Neither the setup nor pytest starts it, and it is not an automatic fallback for a missing NFS mount. To create synthetic transport-format assets in a separate directory:

```bash
cd tests/acceptance
./venv/bin/pip install -r tools/requirements-assets.txt
./venv/bin/python3 tools/gen_acceptance_assets.py --out /tmp/mtl-media-generated
```

The generator does not overwrite existing files unless you give `--force`. `--dry-run` shows the files and writes nothing, and `--only NAME` makes one file. The frames have color bars, gradients, motion and frame-index markers, so the integrity checks can see transport corruption.
Point `media_path` at the generated directory only for an explicit local diagnostic run. Do not generate assets directly into the CI NFS mount.

`common/gen_frames.sh` makes YUV test frames with a frame number for the video integrity check: [Test frames](#test-frames-gen_framessh).

## Run the tests

Run each command from `tests/acceptance/`, as root, with the interpreter of the virtual environment. [Acceptance tests: setup and run](../development/acceptance_quickstart.md#useful-options) lists the options of the suite, for example `--keep`, `--dmesg`, `--dma` and `--shard`.

### Select tests

```bash
cd tests/acceptance
PY="sudo -E ./venv/bin/python3 -m pytest --topology_config=configs/topology_config.yaml --test_config=configs/test_config.yaml"

$PY tests/single/ -v                       # all single-host tests
$PY tests/single/st20p/ -v                 # one suite
$PY -m smoke -v                            # one marker
$PY tests/single/st30p/ -m nightly -v      # a marker in one suite
$PY tests/single/st40p/ -k multicast -v    # a substring of the test ID
$PY "tests/single/st20p/test_fps.py::test_st20p_fps[|fps = p60|-Penguin_1080p-|application = rxtxapp|]" -v
$PY tests/single/st20p/ -m nightly --shard 2/4 --collect-only -q   # list one shard, run nothing
```

Put quotes around a test ID that holds `[`, `]` or `|`. Use `--collect-only -q` to see the exact test IDs.

### Markers

`pytest.ini` is the source of the markers. The suite markers select a set of tests. The other markers describe a test, or skip it when the host does not have a capability.

<details>
<summary>The markers of pytest.ini</summary>

| Marker | Meaning |
| --- | --- |
| `smoke` | The smoke test suite: the smallest set that shows that the host works |
| `low_bandwidth` | The session stays under 2 Gbps on the wire, so it also fits a 2.5 GbE NIC (i225/i226) |
| `nightly` | The nightly test suite: the bulk of the single-host coverage |
| `dual` | The dual-host test suite |
| `performance` | A performance benchmark (capacity sweep) |
| `base_performance` | The baseline performance subset (1080p 59fps). pytest adds it at collection to each test ID that holds `1080p` and `59fps` |
| `perf_compare` | Two builds or configurations side by side ([perf_compare.md](../development/perf_compare.md)) |
| `ptp` | The test uses the internal PTP of MTL. `phc2sys` is off |
| `verified` | The test is validated and expected to pass in CI: [Verified test criteria](../development/acceptance_quickstart.md#verified-test-criteria) |
| `refactored` | The test is part of the refactored suite, which uses the `Application` adapters |
| `tx_side` | The test checks a TX-side property (pacing, packing, transport format, cadence on the wire). The EBU LIST compliance verdict is meaningful |
| `rx_side` | The test checks an RX-side property only (RSS queue distribution, RX timing parser). The compliance verdict is not meaningful and must not be used |
| `tx_and_rx` | The test checks a TX-side property (compliance) and an RX-side property (integrity or an RX feature) together |
| `allow_wide_compliance` | ST 2110-21 "wide" video VRX/Cinst compliance passes the EBU LIST check, in place of a failure |
| `sniff_interface_index(n)` | Captures on `host.network_interfaces[n]`. It has priority over the `capture_cfg` `sniff_*` keys |
| `requires_txpp` | Needs the TxPP launch-time engine (E830 and E835 only). Skips on another NIC |
| `requires_dsa` | Needs a DSA/DMA device (`--dma`). Skips without `--dma` |
| `requires_nic_family(...)` | Needs one of the named NIC families, for example `requires_nic_family("e830", "e835")`. Skips on another family |

</details>

The two performance markers select no test of `tests/single/`. Select the `tests/single/performance/` modules by path.

### CPU isolation

A test that is sensitive to CPU stalls runs RxTxApp in an exclusive CPU partition (`cpu_isolation="require"`). It fails when the host cannot give one. The RxTxApp adapter runs the command through `sudo -n timeout ... tests/tools/isolate/isolate.sh -- setpriv ...`, with the first interface as port P.
So the host must meet the requirements of [isolate.sh](README.md#cpu-isolation-isolatesh), and the test account needs passwordless `sudo -n`. The interfaces of such a test must be PCI addresses. The `rx_timing/video/` tests, `st20p/test_pacing_way.py` and the dual-host performance sweep use it.

## Test engine

`mtl_engine/` holds the core of the framework: the application adapters, the process control, the media registry, the oracles and the report helpers. The test modules and the fixtures of `conftest.py` use it to prepare the environment, run the applications and check the result.
[Map of the code](../development/acceptance-design.md#1-map-of-the-code) and [Application adapters](../development/acceptance-design.md#2-application-adapters) tell how the parts work together.

<details>
<summary>The modules of mtl_engine/</summary>

| Module | What it holds |
| --- | --- |
| `application_base.py` | `Application`, the base class of the adapters: the parameters, the start and stop of the processes, the timeouts, and the oracle dispatch of `execute_test()` |
| `rxtxapp.py` | The `RxTxApp` adapter: the JSON configuration and the command of RxTxApp, and the checks of its output (`check_tx_output()`, `check_rx_output()`, the converter checks) |
| `ffmpeg.py` | The `FFmpeg` adapter: the commands of the FFmpeg plugin. It runs one RX process and N TX processes |
| `gstreamer.py` | The `GStreamer` adapter: one RX and one TX `gst-launch-1.0` pipeline |
| `config/universal_params.py`, `config/mappings.py` | The one vocabulary of the test parameters, and how each application translates it |
| `rxtxapp_config.py` | The template of the RxTxApp JSON configuration |
| `RxTxApp.py` | Legacy: the procedural RxTxApp functions (session builders, `execute_test()`, `execute_perf_test()`, `execute_dual_test()`, output checks). `tests/dual/st20p`, `st30p`, `st40p` and `tests/single/performance/` still use it. Do not confuse it with `rxtxapp.py` |
| `ffmpeg_app.py` | Legacy: FFmpeg command builders that `ffmpeg.py` still calls |
| `GstreamerApp.py` | Legacy: GStreamer pipeline builders. `tests/dual/gstreamer/` and `tests/single/gstreamer/anc_format/` still use it |
| `execute.py` | Process control: `RaisingThread` (a thread that gives its exception back to the caller), `AsyncProcess` (an asynchronous process and its output), `call()`, `calls()`, `run()`, `run_in_background()`, `wait()`, `waitall()`, `killproc()`, `kill_stale_processes()`, `read_remote_log()`, and the log helpers `log_fail()`, `log_info()`, `log_warn()`, `log_result_note()` |
| `const.py` | Constants: the log directories (`logs`, `logs/performance`), the `TESTCMD` log level, `FRAMES_CAPTURE`, the NIC family of each device ID, the TxPP families, and the `.local_install` path of each binary and library |
| `media_files.py` | The registry of the test media, with the metadata of each file: width, height, frame rate, pixel format, transport format |
| `media_creator.py` | Makes media files: video (GStreamer), audio (SoX), text, and an RFC 8331 ancillary file |
| `ramdisk.py` | `Ramdisk`: mounts, checks and unmounts a tmpfs RAM disk with a size and a mount point |
| `integrity.py` | Integrity helpers: frame comparison by MD5 (`check_st20p_integrity()`, `check_st30p_integrity()`), frame and sample sizes, and the minimum frame count of a recording |
| `integrity_session.py` | `IntegritySession`: when the integrity check runs (the `media_integrity` fixture) |
| `pcap_compliance.py` | `ComplianceSession` and `CaptureIntent`: the capture and the EBU LIST verdict (the `pcap_capture` fixture) |
| `wire_compliance.py` | The EBU LIST pass of the performance sweep, on the wire |
| `performance_monitoring.py` | The performance oracle: frame rate, frames, throughput and cores |
| `csv_report.py` | The CSV report: `csv_add_test()` adds a test result, `csv_write_report()` writes the file, `update_compliance_result()` and `get_compliance_result()` set and get the compliance result |
| `stash.py` | The data of the current test: result media (and their cleanup), result log, issue, and result note |
| `ip_pools.py` | The IP address pools that `session_id` selects |
| `dma.py` | DMA devices: detection, NUMA check, setup (DSA, CBDMA and other DMA engines that DPDK supports) |
| `rtcp_nack.py` | Crafted RTCP NACK datagrams for the TX retransmit path |
| `perf_compare/` | Two builds side by side: slots, instances, rounds, scoring, report |
| `tests/` | The tests of the engine |

</details>

The two configuration files set most of the engine behavior: [Configuration](#configuration).

To extend the engine:

1. For a new application type, make a subclass of `Application` and implement its four abstract methods. Do not extend the legacy modules.
2. For a new validation method, add functions to `integrity.py`, or make a new module.
3. For a new report format, add functions to `csv_report.py`.

## Common helpers

`common/` holds the helpers that the suites share: host control, integrity checks, the FFmpeg handler, the MtlManager helper, reports, and a frame generator.

| Path | What it holds |
| --- | --- |
| `nicctl.py` | `Nicctl` and `InterfaceSetup`: [Host control](#host-control) |
| `host_setup.py` | Host checks: hugepages, turbo boost, CPU performance governor, CPU isolation, and a PF that is up |
| `mtl_manager/mtlManager.py` | `MtlManager`: starts and stops the MtlManager process of a host (the `mtl_manager` fixture) |
| `integrity/` | The video and audio integrity checks: [Integrity checks](#integrity-checks) |
| `ffmpeg_handler/` | FFmpeg command classes: [FFmpeg handler](#ffmpeg-handler) |
| `collect_platform_info.py` | Reads the software and hardware configuration of a host over SSH. The `collect_platform_config` fixture saves one JSON file per host into the log directory |
| `generate_report.py` | Makes an HTML performance report from the log directories: [Reports](#reports) |
| `gen_frames.sh` | Makes test frames: [Test frames](#test-frames-gen_framessh) |

There is no ancillary integrity module in `common/integrity/`.

### Host control

`Nicctl` (in `common/nicctl.py`) wraps `script/mtl_nicctl.sh` of the MTL tree. It creates and disables VFs, and binds a port to the DPDK PMD (`vfio-pci`) or to the kernel driver. It also gives the test account access to VFIO, reads the IOMMU group of a port, and binds a DMA device.
`InterfaceSetup` gives each test its ports: VFs, PFs, mixed TX and RX types, a PMD and kernel-socket pair, or native AF_XDP ports. Its `cleanup()` releases only the ports that the test made. Tests get it from the `setup_interfaces` fixture:

```python
from common.nicctl import InterfaceSetup


def test_example(setup_interfaces: InterfaceSetup, test_config):
    interfaces_list = setup_interfaces.get_interfaces_list_single(
        test_config.get("interface_type", "VF")
    )
```

To add a common helper:

1. Make a new Python module in the applicable subdirectory.
2. Write the purpose and the API of the module in its docstring.
3. Import the helper in the test modules that use it.

### Test frames (gen_frames.sh)

`common/gen_frames.sh` makes YUV test frames with FFmpeg. For each resolution (3840x2160, 1920x1080, 1280x720, 640x360) and each pixel format (`yuv422p`, `yuv422p10le`), it makes 30 seconds of the `testsrc` pattern at 120 fps.
Each frame shows its frame number at X=0, Y=20, the position that the OCR of the video integrity check reads. The script prints the MD5 sum of each file and compresses it to a `.tgz` file. It can also make MP4 files: remove the comment marks of these lines in the script.

```bash
cd tests/acceptance/common
./gen_frames.sh
```

The script needs an FFmpeg with `--enable-libfreetype`, `--enable-libharfbuzz` and `--enable-libfontconfig`, and it warns when one is missing. `No such filter: 'drawtext'` means that the FFmpeg is too minimal.

## Integrity checks

`common/integrity/` holds the tools that check the integrity of the video and audio data that MTL transports:

- Video: the check compares the MD5 sum of each received frame with the frames of the source. Text recognition (OCR, with OpenCV and pytesseract) reads the frame number in the first received frame, and the check aligns the source to it. Without OpenCV or pytesseract, or without a frame number in the frame, the check aligns by the MD5 sum of the first received frame.
- Audio: the check compares the received frames byte for byte against the looped source that the transmitter sends, from the point where the receiver joined the loop. RxTxApp loops whole frames and FFmpeg loops the whole file, so the check tries the two periods.
  It accepts up to two lost whole frames in the first five frames. A source of silence or a flat pattern matches at almost each position, so the check refuses it as a pass with no meaning.
- File mode checks one output file. Stream mode checks segmented files of a stream, with a segment number in each name, for example `out_name_001.yuv`. `ffmpeg -f segment` makes such files.

Install the Python packages (`opencv-python`, `pytesseract`) first. OCR also needs the `tesseract-ocr` package, which the setup of the video runner installs with `apt`.

```bash
pip install -r requirements.txt
```

Run the scripts from `tests/acceptance/common/integrity/`.

### Audio file mode

Compares a single audio file against a reference source file:

```bash
python audio_integrity.py file <source_file> <output_file> \
    --sample_size 2 --sample_num 480 --channel_num 2 \
    --output_path /path/to/output/dir \
    --min_frames 2500
```

`--sample_num` is the number of samples per *frame buffer*, not per packet. `--min_frames` fails a capture that holds fewer frames than a healthy run of that length records. Its default is 0, which sets no lower limit.

### Audio stream mode

Checks the integrity of segmented audio files from a stream:

```bash
python audio_integrity.py stream <source_file> <segment_prefix> \
    --sample_size 2 --sample_num 480 --channel_num 2 \
    --output_path /path/to/segments/dir
```

### Video file mode

Compares a single video file against a reference source file:

```bash
python video_integrity.py file <source_file> <output_file> <resolution> <format> \
    --output_path /path/to/output/dir
```

### Video stream mode

Checks the integrity of segmented video files from a stream:

```bash
python video_integrity.py stream <source_file> <segment_prefix> <resolution> <format> \
    --output_path /path/to/segments/dir \
    --segment_duration 3 --workers 5
```

### Integrity options

| Option | Script and mode | Default | What it does |
| --- | --- | --- | --- |
| `--sample_size` | Audio | 2 | Bytes per sample |
| `--sample_num` | Audio | 480 | Samples per frame buffer |
| `--channel_num` | Audio | 2 | Audio channels |
| `--output_path` | Audio and video | `/mnt/ramdisk` | The directory of the output file or of the segments |
| `--delete_file`, `--no_delete_file` | Audio and video | Delete | Delete the output files after the check, or keep them |
| `--min_frames` | Audio file mode | 0 | Fail a capture with fewer frames. 0 sets no lower limit |
| `--min_frames` | Video file mode | 1 | The whole frames that the recording must hold to be complete |
| `--segment_duration` | Stream mode | 3 | Seconds per segment |
| `--workers` | Video stream mode | 5 | Worker processes |

`test_audio_integrity.sh` and `test_audio_runner.py` test the audio check on generated PCM files.

### Integrity runners

`integrity_runner.py` gives Python classes that run an integrity check from a test. Each runner starts the script on the host that holds the file, over the host connection, with a limit of 600 seconds:

- `FileVideoIntegrityRunner`: for single video file validation
- `StreamVideoIntegrityRunner`: for video stream validation
- `FileAudioIntegrityRunner`: for single audio file validation
- `StreamAudioIntegrityRunner`: for audio stream validation

A test usually does not make a runner itself. It requests the `media_integrity` fixture and gives it to `execute_test(integrity=media_integrity)`.
The `IntegritySession` of the fixture selects `FileVideoIntegrityRunner` or `FileAudioIntegrityRunner` for the session type, and runs it before the adapter removes the RX file. See [Media integrity](../development/acceptance-design.md#52-media-integrity).

Example usage in a test script:

```python
from common.integrity.integrity_runner import FileAudioIntegrityRunner

# Create a runner instance
runner = FileAudioIntegrityRunner(
    host=host,
    test_repo_path=repo_path,
    src_url="/path/to/source.pcm",
    out_name="output.pcm",
    sample_size=2,
    sample_num=480,
    channel_num=2,
    out_path="/mnt/ramdisk",
    min_frames=2500,
)

# Run the integrity check
runner.setup()
result = runner.run()
assert result, "Audio integrity check failed"
```

The test scripts of the suite show more examples.

## FFmpeg handler

`common/ffmpeg_handler/` holds classes that build and run FFmpeg commands for the MTL plugin and for the Media Communications Mesh (MCM) plugin.

> **Note:** No test of this tree imports `common/ffmpeg_handler/`. Its `ffmpeg.py` imports `mcm.Engine`, a module of the Media Communications Mesh test framework, which is not in this tree. The FFmpeg tests of this suite use the adapter `mtl_engine/ffmpeg.py`.

| Module | What it holds |
| --- | --- |
| `ffmpeg_io.py` | `FFmpegIO`, `FFmpegVideoIO`, `FFmpegAudioIO` |
| `mtl_ffmpeg.py` | The `FFmpegMtl*` classes: the input and output of the MTL plugin (st20p, st22p, st30p) |
| `mcm_ffmpeg.py` | The `FFmpegMcm*` classes: the input and output of the MCM plugin |
| `ffmpeg.py` | `FFmpeg` (builds the command), `FFmpegExecutor` (starts and stops the process), and `no_proxy_to_prefix_variables()` |
| `ffmpeg_enums.py` | The format enumerations (`FFmpegAudioFormat`, `FFmpegAudioRate`, `FFmpegVideoFormat`, `MtlPcmFmt`, `MtlFAudioFormat`, `McmFAudioFormat`, `PacketTime`, `McmConnectionType`, `McmTransport`, `McmTransportPixelFormat`) and their helpers |
| `mtl_st30p.py` | No code: the license header only |

### FFmpegIO class and subclasses

```mermaid
classDiagram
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

    class FFmpegIO {
        read_at_native_rate : bool
        stream_loop : int
        input_path : str
        output_path : str
        get_command() : str
    }

    class FFmpegVideoIO {
        video_size : str
        f : str
        pix_fmt : str
    }

    class FFmpegAudioIO {
        ar : int
        f : str
        ac : int
    }

    class FFmpegMcmMemifAudioIO {
        channels : int
        sample_rate : int
        f : str
    }

    class FFmpegMcmMemifVideoIO {
        f : str
        conn_type : str
        frame_rate : str
        video_size : str
        pixel_format : str
    }

    class FFmpegMcmST2110CommonIO {
        buf_queue_cap : int
        conn_delay : int
        conn_type : str
        urn : str
        port : int
        socket_name : str
        interface_id : int
    }

    class FFmpegMcmST2110AudioIO {
        buf_queue_cap : int
        payload_type : int
        channels : int
        sample_rate : int
        ptime : str
        f : str
    }

    class FFmpegMcmST2110AudioRx {
        ip_addr : str
        mcast_sip_addr : str
    }

    class FFmpegMcmST2110AudioTx {
        ip_addr : str
    }

    class FFmpegMcmST2110VideoIO {
        transport : str
        buf_queue_cap : int
        payload_type : int
        transport_pixel_format : str
        video_size : str
        pixel_format : str
        frame_rate : str
        f : str
    }

    class FFmpegMcmST2110VideoRx {
        ip_addr : str
        mcast_sip_addr : str
    }

    class FFmpegMcmST2110VideoTx {
        ip_addr : str
    }

    class FFmpegMtlCommonIO {
        p_port : str
        p_sip : str
        dma_dev : str
        rx_queues : int
        tx_queues : int
        udp_port : int
        payload_type : int
    }

    class FFmpegMtlCommonRx {
        p_rx_ip : str
    }

    class FFmpegMtlCommonTx {
        p_tx_ip : str
    }

    class FFmpegMtlSt20pRx {
        video_size : str
        pixel_format : str
        fps : float
        timeout_s : int
        init_retry : int
        fb_cnt : int
        gpu_direct : bool
        gpu_driver : int
        gpu_device : int
        f : str
    }

    class FFmpegMtlSt22pRx {
        video_size : str
        pixel_format : str
        fps : float
        timeout_s : int
        init_retry : int
        fb_cnt : int
        codec_thread_cnt : int
        st22_codec : str
        f : str
    }

    class FFmpegMtlSt30pRx {
        fb_cnt : int
        timeout_s : int
        init_retry : int
        sample_rate : int
        channels : int
        pcm_fmt : str
        ptime : str
        f : str
    }

    class FFmpegMtlSt20pTx {
        fb_cnt : int
        f : str
    }

    class FFmpegMtlSt22pTx {
        fb_cnt : int
        bpp : float
        codec_thread_cnt : int
        st22_codec : str
        f : str
    }

    class FFmpegMtlSt30pTx {
        fb_cnt : int
        ptime : str
        f : str
    }
```

`mcm_ffmpeg.py` also has `FFmpegMcmMultipointGroupCommonIO` (a child of `FFmpegIO`) and its two children `FFmpegMcmMultipointGroupAudioIO` and `FFmpegMcmMultipointGroupVideoIO`. The diagram does not show them.

### FFmpeg class

```mermaid
classDiagram
    class FFmpeg{
        prefix_variables : dict
        ffmpeg_path : str = "ffmpeg"
        ffmpeg_input : FFmpegIO = None
        ffmpeg_output : FFmpegIO = None
        yes_overwrite : bool = False
        get_items() : dict
        get_command() : str
    }
```

### FFmpegExecutor class

```mermaid
classDiagram
    class FFmpegExecutor{
        host = host
        ff : FFmpeg = ffmpeg_instance
        _processes = []
        start()
        stop(wait = 0.0)
    }
```

`start()` starts the command of `ff` on the host and saves its output to a log file. `stop(wait)` waits up to `wait` seconds for each process to end, then stops it, and kills it if it does not stop. The constructor also takes an optional `log_path`.

### Audio format value matrix

> **Note:** The value "none" in the Tx `-pcm_fmt` column means that you must not use this switch for outbound transmissions.

<table>
<tr>
    <th rowspan=3>PCM format</th>
    <th rowspan=2>FFmpeg <code>-f</code></th>
    <th rowspan=2>Media Communications Mesh <code>-f</code></th>
    <th colspan=4>Media Transport Library</th>
</tr>
<tr>
    <th>Tx <code>-pcm_fmt</code></th>
    <th>Rx <code>-pcm_fmt</code></th>
    <th>Tx <code>-f</code></th>
    <th>Rx <code>-f</code></th>
</tr>
<tr>
    <th>FFmpegAudioIO</th>
    <th>FFmpegMcmMemifAudioIO<br />FFmpegMcmMultipointGroupAudioIO<br />FFmpegMcmST2110AudioIO</th>
    <th>FFmpegMtlSt30pTx</th>
    <th>FFmpegMtlSt30pRx</th>
    <th>FFmpegMtlSt30pTx</th>
    <th>FFmpegMtlCommonRx</th>
</tr>
<tr>
    <td>PCM16</td>
    <td><code>s16be</code><br />FFmpegAudioFormat.pcm16.value</td>
    <td><code>mcm_audio_pcm16</code><br />McmFAudioFormat.pcm16.value</td>
    <td rowspan=2>none</td>
    <td><code>pcm16</code><br />MtlPcmFmt.pcm16.value</td>
    <td><code>mtl_st30p_pcm16</code><br />MtlFAudioFormat.pcm16.value</td>
    <td rowspan=2><code>mtl_st30p</code><br />"mtl_st30p"</td>
</tr>
<tr>
    <td>PCM24</td>
    <td><code>s24be</code><br />FFmpegAudioFormat.pcm24.value</td>
    <td><code>mcm_audio_pcm24</code><br />McmFAudioFormat.pcm24.value</td>
    <!-- colspaned: <td>none</td> -->
    <td><code>pcm24</code><br />MtlPcmFmt.pcm24.value</td>
    <td><code>mtl_st30p</code><br />MtlFAudioFormat.pcm24.value</td>
    <!-- colspaned: <td><code>mtl_st30p</code><br />"mtl_st30p"</td> -->
</tr>
</table>

### FFmpeg handler running guide

This part tells how to prepare the FFmpeg classes to run a test with the FFmpeg handler. It is not complete yet.

<!-- Table with FFmpegExecutor structure -->
<table border="1px solid">
<tr>
    <td>
        <code>FFmpegExecutor(</code>
        <table border="1px solid">
        <tr>
            <td>
                <code>ff : FFmpeg(</code>
                <table border="1px solid">
                <tr>
                    <td><code>prefix_variables : dict()</code></td>
                    <td><code>ffmpeg_path : str</code></td>
                    <td><code>ffmpeg_input : FFmpegIO()</code></td>
                    <td><code>ffmpeg_output : FFmpegIO()</code></td>
                    <td><code>yes_overwrite : bool</code></td>
                </tr>
                </table>
                <code>)</code>
            </td>
            <td>
                <code>host</code>
            </td>
        </tr>
        </table>
        <code>)</code>
    </td>
</tr>
</table>
<!-- End of table with FFmpegExecutor structure -->

An `FFmpeg` object builds the command that `FFmpegExecutor` runs. It holds two main parts: `ffmpeg_input` and `ffmpeg_output`. Each part is an `FFmpegIO` object, or an object of a child class of `FFmpegIO`. `prefix_variables` is a dictionary.
The command starts with each key and value of it, as `key=value` and a space. `ffmpeg_path` is the path of the FFmpeg executable. The default is `ffmpeg`, the one in `$PATH`. `yes_overwrite` adds `-y` at the end of the command.

> Notes:
>
> 1. One instance takes one input and one output only. Filters can give more inputs and outputs, but the handler does not have them yet.
> 2. The [FFmpegIO class and subclasses](#ffmpegio-class-and-subclasses) graph shows the child classes of `FFmpegIO`.

### Assertion tests of the FFmpeg handler

Run the assertion tests of the `ffmpeg_handler` folder as modules. From the Engine folder of the test framework, use `python -m ffmpeg_handler.<module_name>`. For example, `python -m ffmpeg_handler.test_ffmpeg` runs the tests of `./ffmpeg_handler/test_ffmpeg.py`. This tree has no such test module in `common/ffmpeg_handler/` at the moment.

## Test strategy

This section tells how `tests/acceptance/` selects its cases. [Acceptance tests: design](../development/acceptance-design.md) tells how the framework works, and [Acceptance tests: setup and run](../development/acceptance_quickstart.md) tells how to run it.

### Test behavior, not adapters

A test verifies an MTL behavior, for example packet pacing, format conversion, stream integrity, or backend selection. The application adapters are the means to show that behavior. They are not a normal Cartesian test dimension, but their capability coverage must stay visible.

Use RxTxApp for the parameter sweeps of the library. Use FFmpeg and GStreamer in focused adapter-conformance and interoperability cases. Run each behavior only through the applications that can express it. When an adapter cannot express a behavior, keep an application leg that skips. The collected skip is the coverage record, and its reason names the missing capability.

Keep the capability skips few. Use the smallest representative input, and do not repeat the same gap across unrelated media or parameter axes. Remove the skip when the support is available. Do not use a skip to hide a reachable behavior that is unfinished or that fails. That case needs a test that runs, or a bug investigation.

### Parameter depth

Select the sweep depth from the implementation that the parameter selects.

| Class | Meaning | Coverage |
| --- | --- | --- |
| Path selector | Selects another tasklet, backend, queue model, codec, or hardware engine | Representative load ladder and coupled arithmetic axes |
| Arithmetic modifier | Changes packetization, pacing, timestamp, or buffer calculations | Boundary values and the axis used by the calculation |
| Value parameter | Copied or compared without changing the implementation | Two or three representative values |
| Deployment parameter | Controls placement, logging, or capacity | Performance or dedicated deployment tests |

Do not make full Cartesian products. Add a second axis only when the source code shows that the two values share control flow or arithmetic. For larger coupled sets, use pairwise cases.

### Pinned inputs

A test should change one named behavior and pin the unrelated inputs. A media filename must not hide a change of resolution, frame rate, format, or interlace state. Select explicit entries of `mtl_engine/media_files.py` as load anchors:

| Rung | Media | Purpose |
| --- | --- | --- |
| LS | `i576i50` | Interlaced SD and pacing fallback |
| L0 | `i720p59` | Low-cost progressive stream |
| L1 | `i1080p59` | Baseline functional stream |
| L2 | `i2160p59` | High bandwidth |
| L3 | `i2160p119` | High packet cadence |
| L4 | `i4320p29` | Large frames at throughput comparable to L3 |

Use the smallest subset that reaches the mechanism under test. An expensive rung needs a justification from the mechanism. A test that needs a specific pixel or transport format, codec, interlace state, audio layout, ancillary payload, or metadata item uses its specialized registry. The generic video ladder does not replace these behavior-specific inputs.

### Oracles

Each test must declare what makes it pass. It uses one or more of these oracles:

- the validation of the application result
- media integrity
- packet compliance
- a focused assertion for the selected behavior

A test that selects a path must assert the path that MTL resolved. A request for a pacing way, an RSS mode, or a transport backend is not sufficient, because MTL can fall back to another path and continue to transmit.

An unavailable oracle is explicit. Do not silently omit integrity or compliance to make a failing case pass. A lossy codec can use the application and compliance results when byte-exact integrity is not a valid property. [Oracles](../development/acceptance-design.md#5-oracles-what-actually-proves-a-pass) tells what each oracle proves.

### Interoperability

The cross-application coverage is one baseline case for each meaningful pair of TX and RX applications (`tests/single/cross_app/`). The resolution, frame rate, and codec matrices stay in their own functional suites, unless the negotiation depends on them.

Each application is paired with RxTxApp in the two directions, and its adapter runs the pair. GStreamer puts RxTxApp in place of its own element on one end.

### Redundancy

The suite tests ST 2022-7 as one session with two independent member streams. Each member uses a different interface path, and the compliance analysis must include each captured destination. A redundant result is valid only when the two member streams each satisfy their required oracle.

### Assets

Acceptance assets must be deterministic and registered in `mtl_engine/media_files.py`. The generation metadata must agree with the declared pixel and transport formats. A new test must not depend on an undocumented media corpus of one host.

### Review checklist

Before you merge a matrix change, make sure that:

1. The test names one behavior, and each additional axis has a mechanism in the source code.
2. Each parameter is part of the universal vocabulary (`mtl_engine/config/universal_params.py`), and only the adapters that support it translate it.
3. An unsupported application combination has a precise, collected skip at a representative input. A supported combination stays executable.
4. Each case has a meaningful oracle. A path selector also has an assertion of the resolved path.
5. Collection succeeds, and the change of the matrix size is intentional.
6. Representative hardware cases pass on each required NIC family, or carry a precise hardware capability marker (`requires_txpp`, `requires_dsa`, `requires_nic_family`).

## Add a test

1. Make a new test file in the directory of its protocol or backend: `tests/single/<suite>/` or `tests/dual/<suite>/`.
2. Use the fixtures for the setup and the cleanup. The fixtures and the adapter own the VFs, the hugepages, the IP addresses, the media staging, the capture, the processes, the logs and the CSV rows ([What a test case owns](../development/acceptance-design.md#3-what-a-test-case-owns)).
3. Add the markers: a suite marker (`smoke`, `nightly`, `dual`, ...) and a side marker (`tx_side`, `rx_side`, `tx_and_rx`).
4. Write the purpose and the expected result of the test in its docstring.
5. Apply the [test strategy](#test-strategy) and its [review checklist](#review-checklist).

<details>
<summary>Example: a single-host ST 2110-20 test</summary>

```python
import pytest
from common.nicctl import InterfaceSetup
from mtl_engine import ip_pools
from mtl_engine.media_files import yuv_files_422p10le


@pytest.mark.nightly
@pytest.mark.tx_and_rx
@pytest.mark.parametrize("application", ["rxtxapp", "ffmpeg"])
@pytest.mark.parametrize(
    "media_file",
    [yuv_files_422p10le["Penguin_1080p"]],
    indirect=["media_file"],
    ids=["Penguin_1080p"],
)
def test_st20p_example(
    application,
    app_factory,
    hosts,
    mtl_path,
    setup_interfaces: InterfaceSetup,
    test_config,
    test_time,
    pcap_capture,
    output_files,
    media_integrity,
    media_file,
):
    """ST 2110-20 1080p multicast: the stream is compliant and arrives intact."""
    media_file_info, media_file_path = media_file
    host = list(hosts.values())[0]
    interfaces_list = setup_interfaces.get_interfaces_list_single(
        test_config.get("interface_type", "VF")
    )

    app = app_factory(application)
    app.create_command(
        session_type="st20p",
        nic_port_list=interfaces_list,
        test_mode="multicast",
        destination_ip=ip_pools.rx_multicast[0],
        port=20000,
        width=media_file_info["width"],
        height=media_file_info["height"],
        framerate=f"p{media_file_info['fps']}",
        pixel_format=media_file_info["file_format"],
        transport_format=media_file_info["format"],
        input_file=media_file_path,
        output_file=output_files.register(f"{media_file_path}.out"),
        test_time=test_time,
    )
    app.execute_test(
        build=mtl_path,
        test_time=test_time,
        host=host,
        compliance=pcap_capture,
        integrity=media_integrity,
    )
```

</details>

`tests/single/st20p/test_fps.py` and `tests/single/st20p/test_resolutions.py` are complete examples.

## CI

Each CI job runs pytest through `task ci:pytest-run -- <mode>`, which is `.github/scripts/ci/pytest/pytest-run.sh`. The script adds `--test_config`, `--topology_config`, and an HTML report (`--template=html/index.html --report=<file>`).
Before that, the `pytest-setup` action prepares the virtual environment, checks the SSH login of the suite, makes the session ID, and generates the configuration files. After the run, the `pytest-collect` action uploads the reports and kills the test processes.
[The tests in CI](README.md#the-tests-in-ci) lists the jobs of all tiers.

### PR smoke tests

The `run-smoke-tests` job of `cicd-pr-check.yml` runs on the build artifacts of the same workflow. It runs only in the upstream repository. It runs on a manual run, and when the change matches the `smoke_tests` filter of `.github/path_filters.yml`, for example `tests/acceptance/**` and the pytest CI files. Each leg runs on a host of its NIC label:

| NIC label | Suite | pytest selection | Capture and compliance | Job time limit | Blocks the PR |
| --- | --- | --- | --- | --- | --- |
| `e810` | `smoke` | `./tests -m smoke -x` | Yes | 90 min | Yes |
| `e830` | `smoke` | `./tests -m smoke -x` | Yes | 90 min | Yes |
| `e835` | `smoke` | `./tests -m smoke -x` | Yes | 90 min | Yes |
| `i225` | `smoke-low-bandwidth` | `./tests -m low_bandwidth`, 60 s of traffic per case | No: the card has no port for capture | 45 min | No (`continue-on-error`) |

`-x` stops the smoke run at the first failure. The low-bandwidth leg does not stop, so one failure does not hide the others. The smoke legs also check the disk space, the media share and the EBU LIST server before the run. A smoke leg writes `report.html` and `report.json` at the repository root, uploads them as `smoke-test-report-<nic>`, and adds the result to the job summary.

### Nightly tests

The `run-pytest` job of `nightly.yml` runs on each of the `e810`, `e830` and `e835` labels, for each of these directories of `tests/single/`: `cross_app`, `st40p`, `gstreamer`, `kernel_socket`, `rss_mode`, `rx_timing`, `st20p`, `st22p`, `st30p`, `xdp`.
Each leg runs `./tests/single/<dir> -m nightly`. The `st20p` directory takes about 6 hours on one runner, so it runs as 4 shards (`--shard K/4`). The job time limit is 720 minutes.

The nightly of `main` starts with a `workflow_dispatch`. A manual run can set these inputs:

- `pytest`: run the pytest legs, or not.
- `pytest_dir`: run only this directory of `tests/single/`.
- `pytest_filter`: a `-k` expression for each directory.

Each leg uploads `nightly-test-report-<nic>-<dir>` (with `-<shard>` for a shard) and `system-info-<nic>-<dir>`. `aggregate-python-reports` combines the pytest reports into `nightly-pytest-combined-report`. `combined-report` puts the pytest, gtest and unit results into one `combined_nightly_report.html`: [The nightly report](README.md#the-nightly-report).

The nightly does not run the other directories of `tests/single/` (`backends`, `dma`, `manager`, `performance`, `ptp`, `st20`, `virtio_user`), or `tests/dual/`. The PR smoke run includes the `smoke` cases of all directories.

### Other workflows

| Workflow | Starts | Runs on | pytest selection |
| --- | --- | --- | --- |
| `performance.yml` | Each day at 22:00 UTC, and by hand | `[self-hosted, perf, sut]` | `./tests/dual/performance -k "1080p and 59fps"` by default, with `-m`, `--num_sessions`, `--sch_quota` and `--sut_app_args` from the inputs. The scheduled run, or a run that asks for it, adds `--perf_compliance` |
| `perf-compare.yml` | By hand | The pair of performance hosts | `./tests/dual/performance/test_perf_compare.py` with the `--perf_compare_*` options ([perf_compare.md](../development/perf_compare.md)) |
| `custom-pytest.yml` | By hand | The NIC that the run selects: `e810`, `e830`, `e825` or `e835` | `./<dir>` with `-m <marker>` and `-k <filter>` from the inputs |

## Reports

A run writes these files:

| File | What it holds |
| --- | --- |
| `logs/<date>T<time>/` | One directory per pytest session, with a log file per test, the MtlManager and application output, and the rendered JSON configurations. A session that selects only performance tests writes to `logs/performance/` |
| `logs/latest` | A symbolic link to the directory of the last session |
| `pytest.log` | The pytest log (`log_file` of `pytest.ini`). The suite copies it into `logs/latest/` at the end of the session |
| `logs/latest/report.csv` | One row per test: `ID`, `Test case`, `Commands`, `Status`, `Result`, `Compliance`, `Issue`, `Result note` |
| Platform JSON files | The software and hardware configuration of each host, in the log directory (`collect_platform_config` fixture) |
| `report.html` | The HTML report, when the command has `--template=html/index.html --report=report.html` |
| `report.json` | The JSON report of the smoke run in CI (`--json-report`) |

To make an HTML performance report from the log directories:

```bash
cd tests/acceptance
./venv/bin/python3 common/generate_report.py logs/ -o performance_report.html
```

The report shows the sweep results, the platform configuration, the throughput and the CPU cores of each test. `--branch`, `--commit`, `--run-id`, `--run-url` and the `--history-*` options add the data of a CI run.

> **Note:** The `test_config` fixture holds the EBU LIST password, and a long traceback prints the arguments of each function. So the CI performance runs use `--tb=short` when they ask for compliance. Use `--tb=short` too when you publish the log of a run with an `ebu_server` password.

[Output](../development/acceptance_quickstart.md#output) tells how to search the logs, and [Troubleshooting](../development/acceptance_quickstart.md#troubleshooting) gives the fix for each common symptom.
