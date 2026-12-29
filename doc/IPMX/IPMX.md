# IPMX Support

This guide describes the IPMX (VSF TR-10) support in the Media Transport Library (MTL):
what it does, what it assumes, how to build and run it, and how to write an application
that sends or receives IPMX streams with the MTL API.

IPMX support is an MVP. It covers IPMX senders and receivers of uncompressed video
(ST 2110-20) and of JPEG XS compressed video (ST 2110-22). It lives on the `ipmx-mvp`
branch. MTL always builds it; a session uses IPMX only when it sets an IPMX session flag
(section 6.1), and a session without one behaves exactly as upstream MTL.

MTL is a software component. It cannot itself be "IPMX Certified": a product built on MTL is
what gets certified. With the restrictions in this guide, the streams MTL sends conform to
the sender requirements of VSF TR-10-1, TR-10-2, TR-10-9, TR-10-11 and TR-10-15 Part 1, as
checked with the VSF TR-10 TP-1 test scripts (sections 13.1 to 13.3, 13.5, 13.6 and 19.3).

## 1. What is supported

### 1.1 Uncompressed video, ST 2110-20

| Item | Supported |
| --- | --- |
| Resolutions and rates | 1920x1080 at 50, 59.94, 60 fps; 3840x2160 at 59.94, 60 fps, progressive |
| Formats on the wire | YUV 4:2:2 10-bit, RGB 4:4:4 8-bit, RGB 4:4:4 10-bit |
| Session types | `st20` (frame level; slice level is not tested) and the `st20p` pipeline |
| Sender Reports | RTCP Sender Report with SDES CNAME and the IPMX Info Block (Media Info Block 0x0001) before every frame, on `udp_port + 1` (TR-10-1 section 8.7, TR-10-2 section 10) |
| SDP | built by the library: `ipmx_st20_tx_get_sdp()` (TR-10-1 section 10, TR-10-2 section 7) |
| Receiver | parses the Sender Reports of each port, `ipmx_st20_rx_get_sr_info()`; optional TR-10-1 section 8.1 CINST / VRX timing check, `ipmx_st20_rx_get_tp_stat()` |
| DSCP | AF42 on the media packets (TR-10-1) |

Other progressive frame rates MTL supports are accepted, but only the rates above were
tested. 2160p needs a 25 GbE or faster port.

### 1.2 JPEG XS, ST 2110-22

| Item | Supported |
| --- | --- |
| Profile | IPMX-JPEG-XS of VSF TR-10-15 Part 1 section 8: High444.12, RGB 4:4:4, codestream packetization (K = 0), sequential transmission (T = 1), constant bit rate (TR-10-11) |
| Formats | RGB 4:4:4 8-bit (`GBRPLANAR8`, the TR-10-15 minimum) and 10-bit (`GBRPLANAR10LE`, an additional bit depth TR-10-15 Part 1 section 8 allows), on TX and RX |
| Resolutions and rates | as for ST 2110-20 |
| Bits per pixel | up to 4 bpp (Sublev3bpp, Sublev4bpp), tested at 3 and 4 bpp |
| Codec | SVT-JPEG-XS through its MTL plugin, see section 3.3 |
| Session types | `st22` (frame level) and the `st22p` pipeline (JPEG XS only) |
| Sender Reports | IPMX Info Block with the Media Info Blocks 0x0003 (TR-10-11 section 12) and 0x0008 (TR-10-15 Part 1 section 9) |
| SDP | `video/jxsv` SDP built by the library: `ipmx_st22_tx_get_sdp()` |
| Codestream check | the TX computes the profile (Ppih) and level (Plev) at create and drops, with a counter, a frame whose codestream header disagrees |

### 1.3 Common

* **ST 2022-7.** Both legs send their own Sender Reports, with the same Info Block. The SDP
  has `a=group:DUP` and one media section per leg. The receiver reads each leg separately.
* **PTP.** The `ts-refclk` of the SDP and the Info Block is
  `ptp=IEEE1588-2008:<grandmaster>:<domain>` while the MTL built-in PTP follows a
  grandmaster, else `localmac=<primary port MAC>`. An application that runs its own PTP
  (linuxptp) sets the string itself, see section 6.6.
* **Without PTP.** This is the default and the mode most of the validation ran in. Without
  `MTL_FLAG_PTP_ENABLE` (RxTxApp without `--ptp`) MTL takes its time from the host system
  clock, and the SDP and the Info Block carry `ts-refclk:localmac=<primary port MAC>`
  (TR-10-1 section 10.4). The streams pass the VSF scripts with the no-PTP stream profile
  (`PTP=false`), TR-10-9 section 11.2 timing included, except the TR-10-1 NTP-rate SHOULD,
  which can fail because the sender clock runs free (section 8). A
  grandmaster on the network is ignored unless PTP is enabled. An MTL receiver takes streams
  from senders with or without PTP; it reads their Sender Reports but does no timing recovery
  from them (TR-10-9 section 11.1), which is left to the application.
* **Bindings.** Python (`pyipmx`) and Rust (`imtl-sys`), see section 6.9.

### 1.4 NICs

| NIC | Port | TX pacing |
| --- | --- | --- |
| Intel E810, E830, E835 | VF (`iavf`), the validated setup (section 7) | NIC rate limit, which `ST21_TX_PACING_WAY_AUTO` selects |
| Intel I226-LM, I226-IT (DPDK `net_igc`), 2.5 GbE | PF only | TSC, or TSN launch time (`ST21_TX_PACING_WAY_TSN`), see [design.md](../design.md) section 4.3.3 |

IPMX JPEG XS reception on the I226 is validated. An Advantech VEGA-6321 (Core 9 270H) with
the CPU isolation of section 5 received 4 x 1080p60 and 1 x 2160p60, RGB 8-bit and 10-bit, at
3 and 4 bpp, without loss and with every Sender Report valid: 30-minute runs of all 8 points,
repeated starts and stops, and one 45-hour run of 2160p60 RGB 10-bit 4 bpp. Sending IPMX from
an I226 is not validated: with TSC pacing, 4 x 1080p60 fails the CMAX limit of TR-10-1
section 8.1. Appendix A has an example of one receiver on three I226 ports. What applies to
it:

* **Bandwidth.** JPEG XS fits a 2.5 GbE link: 4 x 1080p60 or 1 x 2160p60 is about 1.6 Gbps at
  3 bpp and 2.1 Gbps at 4 bpp, packet headers included. Of the ST 2110-20 points of section
  1.1, only 1080p50 YUV 4:2:2 10-bit fits.
* **Queues.** The I226 has 4 TX and 4 RX queues, which IPMX RX sessions fill fast, see section
  6.5.
* **Shared TX queue paces TSC only.** With `--shared_tx_queues` / `MTL_FLAG_SHARED_TX_QUEUE`
  every TX session of the port is paced with TSC. Asking for TSN (or rate-limit) pacing as
  well fails `mtl_init()` with `... pacing asked, but shared tx queue paces tsc only`.
* **RX flow rules** match the UDP port only, not the IP address: give every RX session its own
  UDP port.
* **TSN** sends launch-time packets on TX queue 0 only, so a port carries one TSN video session.
  It needs the built-in PTP (`--ptp` / `MTL_FLAG_PTP_ENABLE`).
* **DPDK igc defect.** After a run with TSN pacing, the DPDK igc PMD leaves the NIC in TSN mode,
  and the next run on that port without TSN pacing stalls in TX until the port is reset. See
  section 9.

## 2. Design choices and assumptions

These choices shape what an application must do. They are deliberate; section 8 lists the
limitations that follow from them.

1. **The library builds the SDP, the application publishes it.** The SDP values come from the
   same state as the Sender Reports, so the two cannot disagree. The library writes no file
   and has no callback: poll `ipmx_*_tx_get_sdp()` and republish when its `o=` session version
   changes.
2. **The application owns the Info Block block version.** TR-10-1 section 8.7 ties the version
   to the Info Block content. MTL keeps no state across sessions: when an application
   re-creates a session with parameters that change the Info Block, it sets the version of
   the new session to the old one + 1, wrapping at 255, before the first frame. The library
   bumps the version itself only when the `ts-refclk` changes.
3. **Non-baseband sender.** MTL senders are not based on a baseband signal: `htotal` is the
   width, `vtotal` the height and `measuredpixclk` width x height x rate. Colorimetry BT709,
   TCS SDR, range NARROW and pixel aspect ratio 1:1 are fixed.
4. **Media clock `direct=0`.** RTP timestamps follow the PTP (TAI) time the library runs on.
   With `ST20_TX_FLAG_USER_TIMESTAMP` the application must pass timestamps on that time base.
5. **Rate-limit (RL) pacing.** The IPMX timing (TR-10-9 section 11.2, TR-10-1 section 8.1) was
   met and validated with the NIC rate-limit pacing of E810 / E830 NICs, which
   `ST21_TX_PACING_WAY_AUTO` selects there. TSC pacing is not validated for IPMX. The I226
   has no rate limiter: it paces with TSC or TSN, neither validated for IPMX yet (section 1.4).
   `ST21_PACING_LINEAR` is rejected with IPMX.
6. **JPEG XS needs isolated MTL CPUs.** The SVT-JPEG-XS encoder and decoder threads float over
   every CPU of the process. When they run on a CPU of an MTL scheduler they delay the TX by
   milliseconds, which breaks TR-10-9 section 11.2, and on a receiver they make the NIC drop
   packets. Keep the MTL lcores free of other threads, see section 5.
