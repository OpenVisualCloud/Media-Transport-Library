# Acceptance Tests: Setup and Run

This document tells how to set up a host for `tests/acceptance/`, run the suite, and repair the frequent faults. [Acceptance tests](../tests/acceptance.md) gives the design of the suite. [build.md](../getting_started/build.md) and [run.md](../getting_started/run.md) tell how to build and run MTL.

## The `.local_install` rule

pytest starts each binary from `.local_install/` of the MTL tree. This tree is not the `build/` and `/usr/local` install that KahawaiTest uses. `tests/acceptance/mtl_engine/const.py` sets it (`PREFIX = ".local_install"`). This rule is the most frequent cause when a host with a built MTL cannot run a test.

RxTxApp and MtlManager are in `.local_install/mtl/bin/`, FFmpeg and ffprobe in `.local_install/ffmpeg/bin/`, and the GStreamer plugin in `.local_install/gstreamer/gstreamer-1.0/`. `build/manager/MtlManager` and `tests/tools/RxTxApp/build/RxTxApp` do not count. When the tree is missing, the `mtl_manager` fixture fails with `Failed to start MtlManager on host`, and KahawaiTest still runs.

## Prerequisites

| Requirement | Note |
| --- | --- |
| Python 3.10 to 3.13 | pytest 9 and `pytest-mfd-config` need it, and the integrity scripts use `match`. The setup makes the virtual environment |
| Root access | The suite logs in as `root@` over SSH, also on a single host. The NIC, VFIO, capture, clock and hugepage setup need it. There is no unprivileged mode, and no check before the run |
| An Intel E810, E830 or E835 NIC | The suite makes the VFs. Do not make them by hand. VF mode needs SR-IOV |
| The build in `.local_install` | [The `.local_install` rule](#the-local_install-rule) |
| Test media | On NFS, or generated locally: [Test media](#test-media). A missing file skips the test |
| A second NIC port on its kernel driver | Only for the capture. In PF mode, it must be in another IOMMU group than the PF of the test, else the test fails |
| FFmpeg, GStreamer, an EBU LIST server, a PTP grandmaster | Only for their tests, for the compliance verdict, and for a real network PTP claim. The setup builds FFmpeg and GStreamer into `.local_install`. The suite does not use the system packages |

The suite runs its own MtlManager from `.local_install`. On a host that the [Quick Start](../getting_started/build.md#quick-start-one-command) or `mtl_host_setup` prepared, it stops `mtl-manager.service` for the run and starts it again at the end. Two MtlManager processes cannot share the socket `/var/run/imtl/mtl_manager.sock`.

## Automated setup

`.github/scripts/acceptance_setup.sh` prepares a host in two phases. `acceptance_setup_base.sh` installs the packages, the ICE driver, DPDK, MTL and the plugins into `.local_install`, and sets the hugepages and the CPU governor. `setup_acceptance.sh` mounts the NFS media, and sets up the root SSH login to the local host, the virtual environment and the configuration files.

```bash
./.github/scripts/acceptance_setup.sh status   # read-only probe, changes nothing
./.github/scripts/acceptance_setup.sh setup    # interactive: asks for the PF, the NFS source and the EBU LIST server
./.github/scripts/acceptance_setup.sh setup --auto --pf-bdf=<pf-bdf> --nfs-source=<nfs-server>:<export>   # no prompts, for CI
```

A cold setup takes 7 to 10 minutes. Do not stop the first run. At the end, the script prints the pytest command to run. The two phases are idempotent, so a second run on a prepared host is safe and takes seconds.

| Flag | What it does |
| --- | --- |
| `--base-only`, `--pytest-only` | Runs only one phase. `--check-only` probes the pytest phase and changes nothing (exit 2 when a stage must install) |
| `--pf-bdf=BDF`, `--nfs-source=HOST:/EXPORT`, `--nfs-persist` | The PF of the test (a comma-separated list gives candidates), the NFS export of the media, and an `/etc/fstab` entry for it |
| `--ffmpeg`, `--no-ffmpeg`, `--gstreamer`, `--no-gstreamer` | Builds a plugin or not. FFmpeg is on by default, GStreamer is off |
| `--ebu-ip=IP`, `--ebu-user=USER`, `--capture-pci-device=BDF` | The EBU LIST server, and the second PF for the capture. Put the password in `EBU_PASSWORD`, not on the command-line |
| `--nr-hugepages=N`, `--build-mode=MODE`, `--test-time=N`, `--yes` | The 2 MB hugepages (default 2048), `release`, `debug` or `debugonly`, `test_time` (default 30), and no last confirmation. `-h` lists all flags |

## Manual setup

The script does all these steps. Do them by hand only to debug or change one stage.

```bash
cd tests/acceptance
python3 -m venv venv
source venv/bin/activate
pip install -r requirements.txt
pip install -r common/integrity/requirements.txt
```

The OCR of the video integrity check also needs the `tesseract-ocr` package.

## Configuration

The setup makes `configs/test_config.yaml` and `configs/topology_config.yaml`. Edit them only to change a value. The examples in `configs/examples/` hold placeholder values. Replace each placeholder before a run, because the tests fail with them.

### test_config.yaml

```yaml
session_id: 0                 # Required, 0-255. Selects 192.168.<id>.x and 239.1.<id>.x. The redundant port uses 192.168.<id+1>.x
mtl_path: /path/to/Media-Transport-Library   # Holds .local_install/ and script/mtl_nicctl.sh
media_path: /mnt/media        # The media directory (default /mnt/media)
test_time: 30                 # Seconds of traffic for each case (default 30). Some cases use more
interface_type: VF            # VF (default), PF, KERNEL (kernel-socket backend), or <n>VFxPF (n VFs on each PF)
delay_between_tests: 3        # The maximum wait in seconds for VFIO to become idle. 0 disables the wait
ramdisk:
  media: {mountpoint: /mnt/ramdisk/media, size_gib: 32}   # media_file copies each source file to this RAM disk
  pcap_dir: /home/pcap_files  # The pcap RAM disk. prepare_ramdisk mounts it when capture_cfg.enable is true
  tmpfs_size_gib: 768
capture_cfg:
  enable: false               # false turns off the capture and the compliance check. Absent or true: on
  pcap_dir: /tmp              # The directory of the pcap files
  # capture_time: 5           # Seconds of capture. Default: the packets of 4 frames
  # frames_number: 4          # Frames to capture. The fixture changes it to a packet count
  # sniff_interface: enp24s0f0      # The capture NIC by OS name. First priority
  # sniff_interface_index: 1        # The capture NIC by index into network_interfaces
  # sniff_pci_device: 8086:12d2     # The capture NIC by vendor:device ID. Last priority
  # phc_sync: true            # Disciplines the capture PHC to TAI (phc2sys). false when MTL paces from the PHC (enable_ptp)
  # silent: true              # Runs netsniff-ng without its packet output
ebu_server: {ebu_ip: <ebu-list-address>, user: <user>, password: <password>, proxy: false}   # The EBU LIST server
```

- When `mtl_path` is absent, the suite uses `mtl_path` of the host in the topology, else the MTL tree that holds `conftest.py`.
- With `capture_cfg.enable: false`, `pcap_capture` gives `NO_COMPLIANCE`: no capture and no EBU LIST upload. The test runs, and its other oracles give the result.
- With the capture on, a test that uses `pcap_capture` fails when `ebu_server` is missing.
- `compliance` does not change the run. `gen_config.py` writes `true` when it has an EBU LIST server and a capture NIC, and the setup scripts show the value.
- The code does not read `build`, `ramdisk.pcap.mountpoint` or `ramdisk.pcap.size_gib`.
- The fixture names the pcap file after the test. It does not read the old keys `capture_cfg.test_name` and `capture_cfg.interface`. Install `netsniff-ng` on the capture host.

### topology_config.yaml

```yaml
metadata:
  version: '2.4'
hosts:
  - name: host                # A dual-host run names its second host client
    instantiate: true
    role: sut                 # sut, or client for the other host of a dual-host run
    network_interfaces:       # In order: 0 = TX (primary), 1 = RX (redundant), then other ports
      - pci_device: 8086:1592 # vendor:device, not a PCI address
        interface_index: 0    # The index among the ports of the host with this pci_device
      - pci_device: 8086:1592
        interface_index: 1
    connections:
      - ip_address: 127.0.0.1 # 127.0.0.1 for the local host
        connection_type: SSHConnection
        connection_options:
          port: 22
          username: root
          password: ''        # Required. '' for a key login
          key_path: /root/.ssh/id_rsa
```

`hosts[].extra_info` can set `mtl_path` and `media_path` for each host, and `nicctl_path` when `mtl_nicctl.sh` is not in `<mtl_path>/script`. Do not set `extra_info.custom_interface`: `common/nicctl.py` reads it with a subscript, and the test fails with `TypeError: 'ExtraInfoModel' object is not subscriptable`.

To prepare the file by hand:

1. Find the vendor:device ID of the NIC: `lspci -nn | grep Ethernet`. Use the ID in the last brackets, for example `[8086:1592]`.
2. Make sure that the SSH key exists. To make a key, use `ssh-keygen -t rsa -b 4096`.
3. Put the public key in `/root/.ssh/authorized_keys` of each host.
4. Make sure that `<mtl_path>/.local_install/mtl/bin` and the media directory exist.

### gen_config.py

`configs/gen_config.py` writes the two files into the current directory. It takes PCI addresses (BDFs) and changes each one to its vendor:device ID. For a dual-host run, give one value for each host: the last host is the `sut`, and each other host is a `client`.

```bash
cd tests/acceptance/configs
../venv/bin/python3 gen_config.py --session_id 0 \
    --mtl_path /path/to/Media-Transport-Library \
    --pci_device 0000:18:00.0 \
    --ip_address 127.0.0.1 --username root \
    --key_path /root/.ssh/id_rsa --no_capture
```

| Argument | What it does |
| --- | --- |
| `--session_id`, `--mtl_path`, `--ip_address`, `--username` | Required. One `--mtl_path`, `--ip_address` and `--username` for each host |
| `--pci_device` | Required. The PCI addresses of the NIC ports, one comma-separated list for each host. Without `--capture_pci_device`, the second address is the capture NIC |
| `--password`, `--key_path` | The SSH password or the key, one for each host. Give one of them |
| `--ebu_ip`, `--ebu_user` | The EBU LIST server. The password comes from `--ebu_password` or from `EBU_PASSWORD`, which keeps it out of the process list |
| `--test_time`, `--media_path` | Default 60 and `/mnt/media` |
| `--no_capture` | Writes `capture_cfg.enable: false`, so the second port is free for the ST 2022-7 tests |
| `--interface_type` | `VF` (the default, SR-IOV cards), `PF` (cards without SR-IOV, for example a two-port i225 or i226), or `KERNEL` (the only backend that a single-port card can serve) |
| `--capture_pci_device` | The PCI address of a capture NIC of the `sut` host, separate from the ports of `--pci_device` |

### Local copies

Git ignores the two files in `configs/`, so a git command cannot restore an old value. Keep a copy before a temporary change.
To keep one configuration for each environment, copy the files, for example to `configs/test_config.local.yaml`, and give the copies to `--test_config` and `--topology_config`. The framework does not look for a `.local.yaml` file itself.
Git does not ignore other filenames, so keep the copies out of a commit: they can hold a password.

## Test media

CI uses the media corpus on NFS at `/mnt/media`. `mtl_engine/media_files.py` lists the files.

To make synthetic transport-format files for a local diagnostic run:

```bash
cd tests/acceptance
./venv/bin/pip install -r tools/requirements-assets.txt
./venv/bin/python3 tools/gen_acceptance_assets.py --out /tmp/mtl-media-generated
```

- The generator does not overwrite a file without `--force`. `--dry-run` shows the files and writes nothing. `--only NAME` makes one file.
- The frames have color bars, gradients, motion and frame-index markers, so the integrity checks see transport corruption.
- The setup and pytest never start the generator, and it does not replace a missing NFS mount.
- Set `media_path` to the generated directory only for a local diagnostic run. Do not generate files into the CI NFS mount.

`common/gen_frames.sh` (`cd tests/acceptance/common && ./gen_frames.sh`) makes the YUV frames of the video integrity check. It makes 30 seconds of the `testsrc` pattern at 120 fps for 3840x2160, 1920x1080, 1280x720 and 640x360, in `yuv422p` and `yuv422p10le`.
It prints the MD5 sum of each file and compresses the file to a `.tgz` file. To make MP4 files too, remove the comment marks of these lines in the script. It needs an FFmpeg with `--enable-libfreetype`, `--enable-libharfbuzz` and `--enable-libfontconfig`.
`No such filter: 'drawtext'` means that the FFmpeg is too minimal (`sudo apt install ffmpeg`).

The ST 2110-40 GStreamer suites keep their inputs and outputs on `ramdisk.media.mountpoint`. Mount and size that RAM disk, else the files go to `/tmp`.

## Run the tests

Run pytest from `tests/acceptance/`, as root, with the interpreter of the virtual environment. The configuration paths, `pytest.ini`, `pytest.log` and `logs/` are relative to that directory. `sudo python3` uses the system interpreter, which does not have pytest or the `pytest-mfd-config` plugin that registers `--topology_config` and `--test_config`.

### Select tests

```bash
cd tests/acceptance
PY="sudo -E ./venv/bin/python3 -m pytest --topology_config=configs/topology_config.yaml --test_config=configs/test_config.yaml"

$PY -m smoke -v                            # the smoke tests
$PY tests/single/ -v                       # all single-host tests
$PY tests/single/st20p/ -v                 # one suite
$PY tests/single/st30p/ -m nightly -v      # a marker in one suite
$PY tests/single/st40p/ -k multicast -v    # a substring of the test ID
$PY "tests/single/st20p/test_fps.py::test_st20p_fps[|fps = p60|-Penguin_1080p-|application = rxtxapp|]" -v
$PY tests/single/st20p/ -m nightly --shard 2/4 --collect-only -q   # list one shard, run nothing
```

Put quotes around a test ID that holds `[`, `]` or `|`. `--collect-only -q` shows the exact test IDs. Select the tests of the engine (`mtl_engine/tests/`) by path.

### Markers

`pytest.ini` holds the markers.

| Marker | Meaning |
| --- | --- |
| `smoke` | The smallest set that shows that the host works |
| `low_bandwidth` | The session stays under 2 Gbps on the wire, so it also fits a 2.5 GbE NIC (i225, i226) |
| `nightly` | The bulk of the single-host coverage |
| `dual` | The dual-host suite |
| `performance` | A capacity sweep |
| `base_performance` | The baseline subset (1080p 59fps). pytest adds it at collection to each test ID that holds `1080p` and `59fps` |
| `perf_compare` | Two builds side by side ([perf_compare.md](perf_compare.md)). pytest deselects it when `--perf_compare_slots` is not set |
| `ptp` | The test uses the internal PTP of MTL. `phc2sys` is off |
| `tx_side` | The test checks a TX-side property (pacing, packing, transport format, cadence on the wire). The compliance verdict has a meaning |
| `rx_side` | The test checks only an RX-side property (RSS queue distribution, RX timing parser). Do not use the compliance verdict |
| `tx_and_rx` | The test checks a TX-side property (compliance) and an RX-side property (integrity or an RX feature) |
| `allow_wide_compliance` | ST 2110-21 "wide" video VRX and Cinst pass the EBU LIST check, in place of a failure |
| `sniff_interface_index(n)` | Captures on `host.network_interfaces[n]`, before the `capture_cfg` `sniff_*` keys |
| `requires_txpp` | Needs the TxPP launch-time engine (E830 and E835 only). Skips on another NIC |
| `requires_dsa` | Needs a DSA or DMA device (`--dma`). Skips without `--dma` |
| `requires_nic_family(...)` | Needs one of the named NIC families, for example `requires_nic_family("e830", "e835")`. Skips on another family |
| `refactored` | The test uses the `Application` adapters |
| `verified` | The test is validated and expected to pass in CI: [Verified tests](../tests/acceptance.md#verified-tests) |

The two performance markers select no test of `tests/single/`. Select the `tests/single/performance/` modules by path.

### Options

| Option | What it does |
| --- | --- |
| `--keep all\|failed\|none` | The result media files that stay. Default `none` |
| `--dmesg clear\|keep` | `clear` clears the kernel ring buffer before each test. Default `keep` |
| `--dma <list>` | The PCI addresses of the DMA devices |
| `--shard K/N` | Runs only shard K of N of the selected tests. The N shards together run each test one time |
| `--num_sessions N`, `--sch_quota N` | Performance sweeps: a fixed session count in place of the search, and the session quota of a scheduler |
| `--sut_app_args='ARGS'` | Performance sweeps: extra RxTxApp arguments for the measured application |
| `--perf_compliance` | Performance sweeps: after each sweep without redundancy, EBU LIST judges the streams that TX sends at the maximum. In an RX sweep, that TX is the companion. Needs `ebu_server` |
| `--perf_compare_*` | perf-compare: [perf_compare.md](perf_compare.md) |

`conftest.py` registers `--time`, `--media`, `--build` and `--nic`, but no code reads them. The runtime comes from `test_time` in `test_config.yaml` (default 30). Set the paths in `test_config.yaml` and the ports in `topology_config.yaml`.

### CPU isolation

A test that is sensitive to CPU stalls runs RxTxApp in an exclusive CPU partition (`cpu_isolation="require"`). The `rx_timing/video/` tests, `st20p/test_pacing_way.py` and the dual-host performance sweep do this. The adapter runs `sudo -n timeout ... tests/tools/isolate/isolate.sh -- setpriv ...`, with the first interface as port P. The test fails when the host cannot give a partition.

1. Make sure that the host meets the requirements of [isolate.sh](test_tools.md#cpu-isolation-isolatesh).
2. Give the test account passwordless `sudo -n`.
3. Give the interfaces of such a test as PCI addresses.

### Output

| File | What it holds |
| --- | --- |
| `logs/<date>T<time>/` | One directory for each pytest session (root-owned): a log file for each test, the MtlManager and application output, and the JSON configurations. A session of only performance tests writes to `logs/performance/` |
| `logs/latest` | A symbolic link to the directory of the last session |
| `pytest.log` | The pytest log. The suite copies it into `logs/latest/` at the end of the session |
| `logs/latest/report.csv` | One row for each test: `ID`, `Test case`, `Commands`, `Status`, `Result`, `Compliance`, `Issue`, `Result note` |
| Platform JSON files | The software and hardware configuration of each host, in the log directory |
| `report.html` | The HTML report, with `--template=html/index.html --report=report.html` |
| `report.json` | The JSON report of the smoke run in CI (`--json-report`) |

```bash
sudo grep -E "EAL|hugepage|VF|RxTxApp|Traceback|err:" logs/latest/*.log | head -40   # search the logs
$PY -m smoke --template=html/index.html --report=report.html                       # an HTML run report
./venv/bin/python3 common/generate_report.py logs/ -o performance_report.html      # an HTML performance report
```

The performance report shows the sweep results, the platform configuration, the throughput and the CPU cores of each test. `--branch`, `--commit`, `--run-id`, `--run-url` and the `--history-*` options add the data of a CI run.

> **Note:** The `test_config` fixture holds the EBU LIST password, and a long traceback prints the arguments of each function. Use `--tb=short` when you publish the log of a run with an `ebu_server` password. The CI performance runs do this when they ask for compliance.

## Integrity checks by hand

Run the scripts from `tests/acceptance/common/integrity/`:

```bash
python audio_integrity.py file <source_file> <output_file> --sample_size 2 --sample_num 480 --channel_num 2 --output_path /path/to/output/dir --min_frames 2500
python audio_integrity.py stream <source_file> <segment_prefix> --sample_size 2 --sample_num 480 --channel_num 2 --output_path /path/to/segments/dir
python video_integrity.py file <source_file> <output_file> <resolution> <format> --output_path /path/to/output/dir
python video_integrity.py stream <source_file> <segment_prefix> <resolution> <format> --output_path /path/to/segments/dir --segment_duration 3 --workers 5
```

| Option | Script and mode | Default | What it does |
| --- | --- | --- | --- |
| `--sample_size`, `--sample_num`, `--channel_num` | Audio | 2, 480, 2 | Bytes for each sample, samples for each frame buffer (not for each packet), channels |
| `--output_path`, `--delete_file`, `--no_delete_file` | Audio and video | `/mnt/ramdisk`, delete | The directory of the output file or of the segments. Remove or keep the output files after the check |
| `--min_frames` | File mode | Audio 0, video 1 | Audio: fail a capture with fewer frames than a healthy run of that length (0 sets no limit). Video: the whole frames of a complete recording |
| `--segment_duration`, `--workers` | Stream mode | 3, 5 | Seconds for each segment. Worker processes (video only) |

## FFmpeg handler running guide

The [FFmpeg handler](../tests/acceptance.md#ffmpeg-handler) needs `mcm.Engine` of the MCM test framework, which is not in this tree. To run a command with it:

1. Make the input and the output: two `FFmpegIO` objects, or objects of child classes, for example `FFmpegMtlSt20pRx`.
2. Make an `FFmpeg` object with the input and the output. As necessary, set `prefix_variables`, `ffmpeg_path` and `yes_overwrite`.
3. Make an `FFmpegExecutor` with the host and the `FFmpeg` object, and optionally `log_path`.
4. Call `start()`.
5. Call `stop(wait)`.

To run the assertion tests of the handler, go to the Engine folder of the test framework. Then run each test as a module: `python -m ffmpeg_handler.<module_name>`. For example, `python -m ffmpeg_handler.test_ffmpeg` runs `./ffmpeg_handler/test_ffmpeg.py`. This tree has no such test module.

## IPMX

The `tests/single/ipmx/` cases check IPMX senders with the VSF TR-10 TP-1
section 13 scripts. They skip unless all of these are in place:

- MTL in `.local_install` built with `-Denable_ipmx=true` (`ipmx=true` in
  its `mtl.pc`).
- A clone of the VSF IPMX test scripts (`nmos-testing-ipmx`), named by
  `ipmx.vsf_path` in `test_config.yaml` (see
  [configs/examples/test_config.yaml](../../tests/acceptance/configs/examples/test_config.yaml), or
  `gen_config.py --ipmx_vsf_path`). The scripts are not copied into this
  repository.
- A Python 3 interpreter for the scripts (`ipmx.vsf_python`, default
  `python3`; scapy is optional), plus tcpdump, reordercap, editcap and tshark
  on the host.

The JPEG XS cases (`test_ipmx_st22p.py`) also need:

- The SVT-JPEG-XS MTL plugin, enabled in `.local_install/conf/kahawai.json`,
  and its `mtl-plugin/` directory as `ipmx.svt_plugin_dir`: the cases load
  its `ipmx_1080p.json` / `ipmx_2160p.json`, switched to Sublev4bpp for the
  4 bpp points. The RGB 4:4:4 8-bit (`GBRPLANAR8`) and 10-bit
  (`GBRPLANAR10LE`, IDs `rgb10_*`) points use the same files.
- MTL scheduler CPUs that no other thread uses. The SVT encoder and decoder
  threads float over every CPU of the process; on a scheduler CPU they delay
  the TX frame start by milliseconds, which fails TR-10-9 section 11.2. Keep
  them off with a cpuset (`isolcpus`, or a cgroup holding the MTL lcores
  apart) and name those CPUs in `ipmx.lcores` (RxTxApp `--lcores`).
  `cpu_isolation="require"` does not help here: it puts the SVT threads into
  the same small partition.

The capture runs on the kernel netdev of the RX VF's PF, with hardware
timestamps, so the TX and RX ports must reach each other over the cable (VFs
of two PFs); the cases skip otherwise. The validators read 2 s of frames
(TR-10-9 section 11.2), or `ipmx.max_frames` if larger; a 2160p raw case takes
about 45 minutes. The capture and the SDP of each case stay in
`/tmp/ipmx_acceptance/<case>/`.

## Troubleshooting

Start with `./.github/scripts/acceptance_setup.sh status`. It checks the kernel, the hugepages, the governor, the ICE driver, the NIC PFs, the `.local_install` build, the NFS, the virtual environment and the configuration files in one read-only pass. It usually names the broken stage. Run `setup --base-only` or `setup --pytest-only` again to repair it.

| Symptom | Cause and repair |
| --- | --- |
| `No module named pytest`, or `unrecognized arguments: --topology_config` | The interpreter is not the one of the virtual environment, so pytest or `pytest-mfd-config` is missing. Use `sudo -E ./venv/bin/python3` |
| `Failed to start MtlManager on host` | `.local_install` is missing. Run the setup again. A `build/` install does not count |
| `RxTxApp: command not found` | The same cause: build into `.local_install`, not into `tests/tools/RxTxApp/build/` |
| `error while loading shared libraries: librte_*.so` | The linker cache is old. Run `sudo ldconfig`, then check `ldd .local_install/mtl/bin/RxTxApp` |
| `Media file not present ...` (ERROR), `cp: cannot stat /mnt/media/...` | The NFS is not mounted, or it is empty. Run the setup again with the NFS source |
| `mount: bad option ... helper program` | `nfs-common` is not installed. Run the setup again |
| `no element "mtl_st20p_tx"` | The GStreamer plugin is not in `.local_install`. Run the setup again with `--gstreamer` |
| `RemoteProcessInvalidState: Process is finished` (FFmpeg) | The FFmpeg of `.local_install` is missing. Run the setup again with `--ffmpeg` |
| `Incorrect format ... PCIDevice`, `sniff_pci_device ... not found` | A PCI address (BDF) is in a field that needs `vendor:device` |
| `SSHConnection.__init__() missing ... 'password'` | Add `password: ''` to the topology connection |
| `TypeError: 'ExtraInfoModel' object is not subscriptable` | Remove `extra_info.custom_interface` from the topology |
| `Permission denied (publickey)` for `root@127.0.0.1` | The public key is not in `/root/.ssh/authorized_keys` |
| `ValueError: q must be exactly 160, 224, or 256 bits long` | A DSA key. Run `ssh-keygen -t rsa -b 2048 -f ~/.ssh/id_rsa && ssh-copy-id root@localhost` |
| `netsniff-ng: command not found` | Run `sudo apt install -y netsniff-ng` |
| `Compliance check required ... but ebu_server is not configured` | The capture is on and `ebu_server` is missing. Set `ebu_server`, or set `capture_cfg.enable: false` |
| The test does not stop 30 s after `test_time` | An old process. Run `sudo pkill -9 RxTxApp MtlManager ffmpeg gst-launch-1.0` |
| EAL hugepage or VF bind errors | No free hugepages, or the VFs are not bound to `vfio-pci`. Run the setup again |
| `RxTxApp` segfault in `iavf_tm_node_add` | The in-tree `ice` driver is loaded, not the out-of-tree build. Run the setup again |
| `is missing N frame(s) of audio within its first 5 while joining`, and the test passes | No fault. The receiver joins a stream in flight, and the audio check accepts up to 2 lost whole frames in the first 5 |

A segfault at a different location is an MTL or DPDK bug. Get a backtrace (`coredumpctl gdb RxTxApp`) and report it.