7. **JPEG XS encoder settings are per process.** The SVT-JPEG-XS plugin reads one config file
   per process (section 3.3), so one process sends either 1080p or 2160p IPMX JPEG XS streams,
   at one bpp.
8. **IPMX receivers accept fewer plain ST 2110 senders.** An IPMX receiver rejects odd UDP ports
   and ST 2110 RTCP retransmission; a stream without Sender Reports is still received.

## 3. Get the code and build

### 3.1 Repositories

| Component | Repository | Branch or commit |
| --- | --- | --- |
| MTL with IPMX | <https://github.com/OpenVisualCloud/Media-Transport-Library> | branch `ipmx-mvp` |
| SVT-JPEG-XS and its MTL plugin (JPEG XS only) | <https://github.com/OpenVisualCloud/SVT-JPEG-XS> | branch `main`, its current HEAD |
| VSF IPMX test scripts (validation only) | <https://github.com/alabou/nmos-testing> | branch `testing-IPMX` |

The SVT-JPEG-XS release v0.10.0 is not enough: the IPMX plugin config files, the encoder
`bpp` key (commit `6ca4f0d`) and the `GBRPLANAR8` format (commit `93f1f20`) came after it.
Use the current HEAD of `main`, last tested with commit `ee54e70` (2026-12-09). Against
`2dc3564` (2026-11-09), with which the results of section 7.2 were taken, `6fbf74f`
(2026-12-02) encodes about 1.5 x and decodes about 1.4 x faster (4 x 1080p60 and
1 x 2160p60, RGB 8/10-bit, 3 and 4 bpp, on AVX-512 and AVX2 hosts); the IPMX streams are the
same, and every IPMX check passes with both.

```bash
git clone -b ipmx-mvp https://github.com/OpenVisualCloud/Media-Transport-Library.git
git clone https://github.com/OpenVisualCloud/SVT-JPEG-XS.git
```

### 3.2 MTL

Prepare the host and build DPDK as [build.md](../getting_started/build.md) describes (DPDK and ICE driver
versions in `versions.env`). Then build MTL:

```bash
cd Media-Transport-Library
./build.sh
```

`./build.sh` installs `libmtl` with `include/mtl/ipmx/ipmx_api.h`, then builds RxTxApp with
its IPMX support.

### 3.3 SVT-JPEG-XS and the MTL plugin (JPEG XS only)

Build MTL first: the plugin offers `GBRPLANAR8`, the 8-bit IPMX JPEG XS input format, only
when it is built against an MTL that has `ST_FRAME_FMT_GBRPLANAR8`, which is on the `ipmx-mvp`
branch. It always offers `GBRPLANAR10LE`, the 10-bit one. The same IPMX config files serve
both bit depths: the encoder writes the component bit depth of its input.

```bash
cd SVT-JPEG-XS/Build/linux
./build.sh install
cd ../../mtl-plugin
./build.sh                     # release build, installs with sudo ninja install
```

The plugin build finds MTL (26.09 or newer) and SVT-JPEG-XS (0.10 or newer) through
pkg-config, not through a source directory. Both install to `/usr/local` by default, which
pkg-config searches. If either is installed to another prefix (`MTL_INSTALL_PREFIX`, or
`./build.sh --prefix` of SVT-JPEG-XS), add its pkg-config directory first, and check that the
build sees that MTL:

```bash
export PKG_CONFIG_PATH=<mtl prefix>/lib/x86_64-linux-gnu/pkgconfig:<svt prefix>/lib/pkgconfig:$PKG_CONFIG_PATH
pkg-config --modversion mtl
```

Enable the plugin in the MTL plugin registry (`kahawai.json`) and point MTL at it with
`KAHAWAI_CFG_PATH`:

```json
{
  "plugins": [
    {
      "enabled": 1,
      "name": "st22_svt_jpeg_xs",
      "path": "/usr/local/lib/x86_64-linux-gnu/libst_plugin_st22_svt_jpeg_xs.so"
    }
  ]
}
```

The plugin makes IPMX codestreams only with one of its IPMX config files, named by
`SVT_JXS_MTL_PLUGIN_CONFIG`. Without one it uses its default settings, which do not meet
VSF TR-08 (Main profiles, Rl = 1, deadzone quantizer in SPEED mode).

| File | Streams | `stream_level` |
| --- | --- | --- |
| `mtl-plugin/ipmx_1080p.json` | 1920x1080 up to 60 fps, up to 3 bpp | `0x1004`: 2k-1, Sublev3bpp |
| `mtl-plugin/ipmx_2160p.json` | 3840x2160 up to 60 fps, up to 3 bpp | `0x2404`: 4k-2, Sublev3bpp |

For 4 bpp, the rate of the TR-08 Appendix B RGB interoperability points, copy the file and set
the Sublev4bpp level and the rate: `"stream_level": "0x1006", "bpp": 4` (1080p) or
`"stream_level": "0x2406", "bpp": 4` (2160p). The plugin README (`mtl-plugin/README.md`,
section 3.1) has the details.

```bash
export KAHAWAI_CFG_PATH=/path/to/kahawai.json
export SVT_JXS_MTL_PLUGIN_CONFIG=/path/to/SVT-JPEG-XS/mtl-plugin/ipmx_1080p.json
```

### 3.4 Python and Rust bindings

`./script/mtl_build_python.sh` builds `pymtl` and the `pyipmx` module of `python/swig/ipmx`.
Rust: `imtl-sys` as a path dependency. See
[python/README.md](../../python/README.md) section 4 and [rust/README.md](../../rust/README.md).

## 4. Run the samples with RxTxApp

Set up the host as for any MTL application ([run.md](../getting_started/run.md)): hugepages, VFs bound to
`vfio-pci`, MtlManager. An I226 has no VFs: bind the PF itself to `vfio-pci`, as the I226
runtime flow in [i226.md](../getting_started/i226.md) section 3 describes. For JPEG XS also isolate the MTL lcores
(section 5).

`tests/tools/RxTxApp/script/ipmx_json/` has two configs that send one stream to a receiver in
the same process: `st20p_rgb8_1080p59.json` and `st22p_rgb8_1080p59.json`. Edit the interface
names and addresses, and give an input file of raw frames in the `input_format` of the config.
The IPMX keys are `"ipmx": true` on a TX or RX `st20p` / `st22p` session and, on TX,
`"ipmx_block_version"` (0 to 255); see [configuration_guide.md](../getting_started/configuration_guide.md).

```bash
# ST 2110-20, RGB 8-bit 1080p59.94
./tests/tools/RxTxApp/build/RxTxApp \
  --config_file tests/tools/RxTxApp/script/ipmx_json/st20p_rgb8_1080p59.json \
  --ipmx_sdp_dir /tmp/ipmx_sdp --test_time 30

# JPEG XS, 3 bpp, with the MTL lcores on isolated CPUs
KAHAWAI_CFG_PATH=/path/to/kahawai.json \
SVT_JXS_MTL_PLUGIN_CONFIG=/path/to/SVT-JPEG-XS/mtl-plugin/ipmx_1080p.json \
./tests/tools/RxTxApp/build/RxTxApp \
  --config_file tests/tools/RxTxApp/script/ipmx_json/st22p_rgb8_1080p59.json \
  --ipmx_sdp_dir /tmp/ipmx_sdp --lcores 2,3,4,5 --test_time 30
```

* Each IPMX TX session writes its SDP to `<ipmx_sdp_dir>/<session name>.sdp` (for example
  `app_tx_st20p_0.sdp`) and rewrites it when the content changes. Give that file to the
  receiver or to the validation scripts.
* Each IPMX RX session prints one line per port at the end, for example:

  ```text
  app_ipmx_rx_st20p_result(0), ipmx sr port 0, received 1859 malformed 0 info_malformed 0 no_info_block 0 version_changes 0, version 0, ts_refclk localmac=12-75-F8-07-CC-DC, cname 192.168.0.8, OK
  ```

  `OK` means Sender Reports arrived, all with a valid IPMX Info Block.
* `--ptp` turns on the built-in PTP, so `ts-refclk` carries the grandmaster.
  `--ipmx_ts_refclk <str>` sets the `ts-refclk` of every TX session, for a host that runs
  linuxptp; the SDP file is written once the Sender Reports carry it.
* `--rx_timing_parser` adds the CINST / VRX line of the RX. With the software RX timestamps of
  RxTxApp it is not a verdict.
* On an I226, add `--shared_tx_queues --shared_rx_queues` for 4 streams (section 6.5), and
  `--pacing_way tsn --ptp`, without `--shared_tx_queues`, for TSN pacing of a single stream
  (section 1.4).

## 5. CPU isolation for JPEG XS

### 5.1 Why

The SVT-JPEG-XS plugin starts its encoder or decoder worker threads inside the application
process, and they float over every CPU the process may use. When one of them runs on the CPU
of an MTL scheduler (`mtl_sch_*`), that scheduler stops for up to milliseconds:

* a sender sends late or in bursts, which breaks TR-10-9 section 11.2 and the CMAX limit of
  TR-10-1 section 8.1;
* a receiver stops polling the NIC, the RX ring overflows and packets are lost. On an I226
  receiver (Advantech VEGA-6321, Core 9 270H) this happened in 2 of 30 starts of 1 x 2160p60
  RGB 10-bit 4 bpp, 11 to 14 packets in the first seconds; with the setup of this section, in
  0 of 30 starts, and none in 30-minute runs of all 8 points of 4 x 1080p60 and 1 x 2160p60,
  RGB 8/10-bit, 3 and 4 bpp.

A plain `taskset` does not help: `mtl_init()` binds the process to the CPUs of its NUMA node,
which undoes it. The kernel-level isolation of [isolation.md](../performance/isolation.md) (`isolcpus`, or one
cpuset for the whole process) does not help either: the SVT threads then share the isolated
CPUs with MTL. What is needed is a split inside the process: the MTL polling threads on their
own CPUs, every other thread on the other CPUs. With cgroup v2 this takes two nested cgroups
and a small launcher, below. It needs no reboot and no change to the application.

### 5.2 CPU layout

Choose, on the NUMA node of the NIC:

* **MTL CPUs:** CPU 0 for the EAL main lcore, plus the CPUs given to `--lcores` (or
  `mtl_init_params.lcores`). MTL runs its schedulers (`mtl_sch_*`) and DPDK workers
  (`dpdk-worker*`) there.
* **Free CPUs:** the SMT siblings of the MTL lcores. Leave them unused, so nothing shares a
  physical core with a scheduler.
* **Application CPUs:** all others. The SVT threads, the pipeline threads, `mtl_admin`,
  `mtl_stat` and the application's own threads run there. Give them enough CPUs for the codec:
  4 x 1080p60 or 1 x 2160p60 needs about 3 to 4 cores for decoding on a Core 9 270H (AVX2)
  and about 2 to 3.5 cores for encoding on a Xeon 6767P (AVX-512) with SVT-JPEG-XS `6fbf74f`.

`lscpu -e` and `/sys/devices/system/cpu/cpu<N>/topology/thread_siblings_list` give the
siblings, `/sys/bus/pci/devices/<bdf>/numa_node` the node of the NIC.

Example, receiver of 4 x 1080p60 or 1 x 2160p60 on an Advantech VEGA-6321 (Core 9 270H: 6
P-cores with SMT, CPUs 0 to 11, sibling pairs 0/1, 2/3, ...; 8 E-cores, CPUs 12 to 19; one NUMA
node), RxTxApp `--lcores 4,6`:

| CPUs | Used for |
| --- | --- |
| 0 | EAL main lcore |
| 1, 5, 7 | free: SMT siblings of the MTL CPUs |
| 4 | MTL scheduler `mtl_sch_0`, polls the NIC |
| 6 | DPDK worker |
| 2, 3, 8 to 19 | application threads (SVT decoder, pipeline, `mtl_admin`, `mtl_stat`) |

Example, sender of the same streams on a 2-socket Xeon 6767P with the I226 on NUMA node 1
(CPUs 64 to 127 and 192 to 255, siblings 64/192, 65/193, ...), `--lcores 64-68`: MTL CPUs
0 and 64 to 68, free 192 to 196, application CPUs 72 to 127 and 200 to 255.

### 5.3 Create the cgroups

Run as root, once per boot (cgroups do not survive a reboot). Set the three variables to the
layout of section 5.2; the values are those of the receiver example.

```bash
#!/bin/bash
# ipmx_cpuset.sh setup|teardown: cgroup v2 cpusets for an MTL JPEG XS process.
#   /sys/fs/cgroup/ipmx      the whole process: MTL CPUs + application CPUs
#   /sys/fs/cgroup/ipmx/app  threaded child: every thread except the MTL polling threads
MTL_CPUS=0,4,6     # EAL main lcore + --lcores
APP_CPUS=2,3,8-19  # application CPUs (not the SMT siblings of MTL_CPUS)
MEMS=0             # NUMA node of the NIC
G=/sys/fs/cgroup/ipmx
case $1 in
setup)
 grep -qw cpuset /sys/fs/cgroup/cgroup.subtree_control ||
  echo +cpuset > /sys/fs/cgroup/cgroup.subtree_control
 mkdir -p $G
 echo "$MTL_CPUS,$APP_CPUS" > $G/cpuset.cpus
 echo $MEMS > $G/cpuset.mems
 mkdir -p $G/app
 echo threaded > $G/app/cgroup.type
 grep -qw cpuset $G/cgroup.subtree_control || echo +cpuset > $G/cgroup.subtree_control
 echo $APP_CPUS > $G/app/cpuset.cpus
 echo $MEMS > $G/app/cpuset.mems
 echo "ipmx $(cat $G/cpuset.cpus.effective), app $(cat $G/app/cpuset.cpus.effective)"
 ;;
teardown)
 rmdir $G/app $G
 ;;
*)
 echo "usage: $0 setup|teardown"
 exit 1
 ;;
esac
```

`cpuset.mems` of a NIC on node 1 of a 2-node host: `0-1` for `ipmx` (MTL allocates on node 1,
but the main thread may start on node 0) and `1` for `ipmx/app`.

### 5.4 Start the application

The launcher puts the process into `ipmx`. As soon as MTL is up (its `mtl_admin` thread
exists) it keeps moving every thread whose name is not `mtl_sch_*` or `dpdk-worker*` into
`ipmx/app`. The SVT threads are created later by threads that are already in `ipmx/app`, so
they start there and never run on an MTL CPU.

```bash
#!/bin/bash
# ipmx_run.sh <app> [args]: run an MTL app (as root) in /sys/fs/cgroup/ipmx and move every
# thread that is not an MTL scheduler or a DPDK worker into ipmx/app.
G=/sys/fs/cgroup/ipmx
echo $$ > $G/cgroup.procs || exit 1
me=$$
(
 echo $BASHPID > $G/app/cgroup.threads
 while kill -0 $me 2> /dev/null; do
  if [ -n "$(grep -l '^mtl_admin$' /proc/$me/task/*/comm 2> /dev/null)" ]; then
   for t in /proc/$me/task/*; do
    c=$(cat $t/comm 2> /dev/null) || continue
    case $c in
    dpdk-worker* | mtl_sch_*) ;;
    *) echo ${t##*/} > $G/app/cgroup.threads 2> /dev/null ;;
    esac
   done
   sleep 0.05
  else
   sleep 0.002
  fi
 done
) &
disown
exec "$@"
```

```bash
sudo ./ipmx_cpuset.sh setup
sudo KAHAWAI_CFG_PATH=/path/to/kahawai.json \
  SVT_JXS_MTL_PLUGIN_CONFIG=/path/to/SVT-JPEG-XS/mtl-plugin/ipmx_1080p.json \
  ./ipmx_run.sh ./tests/tools/RxTxApp/build/RxTxApp --config_file rx.json --lcores 4,6 \
  --shared_tx_queues --shared_rx_queues
```

(`--shared_*` only for 4 streams on an I226, section 6.5.) An application can do the same
split itself instead of the launcher: set the CPU affinity of its codec and other threads
to the application CPUs (`pthread_setaffinity_np()`), leaving the MTL CPUs to MTL.

### 5.5 Check it

On the running process, every thread with the cgroup it is in and the CPU it last ran on:

```bash
p=$(pgrep -x RxTxApp_main)   # the main thread name of RxTxApp; use your app's name
for t in /proc/$p/task/*; do
 printf "%-16s %-12s cpu %s\n" "$(cat $t/comm)" "$(cut -d: -f3 $t/cgroup)" "$(awk '{print $39}' $t/stat)"
done | sort | uniq -c
```

Expected: `mtl_sch_*` and `dpdk-worker*` in `/ipmx` on the MTL CPUs; every other thread in
`/ipmx/app` on the application CPUs. Each scheduler CPU shows close to 100 % in `top`, the
free SMT siblings close to 0 %.

### 5.6 Limits

* Kernel interrupts and the timer tick can still run on the MTL CPUs. In the tests above they
  caused no loss; for more margin add `nohz_full` and IRQ affinity as in
  [isolation.md](../performance/isolation.md) section 1.
* Other processes can still run on the MTL CPUs. On a busy host, also confine them, see
  [isolation.md](../performance/isolation.md) section 2.3.
* The cgroups and the launcher are not part of MTL.

## 6. Writing an IPMX application

Include the IPMX header next to the MTL headers and link `libmtl` as usual:

```c
#include <mtl/mtl_api.h>
#include <mtl/st_pipeline_api.h>
#include <mtl/ipmx/ipmx_api.h>
```

### 6.1 Session flags

| Session | TX flag | RX flag |
| --- | --- | --- |
| `st20` | `ST20_TX_FLAG_IPMX` | `ST20_RX_FLAG_IPMX` |
| `st20p` | `ST20P_TX_FLAG_IPMX` | `ST20P_RX_FLAG_IPMX` |
| `st22` | `ST22_TX_FLAG_IPMX` | `ST22_RX_FLAG_IPMX` |
| `st22p` | `ST22P_TX_FLAG_IPMX` | `ST22P_RX_FLAG_IPMX` |

A create with the flag returns NULL, and logs the reason, when the ops break an IPMX rule:

* an odd UDP port, or one of 1024 or less (the Sender Reports use `udp_port + 1`); the same
  check runs on `*_update_destination()` and `*_update_source()`;
* `ST21_PACING_LINEAR`, RTP level sessions, interlaced video;
* the ST 2110 RTCP retransmission flags (`ST20_TX_FLAG_ENABLE_RTCP` and the like);
* ST 2110-20: the `ST20_FMT_V210` and `ST20_FMT_YUV_422_PLANAR10LE` formats;
* ST 2110-22: `ST22_TX_FLAG_DISABLE_BOXES` / `ST22_RX_FLAG_DISABLE_BOXES`, slice packing;
  `st22` TX also needs `fmt` `ST20_FMT_RGB_8BIT` or `ST20_FMT_RGB_10BIT`, the bit depth of
  its codestreams (the default 0 is refused); `st22p` TX needs `ST22_CODEC_JPEGXS`,
  `GBRPLANAR8` or `GBRPLANAR10LE` input, and sets that `fmt` itself; both need a codestream
  size of at most 4 bpp.

### 6.2 Sending ST 2110-20

The program below is a complete IPMX sender: one `st20p` session of RGB 8-bit 1080p59.94 on
one port. It is built like any MTL application; the IPMX parts are the session flag, the
block version and the SDP. Copy it as the start of an application and replace the marked
parts: the port, the addresses, the frame source and `publish_sdp()`.

```bash
gcc -o ipmx_tx_st20p ipmx_tx_st20p.c $(pkg-config --cflags --libs mtl) -lpthread
sudo ./ipmx_tx_st20p
```

```c
/* IPMX ST 2110-20 sender: one st20p session, RGB 8-bit 1080p59.94, on one port. */
#include <arpa/inet.h>
#include <errno.h>
#include <mtl/ipmx/ipmx_api.h>
#include <mtl/mtl_api.h>
#include <mtl/st_pipeline_api.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static volatile bool g_stop;

static void on_signal(int sig) {
  (void)sig;
  g_stop = true;
}

struct tx_ctx {
  st20p_tx_handle tx;
  volatile bool stop;
  uint64_t frames;
};

/* Replace with your source. Here: a moving gray ramp in packed RGB8. */
static void fill_frame(struct st_frame* frame, uint64_t idx) {
  for (uint32_t y = 0; y < frame->height; y++) {
    uint8_t* line = (uint8_t*)frame->addr[0] + y * frame->linesize[0];
    for (uint32_t x = 0; x < frame->width; x++) {
      uint8_t v = (uint8_t)(x + idx);
      line[3 * x] = v;     /* R */
      line[3 * x + 1] = v; /* G */
      line[3 * x + 2] = v; /* B */
    }
  }
}

static void* tx_frame_thread(void* arg) {
  struct tx_ctx* c = arg;

  while (!c->stop) {
    /* blocks until a frame buffer is free (ST20P_TX_FLAG_BLOCK_GET) */
    struct st_frame* frame = st20p_tx_get_frame(c->tx);
    if (!frame) continue; /* timeout, or woken up by st20p_tx_wake_block() */
    fill_frame(frame, c->frames);
    st20p_tx_put_frame(c->tx, frame); /* the library paces it and sends its SR */
    c->frames++;
  }
  return NULL;
}

/* Stand-in for your management interface (e.g. NMOS IS-05): write the SDP atomically. */
static int publish_sdp(const char* path, const char* sdp) {
  char tmp[256];
  snprintf(tmp, sizeof(tmp), "%s.tmp", path);
  FILE* f = fopen(tmp, "w");
  if (!f) return -errno;
  fputs(sdp, f);
  fclose(f);
  return rename(tmp, path) ? -errno : 0;
}

int main(void) {
  /* 1. MTL instance: one port, DPDK PMD, static IP */
  struct mtl_init_params p;
  memset(&p, 0, sizeof(p));
  p.num_ports = 1;
  snprintf(p.port[MTL_PORT_P], MTL_PORT_MAX_LEN, "%s", "0000:af:01.0");
  p.pmd[MTL_PORT_P] = mtl_pmd_by_port_name(p.port[MTL_PORT_P]);
  inet_pton(AF_INET, "192.168.17.101", p.sip_addr[MTL_PORT_P]);
  p.tx_queues_cnt[MTL_PORT_P] = st_tx_sessions_queue_cnt(1, 0, 0);
  p.rx_queues_cnt[MTL_PORT_P] = 0;
  p.flags = MTL_FLAG_DEV_AUTO_START_STOP; /* | MTL_FLAG_PTP_ENABLE for the built-in PTP */
  p.log_level = MTL_LOG_LEVEL_INFO;
  p.lcores = "4,5"; /* optional: the MTL scheduler CPUs */

  mtl_handle mtl = mtl_init(&p);
  if (!mtl) {
    fprintf(stderr, "mtl_init fail\n");
    return -EIO;
  }

  /* 2. The IPMX session: as any st20p session, plus the flag */
  struct st20p_tx_ops ops;
  memset(&ops, 0, sizeof(ops));
  ops.name = "ipmx_tx_0";
  ops.port.num_port = 1;
  snprintf(ops.port.port[MTL_SESSION_PORT_P], MTL_PORT_MAX_LEN, "%s", p.port[MTL_PORT_P]);
  inet_pton(AF_INET, "239.168.85.20", ops.port.dip_addr[MTL_SESSION_PORT_P]);
  ops.port.udp_port[MTL_SESSION_PORT_P] = 20000; /* even and > 1024, SRs on 20001 */
  ops.port.payload_type = 112;
  ops.width = 1920;
  ops.height = 1080;
  ops.fps = ST_FPS_P59_94;
  ops.input_fmt = ST_FRAME_FMT_RGB8;     /* what the application writes */
  ops.transport_fmt = ST20_FMT_RGB_8BIT; /* what goes on the wire */
  ops.device = ST_PLUGIN_DEVICE_AUTO;
  ops.framebuff_cnt = 3;
  ops.flags = ST20P_TX_FLAG_BLOCK_GET | ST20P_TX_FLAG_IPMX;

  st20p_tx_handle tx = st20p_tx_create(mtl, &ops);
  if (!tx) {
    fprintf(stderr, "st20p_tx_create fail, the log names the IPMX rule\n");
    mtl_uninit(mtl);
    return -EIO;
  }

  /* 3. Block version: 0 for a new stream; old version + 1 for a re-created stream with
   * changed parameters (section 6.8). Set it before the first frame. */
  ipmx_st20p_tx_set_block_version(tx, 0);

  /* 4. Frames from their own thread */
  struct tx_ctx ctx = {.tx = tx};
  pthread_t thread;
  if (pthread_create(&thread, NULL, tx_frame_thread, &ctx)) {
    st20p_tx_free(tx);
    mtl_uninit(mtl);
    return -EIO;
  }

  /* 5. Control loop: keep the published SDP equal to the stream (section 6.3) */
  signal(SIGINT, on_signal);
  signal(SIGTERM, on_signal);
  static char sdp[IPMX_SDP_MAX], published[IPMX_SDP_MAX];
  while (!g_stop) {
    int len = ipmx_st20p_tx_get_sdp(tx, sdp, sizeof(sdp));
    if (len > 0 && strcmp(sdp, published)) {
      if (publish_sdp("/tmp/ipmx_tx_0.sdp", sdp) == 0) {
        memcpy(published, sdp, (size_t)len + 1);
        printf("SDP published:\n%s\n", sdp);
      }
    } else if (len < 0 && len != -EBUSY) {
      fprintf(stderr, "ipmx_st20p_tx_get_sdp fail %d\n", len);
    }
    sleep(1);
  }

  /* 6. Stop: the frame thread first, then the session, then MTL */
  ctx.stop = true;
  st20p_tx_wake_block(tx);
  pthread_join(thread, NULL);
  printf("frames sent %llu\n", (unsigned long long)ctx.frames);
  st20p_tx_free(tx);
  mtl_uninit(mtl);
  return 0;
}
```

The steps of `main()`:

1. **MTL instance.** As for any MTL application: the port (a VF, or an I226 PF), its IP, one
   TX queue per TX session, and `MTL_FLAG_DEV_AUTO_START_STOP` so the port starts with the
   first session. Without `MTL_FLAG_PTP_ENABLE` MTL runs on the host clock and the
   `ts-refclk` is `localmac` (section 1.3). For several sessions on a port with few queues,
   such as an I226, see section 6.5.
2. **Session.** The ops of a plain `st20p` session plus `ST20P_TX_FLAG_IPMX`. The UDP port
   must be even and above 1024: the Sender Reports go to `udp_port + 1`. A create that breaks
   an IPMX rule (section 6.1) returns NULL, and the log says which rule.
3. **Block version.** 0 for a new stream. A stream re-created with other parameters takes the
   old version + 1 (section 6.8), set before the first frame.
4. **Frames.** The usual `st20p_tx_get_frame()` / `st20p_tx_put_frame()` loop, on its own
   thread. The library builds and sends the Sender Report of each frame itself; nothing else
   is needed per frame.
5. **SDP.** The control loop reads the SDP once a second and republishes it when it changes
   (section 6.3). `publish_sdp()` writes a file; an application hands the SDP to its
   management interface instead, for example NMOS IS-05.
6. **Stop.** Stop the frame thread first (`st20p_tx_wake_block()` releases a blocked
   `st20p_tx_get_frame()`), then free the session, then call `mtl_uninit()`.

### 6.3 Keeping the SDP current

The SDP can change while the session runs: the `ts-refclk` follows the built-in PTP, and a
block version or destination update changes it too. There is no callback. From a control
thread, read the SDP once a second or so and republish it when it changes, as step 5 of the
program of section 6.2 does. That program compares the SDP text. Comparing the `o=` session
version works as well: it goes up by 1 whenever a call finds the content changed. TR-10 TP-1
sections 13.2 and 13.3 compare the published SDP with the Sender Reports, so a stale SDP
fails them.

### 6.4 Sending JPEG XS

A JPEG XS sender is the program of section 6.2 with the `st22p` calls: `st22p_tx_create()`,
`st22p_tx_get_frame()`, `st22p_tx_put_frame()`, `st22p_tx_wake_block()`, `st22p_tx_free()`,
`ipmx_st22p_tx_set_block_version()` and `ipmx_st22p_tx_get_sdp()` (a `video/jxsv` SDP). The
session ops:

```c
struct st22p_tx_ops ops;
memset(&ops, 0, sizeof(ops));
ops.name = "ipmx_jxs_tx_0";
ops.port.num_port = 1;
snprintf(ops.port.port[MTL_SESSION_PORT_P], MTL_PORT_MAX_LEN, "%s", p.port[MTL_PORT_P]);
inet_pton(AF_INET, "239.168.85.22", ops.port.dip_addr[MTL_SESSION_PORT_P]);
ops.port.udp_port[MTL_SESSION_PORT_P] = 50000; /* even and > 1024, SRs on 50001 */
ops.port.payload_type = 114;
ops.width = 1920;
ops.height = 1080;
ops.fps = ST_FPS_P59_94;
ops.input_fmt = ST_FRAME_FMT_GBRPLANAR10LE; /* or GBRPLANAR8 for RGB 8-bit */
ops.pack_type = ST22_PACK_CODESTREAM;       /* IPMX: codestream mode, K = 0 */
ops.codec = ST22_CODEC_JPEGXS;
ops.device = ST_PLUGIN_DEVICE_AUTO;
ops.quality = ST22_QUALITY_MODE_QUALITY;
ops.codestream_size = (size_t)ops.width * ops.height * 3 / 8; /* 3 bpp, at most 4 */
ops.framebuff_cnt = 3;
ops.flags = ST22P_TX_FLAG_BLOCK_GET | ST22P_TX_FLAG_IPMX;
```

The codec settings come from the plugin config file of the process, the rate from the
codestream size: `width x height x bpp / 8` bytes per frame. Run it with the plugin registry
and the IPMX config file of the resolution (section 3.3), and with the MTL lcores isolated
(section 5):

```bash
sudo KAHAWAI_CFG_PATH=/path/to/kahawai.json \
  SVT_JXS_MTL_PLUGIN_CONFIG=/path/to/SVT-JPEG-XS/mtl-plugin/ipmx_1080p.json \
  ./ipmx_tx_st22p
```

The input is planar. `GBRPLANAR10LE` has three planes, G, B and R, one `uint16_t` per sample
with the value in the low 10 bits; `GBRPLANAR8` has the same planes with one byte per sample.
Each plane starts at `frame->addr[plane]`, and its lines are `frame->linesize[plane]` bytes
apart:

```c
/* Replace with your source. Here: a moving ramp in GBRPLANAR10LE: three planes, G, B and
 * R, each sample a little-endian uint16_t with the value in the low 10 bits. */
static void fill_frame(struct st_frame* frame, uint64_t idx) {
  for (uint8_t plane = 0; plane < 3; plane++) {
    for (uint32_t y = 0; y < frame->height; y++) {
      uint16_t* line =
          (uint16_t*)((uint8_t*)frame->addr[plane] + y * frame->linesize[plane]);
      for (uint32_t x = 0; x < frame->width; x++) line[x] = (uint16_t)((x + idx) & 0x3ff);
    }
  }
}
```

Frames in packed `RGB8` convert to `GBRPLANAR8` with `st_frame_convert()`; the st22 pipeline
does not convert. The receiver can decode into `GBRPLANAR8` or `GBRPLANAR10LE` (or
`YUV444PLANAR*`, which then holds the planes R, G, B).

With `GBRPLANAR10LE` the stream is RGB 4:4:4 10-bit: the Sender Report, the `jpvi` box and the
SDP (`depth=10`) say 10, and the codestream must carry B = 10. The frame-level `st22` session
takes the same from `ops.fmt = ST20_FMT_RGB_10BIT` (`ST20_FMT_RGB_8BIT` for 8-bit); a frame
whose JPEG XS header has the other bit depth is not sent and is counted.

### 6.5 Receiving

The program below is a complete IPMX receiver: one `st22p` session of RGB 10-bit 1080p59.94
JPEG XS, which decodes the stream and reads its Sender Reports. Build and run it as the
JPEG XS sender of section 6.4; it needs `KAHAWAI_CFG_PATH`, but not
`SVT_JXS_MTL_PLUGIN_CONFIG`.

```c
/* IPMX JPEG XS receiver: one st22p session, RGB 10-bit 1080p59.94, on one port. */
#include <arpa/inet.h>
#include <errno.h>
#include <mtl/ipmx/ipmx_api.h>
#include <mtl/mtl_api.h>
#include <mtl/st_pipeline_api.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static volatile bool g_stop;

static void on_signal(int sig) {
  (void)sig;
  g_stop = true;
}

struct rx_ctx {
  st22p_rx_handle rx;
  volatile bool stop;
  uint64_t frames;
  uint64_t frames_incomplete;
};

static void* rx_frame_thread(void* arg) {
  struct rx_ctx* c = arg;

  while (!c->stop) {
    /* blocks until a decoded frame is ready (ST22P_RX_FLAG_BLOCK_GET) */
    struct st_frame* frame = st22p_rx_get_frame(c->rx);
    if (!frame) continue; /* timeout, or woken up by st22p_rx_wake_block() */
    if (st_is_frame_complete(frame->status)) {
      /* frame->addr[0..2]: the G, B and R planes, frame->linesize[] bytes per line;
       * hand them to your display, encoder or file writer here */
      c->frames++;
    } else {
      c->frames_incomplete++;
    }
    st22p_rx_put_frame(c->rx, frame); /* return the buffer to the library */
  }
  return NULL;
}

/* Read the Sender Reports of one port; print the Info Block when it is new or changed. */
static void check_sr(st22p_rx_handle rx, uint64_t* last_changes, bool* seen) {
  struct ipmx_rx_sr_info sr;
  int ret = ipmx_st22p_rx_get_sr_info(rx, MTL_SESSION_PORT_P, &sr, sizeof(sr));
  if (ret == -EBUSY) {
    printf("no Sender Report yet\n");
    return;
  }
  if (ret < 0) {
    fprintf(stderr, "ipmx_st22p_rx_get_sr_info fail %d\n", ret);
    return;
  }
  if (sr.malformed || sr.info_malformed || sr.no_info_block)
    printf("SR received %llu malformed %llu info_malformed %llu no_info_block %llu\n",
           (unsigned long long)sr.received, (unsigned long long)sr.malformed,
           (unsigned long long)sr.info_malformed, (unsigned long long)sr.no_info_block);
  if (!sr.has_video_mib) return; /* a plain ST 2110 sender, or a broken Info Block */
  if (*seen && sr.version_changes == *last_changes) return;

  *seen = true;
  *last_changes = sr.version_changes;
  const struct ipmx_video_info* in = &sr.video;
  /* the strings are zero padded, not always NUL terminated: bound them */
  printf("Info Block version %u: %ux%u %u/%u fps, %.*s %u-bit, %.*s\n", sr.stream.version,
         in->width, in->height, in->rate_num, in->rate_den,
         (int)strnlen(in->sampling, sizeof(in->sampling)), in->sampling, in->depth,
         (int)strnlen(in->colorimetry, sizeof(in->colorimetry)), in->colorimetry);
  printf("  ts-refclk %.*s, cname %s\n",
         (int)strnlen(sr.stream.ts_refclk, sizeof(sr.stream.ts_refclk)), sr.stream.ts_refclk, sr.cname);
  if (sr.has_jxs_mib)
    printf("  JPEG XS Ppih 0x%04x Plev 0x%04x, %s packetization, %s order\n", sr.jxs.ppih,
           sr.jxs.plev, sr.jxs.packetmode ? "slice" : "codestream",
           sr.jxs.transmode ? "sequential" : "out-of-order");
}

int main(void) {
  /* 1. MTL instance: one port, one IPMX RX session = 2 RX queues (media + SRs) */
  struct mtl_init_params p;
  memset(&p, 0, sizeof(p));
  p.num_ports = 1;
  snprintf(p.port[MTL_PORT_P], MTL_PORT_MAX_LEN, "%s", "0000:af:01.1");
  p.pmd[MTL_PORT_P] = mtl_pmd_by_port_name(p.port[MTL_PORT_P]);
  inet_pton(AF_INET, "192.168.17.102", p.sip_addr[MTL_PORT_P]);
  p.tx_queues_cnt[MTL_PORT_P] = 0;
  p.rx_queues_cnt[MTL_PORT_P] = 2 * st_rx_sessions_queue_cnt(1, 0, 0);
  p.flags = MTL_FLAG_DEV_AUTO_START_STOP; /* I226, several sessions: see section 6.5 */
  p.log_level = MTL_LOG_LEVEL_INFO;
  p.lcores = "4,6"; /* isolate them for JPEG XS, section 5 */

  mtl_handle mtl = mtl_init(&p);
  if (!mtl) {
    fprintf(stderr, "mtl_init fail\n");
    return -EIO;
  }

  /* 2. The IPMX session: values from the SDP of the sender */
  struct st22p_rx_ops ops;
  memset(&ops, 0, sizeof(ops));
  ops.name = "ipmx_jxs_rx_0";
  ops.port.num_port = 1;
  snprintf(ops.port.port[MTL_SESSION_PORT_P], MTL_PORT_MAX_LEN, "%s", p.port[MTL_PORT_P]);
  inet_pton(AF_INET, "239.168.85.22", ops.port.ip_addr[MTL_SESSION_PORT_P]);
  ops.port.udp_port[MTL_SESSION_PORT_P] = 50000; /* the SRs come on 50001 */
  ops.port.payload_type = 114;
  ops.width = 1920;
  ops.height = 1080;
  ops.fps = ST_FPS_P59_94;
  ops.output_fmt = ST_FRAME_FMT_GBRPLANAR10LE; /* the stream's bit depth */
  ops.pack_type = ST22_PACK_CODESTREAM;
  ops.codec = ST22_CODEC_JPEGXS;
  ops.device = ST_PLUGIN_DEVICE_AUTO;
  ops.framebuff_cnt = 3;
  ops.flags = ST22P_RX_FLAG_BLOCK_GET | ST22P_RX_FLAG_IPMX;

  st22p_rx_handle rx = st22p_rx_create(mtl, &ops);
  if (!rx) {
    fprintf(stderr, "st22p_rx_create fail, the log names the IPMX rule\n");
    mtl_uninit(mtl);
    return -EIO;
  }

  /* 3. Frames from their own thread */
  struct rx_ctx ctx = {.rx = rx};
  pthread_t thread;
  if (pthread_create(&thread, NULL, rx_frame_thread, &ctx)) {
    st22p_rx_free(rx);
    mtl_uninit(mtl);
    return -EIO;
  }

  /* 4. Control loop: watch the Sender Reports */
  signal(SIGINT, on_signal);
  signal(SIGTERM, on_signal);
  uint64_t last_changes = 0;
  bool seen = false;
  while (!g_stop) {
    check_sr(rx, &last_changes, &seen);
    sleep(1);
  }

  /* 5. Stop: the frame thread first, then the session, then MTL */
  ctx.stop = true;
  st22p_rx_wake_block(rx);
  pthread_join(thread, NULL);
  printf("frames %llu, incomplete %llu\n", (unsigned long long)ctx.frames,
         (unsigned long long)ctx.frames_incomplete);
  st22p_rx_free(rx);
  mtl_uninit(mtl);
  return 0;
}
```

The steps of `main()`:

1. **MTL instance.** Each IPMX RX session takes two RX queues on its port: one for the media,
   one for the Sender Reports on `udp_port + 1`.
2. **Session.** The ops of a plain `st22p` RX session plus `ST22P_RX_FLAG_IPMX`, with the
   destination, UDP port, payload type, size and rate of the sender's SDP. The output format
   sets the bit depth: `GBRPLANAR10LE` for a 10-bit stream, `GBRPLANAR8` for an 8-bit one.
   The decoder drops frames of another sampling or bit depth.
3. **Frames.** `st22p_rx_get_frame()` returns decoded frames, and `st_is_frame_complete()`
   tells a frame with lost packets apart. Always give the frame back with
   `st22p_rx_put_frame()`.
4. **Sender Reports.** `ipmx_st22p_rx_get_sr_info()` returns `-EBUSY` until the first Sender
   Report, then the counters and the last Info Block. There is no callback: poll it, and read
   the Info Block again when `version_changes` grows. The media RX never depends on the
   Sender Reports: a stream without them, from a plain ST 2110 sender, is received as without
   the flag.
5. **Stop.** As for the sender.

On the lab of section 7.2 the JPEG XS sender and receiver, on two VFs, ran for 20 s
(2026-12-14): 1121 frames sent and 1121 received complete. The receiver printed:

```text
Info Block version 0: 1920x1080 60000/1001 fps, RGB 10-bit, BT709
  ts-refclk localmac=12-75-F8-07-CC-DC, cname 192.168.17.101
  JPEG XS Ppih 0x4a40 Plev 0x1004, codestream packetization, sequential order
```

For ST 2110-20, use the `st20p` RX calls (`st20p_rx_create()`, `st20p_rx_get_frame()`, ...)
with `ST20P_RX_FLAG_IPMX`, the `transport_fmt` and `output_fmt` of an `st20p` RX session, and
`ipmx_st20p_rx_get_sr_info()`; `has_jxs_mib` stays false.

* `ipmx_st22p_rx_get_sr_info()` also gives the JPEG XS Media Info Block in `sr.jxs`
  (`has_jxs_mib`): profile, level, packetization.
* The Sender Reports arrive on `udp_port + 1`. Each port takes one more RX queue for them,
  unless MTL runs with the CNI queue (`MTL_FLAG_RX_USE_CNI`, or a CNI tasklet). Count it when
  you set the RX queue count.
* A port with few queues, such as an I226 (4 TX, 4 RX), runs out of them: 4 IPMX RX sessions
  need 8 RX queues plus the system ones, and 4 TX sessions need 5 TX queues. Set
  `MTL_FLAG_SHARED_RX_QUEUE` and `MTL_FLAG_SHARED_TX_QUEUE`. Without them MTL cuts the queue
  count to the NIC maximum with only a warning, and the sessions that get no queue fail.
* The library does no timing recovery from the Sender Reports. The NTP timestamp fields are
  the raw PTP time of the sender.
* With `ST20P_RX_FLAG_TIMING_PARSER_STAT` the RX also checks the sender against the TR-10-1
  section 8.1 network compatibility (CINST) and virtual receive buffer (VRX) models:
  `ipmx_st20p_rx_get_tp_stat()`. The result is meaningful only with NIC RX timestamps.

### 6.6 PTP

With the built-in PTP (`MTL_FLAG_PTP_ENABLE`), the library fills `ts-refclk` with the
grandmaster identity and domain once the primary port has a master it exchanged delays with
(domain 0 to 127, Announce younger than 3 announce intervals), and goes back to `localmac`
when that stops. Each change bumps the block version and the SDP session version, which is
why the SDP must be polled.

An application that supplies the PTP time itself (`ptp_get_time_fn`, e.g. linuxptp `ptp4l`
and `phc2sys`) sets the string, and again on every change:

```c
/* from pmc "GET PARENT_DATA_SET" and "GET TIME_STATUS_NP" */
ipmx_st20p_tx_set_ts_refclk(tx, "ptp=IEEE1588-2008:00-0F-9B-FF-FE-05-4E-D1:0");
/* NULL or a "localmac=..." string while gmPresent is false */
```

### 6.7 ST 2022-7

Create the session with two ports as for plain ST 2110. Both legs send Sender Reports to their
own destination, with the same Info Block, block version and `ts-refclk` (taken from the
primary port). The SDP holds both legs. On the RX, read each leg with its port.

### 6.8 Re-creating a session

When a session is freed and created again with parameters that change the Info Block (format,
resolution, rate), read the old block version and set the new one before the first frame:

```c
struct ipmx_tx_info info;
int ret = ipmx_st20p_tx_get_info(old_tx, &info, sizeof(info));
st20p_tx_free(old_tx);
st20p_tx_handle tx = st20p_tx_create(mtl, &new_ops);
if (ret == 0) ipmx_st20p_tx_set_block_version(tx, (uint8_t)(info.stream.version + 1));
```

### 6.9 Python and Rust

```python
import pymtl as mtl
import pyipmx

tx_para.flags |= mtl.ST20P_TX_FLAG_IPMX
st20p_tx = mtl.st20p_tx_create(mtl_handle, tx_para)
ret, sdp = pyipmx.ipmx_st20p_tx_get_sdp(st20p_tx)  # poll it, republish when it changes
```

In Rust the IPMX calls are in the unsafe `imtl-sys` crate; the safe
`imtl` crate has no IPMX support. In both languages a NULL (`None`) handle crashes the process
as in C: check what a create returns.

## 7. Validation

### 7.1 Test suites

| Tier | Where | What |
| --- | --- | --- |
| Unit | `tests/unit/`, `./build.sh unit` (always with IPMX) | Sender Report and Info Block build and parse, SDP builder, create rules, CINST / VRX model, JPEG XS header checks |
| Integration | `tests/integration_tests/`, KahawaiTest `Ipmx_st20p.*`, `Ipmx_st22p.*` | ST 2110-20 and JPEG XS streams over real VFs, ST 2022-7, frame digests |
| Acceptance | `tests/acceptance/tests/single/ipmx/` | RxTxApp senders captured on the wire and checked with the VSF TR-10 TP-1 scripts |

The acceptance cases run the steps of TP-1 section 13.6 on every point of the matrices of
section 1: the capture starts before the stream (13.1); `sdp_validation_script.py` checks the
SDP (13.2, 13.6.2); `ipmx_raw_validate_pcap.py` or `ipmx_jxsv_validate_pcap.py` with
`--cmax --cfg --sdp` checks 2 seconds of the stream (13.1, 13.3, 13.6.1, 19.3, and the CMAX and
TR-10-9 section 11.2 parts of 13.5). Every SHALL and SHOULD must pass. Further cases cover a
block version change, ST 2022-7 and PTP. Their setup is in
[acceptance_quickstart.md](../development/acceptance_quickstart.md#ipmx), section "IPMX".

### 7.2 Results

Lab: Intel E835 100 GbE, VF to VF across two ports, DPDK 26.07, ICE 2.7.6, rate-limit pacing,
SVT-JPEG-XS `2dc3564`, VSF scripts at `86668b5`. Results of 2026-11-10, with the JPEG XS points
rerun on 2026-11-16 and the JPEG XS RGB 10-bit points added on 2026-11-17:

* All 15 ST 2110-20 points and all 20 JPEG XS points (10 RGB 8-bit, 10 RGB 10-bit) pass the
  VSF scripts: every SHALL and SHOULD of the pcap validator, and the SDP script with no
  failure or warning. The jxsv validator checks the bit depth only in the Media Info Block
  (TR-10-1-VP-XVAL); it does not read the `jpvi` `schar` or the codestream B.
* The block version, ST 2022-7 (both legs) and PTP cases pass. With PTP, the lab
  grandmaster appears in the SDP and in the Sender Reports.

* KahawaiTest of 2026-12-03, with IPMX always built: 637 passed, 115 of them `Ipmx_*`, no
  failures, and no change for non-IPMX sessions. `Ipmx_st22p.*` passes every 8-bit and RGB
  10-bit case, ST 2022-7 included.
* Performance, both bit depths, with the MTL lcores isolated: 4 x 1080p60 and 1 x 2160p60
  JPEG XS streams per host. RGB 10-bit at 4 x 1080p60 3 bpp and 1 x 2160p60 4 bpp runs at
  the full rate (60 fps, 3660 frames in 60 s per stream), session 0 passes every VSF SHALL
  and SHOULD, and its SDP says `depth=10`.

## 8. Known limitations

| Area | Limitation |
| --- | --- |
| Timing | Validated with rate-limit pacing only. TSC pacing exceeded the CMAX limit of TR-10-1 section 8.1 in the lab. |
| Timing | JPEG XS needs the MTL lcores on CPUs no other thread uses (section 5). |
| ST 2022-7 | The legs can start up to about 9 ms apart in the first frames. |
| PTP | The built-in PTP takes the first master it hears: no BMCA, no domain selection. After a grandmaster failover to another master port, `ts-refclk` stays `localmac`. |
| PTP | With `ptp_get_time_fn`, `phc2sys` or the TSC time source, `ts-refclk` stays `localmac` unless the application sets it. There is no `traceable` form. |
| SDP | IPv4 only. No `a=ssrc`, `a=framerate`, PAR or CMAX attributes. The JPEG XS SDP has no `PM`, `fbblevel` or interlace parameters. |
| SDP | The values of a non-baseband sender: `htotal` = width, `vtotal` = height, `measuredpixclk` = width x height x rate. |
| Sender Reports | Without PTP, the TR-10-1 NTP-rate SHOULD of the validators can fail: the sender clock runs free. |
| Receiver | Reads only the first Sender Report and the first video Media Info Block of an RTCP packet. A malformed non-SR part drops the RTCP packet. The video Media Info Block must be 92 octets. |
| Receiver | The VRX check assumes height / vtotal = 1080 / 1125; a sender with other blanking can read as VRX underflow. Only frames a port fully received are judged. |
| JPEG XS | RGB 4:4:4 8-bit and 10-bit only, so an MTL receiver is not a TR-10-15 receiver (that also needs YCbCr 4:2:2 10-bit). Above 3 bpp the plugin config needs the Sublev4bpp edit. Sublev4bpp (0x06) is newer than the 2022 edition of ISO/IEC 21122-2, so some receivers may reject 4 bpp. |
| JPEG XS | At 2160p the receiver loses a few frames while the decoder starts. |
| RxTxApp | Pipeline sessions only. A block version change needs a restart with a new config. Two processes sharing one SDP directory overwrite each other's files. |
| Bindings | The safe Rust crate has no IPMX support; there are no binding examples. |
| Data path | The kernel-socket data path does not set DSCP. |

## 9. Troubleshooting

| Symptom | Cause and fix |
| --- | --- |
| `*_tx_create()` / `*_rx_create()` returns NULL | The log names the IPMX rule (section 6.1): usually an odd UDP port, linear pacing or a format IPMX does not take. |
| `st22p_tx_create()` fails with IPMX | The input is not `GBRPLANAR8` or `GBRPLANAR10LE`, the codec is not JPEG XS, or the plugin was built against an MTL without `GBRPLANAR8` (section 3.3). |
| `st22_tx_create()` fails with IPMX, `fmt ... not allowed` | `ops.fmt` is not `ST20_FMT_RGB_8BIT` or `ST20_FMT_RGB_10BIT`: set the bit depth of the codestreams the application sends. |
| IPMX JPEG XS TX: `frame dropped, JPEG XS header check fail: component B` | The codestream bit depth is not the session's: a 10-bit encode into an 8-bit session or the reverse. |
| The VSF jxsv validator reports a wrong profile or level | `SVT_JXS_MTL_PLUGIN_CONFIG` is not set, or names the file of the other resolution, or a 3 bpp file for a 4 bpp stream. |
| JPEG XS: TR-10-9 section 11.2 fails, the receiver drops frames | SVT threads run on the MTL scheduler CPUs: isolate the lcores (section 5). |
| RX line shows `FAILED`, `received 0` | No Sender Report on `udp_port + 1`: the sender is no IPMX sender, a firewall or switch drops the port, or the RX has no queue left for the Sender Reports. |
| I226: a run without TSN pacing stalls in TX at once, `video_trs_xmit_fail ... hang duration 1000 ms`, then `q 1 masked as fatal error` | An earlier run on the port used TSN pacing, and the DPDK igc PMD left the NIC in TSN mode (it never clears its TSN registers). Reset the port before the run: `./script/mtl_nicctl.sh bind_kernel <bdf>`, then `./script/mtl_nicctl.sh bind_pmd <bdf>`. |
| I226: `queues tx ... rx ... cut to the device max tx 4 rx 4`, then a session create fails | More sessions than the NIC has queues: set the shared queue flags (section 6.5). With shared queues the warning is harmless. |
| A capture misses the start of the stream | A switch with IGMP snooping forwards the group only after the receiver joins. Join the group on the capture interface before the sender starts. |

## 10. References

* VSF TR-10-1 (system timing and definitions), TR-10-2 (uncompressed video), TR-10-9
  (synchronization), TR-10-11 (constant bit rate compressed video), TR-10-15 Part 1 (JPEG XS),
  TR-08 (JPEG XS in ST 2110-22), TR-10 TP-1 (test plan).
* [How a Video Session Works](../development/video_session.md), chapter 15: IPMX inside the library.
* SMPTE ST 2110-10, -20, -21, -22; ST 2022-7; RFC 3550; RFC 9134; ISO/IEC 21122-2.
* [build.md](../getting_started/build.md), [run.md](../getting_started/run.md), [configuration_guide.md](../getting_started/configuration_guide.md),
  [isolation.md](../performance/isolation.md), [plugin.md](../features/plugin.md), `include/ipmx/ipmx_api.h`.
* I226: [i226.md](../getting_started/i226.md) section 3 (runtime flow), [design.md](../design.md) section 4.3.3 (TSN
  launch-time pacing).

## Appendix A. Example: one receiver on three I226 ports

This example sets up one host with three Intel I226 ports, for example an Advantech VEGA-7030,
to receive IPMX JPEG XS streams on all three ports at once. The senders (for example cameras)
are not part of it.

The example is **not validated**. IPMX reception was validated on one I226 port per host
(section 1.4); three ports receiving at the same time, with three decoder loads sharing the
CPU, memory bandwidth and the last-level cache, have not been run. Section A.8 lists what
still needs to be checked.

### A.1 Assumptions

* The host only receives. One MTL process serves all three ports; section A.7 has the
  fallback with one process per port.
* The three ports are on one NUMA node.
* The host runs no PTP: no `--ptp` and no linuxptp. A receiver does not need it. The
  `ts-refclk` of the Sender Reports is what the senders send.
* The host sends no video. Its ports transmit only ARP, IGMP and RTCP, so TX pacing does not
  apply.
* Each port is on its own subnet. With multicast through a switch, the switch has IGMP
  snooping, so each port gets only the groups it joined.

The names below are placeholders. Replace them with the real values.

| Symbol | Example value | Meaning |
| --- | --- | --- |
| `RX_P1_BDF`, `RX_P2_BDF`, `RX_P3_BDF` | `0000:AA:00.0`, `0000:BB:00.0`, `0000:CC:00.0` | PCI addresses of I226 ports 1, 2 and 3 |
| `RX_P1_IP`, `RX_P2_IP`, `RX_P3_IP` | `192.168.10.2`, `192.168.11.2`, `192.168.12.2` | IP addresses of ports 1, 2 and 3 |
| `DST_1`, `DST_2` | `239.10.0.1`, `239.11.0.1` | destinations of streams 1 and 2 |
| `DST_3` | `239.12.0.1` | destination of streams 3 to 6 |

For unicast, the RxTxApp `ip` of a session is the source IP of its sender.

### A.2 Streams

All streams are IPMX JPEG XS, RGB 4:4:4 10-bit, 60 fps progressive, codestream packetization,
4 bpp.

| Stream | Port | Resolution | Destination | UDP port (Sender Reports) | Rate on the wire |
| --- | --- | --- | --- | --- | --- |
| 1 | 1 | 3840x2160 | `DST_1` | 50000 (50001) | about 2.1 Gbps |
| 2 | 2 | 3840x2160 | `DST_2` | 52000 (52001) | about 2.1 Gbps |
| 3 to 6 | 3 | 1920x1080 | `DST_3` | 54000, 54002, 54004, 54006 (+ 1 each) | about 0.53 Gbps each |

* Each link carries about 2.1 Gbps of its 2.5 Gbps.
* The destination, UDP port, payload type and rate of each stream come from its SDP. RxTxApp
  does not read SDP files: copy the values into the config of section A.4.
* The UDP ports are even (section 6.1). On an I226 the RX flow rules match the UDP port only
  (section 1.4), so two streams on one port need different UDP ports, even with different
  multicast groups.
* The decoder drops frames whose sampling or bit depth does not match the output format of
  the session.

### A.3 Prepare the host

1. **CPU budget.** Decoding one 2160p60 stream, or 4 x 1080p60, takes about 3 to 4 cores
   (section 5.2). Three ports need about 9 to 12 cores for decoding, plus the MTL cores below
   and their free SMT siblings. Check first that the CPU has them:

   ```bash
   lscpu -e
   for c in /sys/devices/system/cpu/cpu[0-9]*; do
     echo "${c##*/}: $(cat $c/topology/thread_siblings_list)"
   done
   cat /sys/bus/pci/devices/RX_P1_BDF/numa_node
   ```

2. **CPU layout** (section 5.2), on the NUMA node of the ports:

   | Set | Contents | Used by |
   | --- | --- | --- |
   | MTL CPUs | CPU 0 (EAL main lcore) and 4 lcores on 4 different physical cores | 3 schedulers, one per port, and 1 DPDK worker |
   | free | the SMT siblings of the 4 lcores | nothing |
   | application CPUs | all other CPUs | SVT decoder threads, pipeline threads, `mtl_admin`, `mtl_stat` |

   For example, on a CPU with sibling pairs `0/1, 2/3, 4/5, ...`: `--lcores 4,6,8,10`, CPUs
   1, 5, 7, 9 and 11 free, CPUs 2, 3 and 12 onward for the application.

3. **Bind the three ports** to `vfio-pci` ([i226.md](../getting_started/i226.md) section 3):

   ```bash
   sudo modprobe vfio-pci
   sudo dpdk-devbind.py -b vfio-pci RX_P1_BDF RX_P2_BDF RX_P3_BDF
   sudo dpdk-devbind.py -s
   ```

4. **Hugepages.** A decoded 2160p `GBRPLANAR10LE` frame is 3840 x 2160 x 3 x 2 B = 49.8 MB, a
   1080p frame 12.4 MB, and each session holds several of them plus codestream buffers. Start
   with about three times the count of a single port, for example
   `sudo sysctl -w vm.nr_hugepages=4096` (2 MB pages), and watch `HugePages_Free` in
   `/proc/meminfo` while the streams run.

5. **cgroups.** Set the variables of the script of section 5.3 to the layout of step 2 and run
   it once per boot:

   ```bash
   MTL_CPUS=0,4,6,8,10    # EAL main lcore + --lcores
   APP_CPUS=2,3,12-19     # application CPUs, not the SMT siblings of MTL_CPUS
   MEMS=0                 # NUMA node of the ports
   ```

   ```bash
   sudo ./ipmx_cpuset.sh setup
   ```

   Save the launcher of section 5.4 as `ipmx_run.sh`.

6. **MtlManager** is optional with one MTL process, and needed for the fallback of section
   A.7.

### A.4 Receiver config

`rx_3port.json`. Replace the `name`, `ip`, `start_port`, `payload_type` and `fps` values with
the real ones (`"fps": "p59"` for 59.94 fps).

```json
{
  "interfaces": [
    { "name": "RX_P1_BDF", "ip": "192.168.10.2" },
    { "name": "RX_P2_BDF", "ip": "192.168.11.2" },
    { "name": "RX_P3_BDF", "ip": "192.168.12.2" }
  ],
  "rx_sessions": [
    {
      "ip": [ "239.10.0.1" ],
      "interface": [ 0 ],
      "st22p": [ {
        "replicas": 1, "start_port": 50000, "payload_type": 114,
        "width": 3840, "height": 2160, "fps": "p60",
        "codec": "JPEG-XS", "device": "AUTO", "pack_type": "codestream",
        "output_format": "GBRPLANAR10LE", "display": false, "ipmx": true
      } ]
    },
    {
      "ip": [ "239.11.0.1" ],
      "interface": [ 1 ],
      "st22p": [ {
        "replicas": 1, "start_port": 52000, "payload_type": 114,
        "width": 3840, "height": 2160, "fps": "p60",
        "codec": "JPEG-XS", "device": "AUTO", "pack_type": "codestream",
        "output_format": "GBRPLANAR10LE", "display": false, "ipmx": true
      } ]
    },
    {
      "ip": [ "239.12.0.1" ],
      "interface": [ 2 ],
      "st22p": [ {
        "replicas": 4, "start_port": 54000, "payload_type": 114,
        "width": 1920, "height": 1080, "fps": "p60",
        "codec": "JPEG-XS", "device": "AUTO", "pack_type": "codestream",
        "output_format": "GBRPLANAR10LE", "display": false, "ipmx": true
      } ]
    }
  ]
}
```

RxTxApp gives replica `n` the UDP port `start_port + 2 x n`: 54000, 54002, 54004 and 54006. If
the four streams of port 3 have different destinations or other UDP ports, write four groups
with `"replicas": 1` instead, one per stream.

**Queues.** Each IPMX RX session takes one RX queue for the media and one for its Sender
Reports (section 6.5). Ports 1 and 2 need 2 RX queues plus the system ones, which fits the 4 of
the I226. Port 3 needs 8, so the process needs `--shared_rx_queues`. The flag applies to every
port of the process, which is fine at about 2.1 Gbps per port. `--shared_tx_queues` is harmless
here, as the host sends no video.

### A.5 Run

With the streams on the network, from the MTL source directory:

```bash
sudo KAHAWAI_CFG_PATH=/path/to/kahawai.json \
  ./ipmx_run.sh ./tests/tools/RxTxApp/build/RxTxApp \
  --config_file rx_3port.json \
  --lcores 4,6,8,10 \
  --shared_tx_queues --shared_rx_queues \
  --test_time 1800 2>&1 | tee rx_3port.log
```

* `SVT_JXS_MTL_PLUGIN_CONFIG` is not needed: the decoder takes any resolution, and the IPMX
  config files hold encoder settings.
* No `--ptp` and no `--pacing_way`.
* Leave out `--test_time` to run until Ctrl-C.

### A.6 Check

* **Threads.** Run the loop of section 5.5. The `mtl_sch_*` and `dpdk-worker*` threads are in
  `/ipmx` on the lcores, every other thread in `/ipmx/app`. There should be three `mtl_sch_*`
  threads, one per port. MTL places sessions on schedulers by a bandwidth quota and may pack
  several ports onto one scheduler; if it does, restart with a lower `--sch_session_quota`
  (the unit is one 1080p59 YUV 4:2:2 10-bit stream).
* **Sender Reports.** At the end, `rx_3port.log` has one result line per session (section 4),
  6 in all. Each ends in `OK`, with `malformed`, `info_malformed` and `no_info_block` at 0.
* **Packet loss.** MTL prints the statistics of each port every few seconds. `DEV(0)`,
  `DEV(1)` and `DEV(2)` show `rx` at about 2100 Mb/s. A line
  `DEV(n): Status: rx_hw_dropped_packets ...` means the port lost packets.
* **Frame rate.** Every session receives at the full rate, without incomplete frames.
* **Pass criteria.** A 30-minute run with all six streams: no packet loss on any port, all
  result lines `OK`, the full frame rate on every session.

If a session receives nothing, compare the destination, UDP port and payload type of its SDP
with `rx_3port.json`. If two sessions of port 3 mix their packets, two streams use the same UDP
port.

### A.7 Fallback: one process per port

If the host drops packets with one process, run one RX process per port. Each port then has
its own schedulers and its own decoder CPUs, and only port 3 needs the shared queues.

1. Split `rx_3port.json` into one config per port.
2. Start MtlManager: it shares the lcores between the processes.
3. Copy the scripts of sections 5.3 and 5.4 three times, and in each change the `G=` line
   (`/sys/fs/cgroup/ipmx_1`, `ipmx_2`, `ipmx_3`) and the CPU variables. Give each process its
   own lcores, for example 2 (a scheduler and a DPDK worker), and its own application CPUs. Run
   `setup` for each.
4. Start each process with its own launcher. Only the process of port 3 needs
   `--shared_tx_queues --shared_rx_queues`.
5. Check each process as in section A.6.

### A.8 Still to check

* That the CPU has the 9 to 12 decoder cores plus the MTL cores.
* Three ports receiving about 2.1 Gbps each at the same time, with three decoders.
* The hugepage count of section A.3 step 4, which is an estimate.
* The senders: MTL IPMX reception was tested only with MTL senders.
* Clock drift between the senders and the receiver is left to the application: the receiver
  does no timing recovery from the Sender Reports (section 1.3).

To remove the cgroups after the run: `sudo ./ipmx_cpuset.sh teardown`.
