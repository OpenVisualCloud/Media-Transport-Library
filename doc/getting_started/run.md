# Run Guide

> To run a first stream without a network card, see [Your first stream](../guide/first_stream.md). To write a program, see the [guide to the session API](../guide/README.md).

The [Quick Start](build.md#quick-start-one-command) of the Build Guide sets up the host in the same command: with `MTL_PORTS`, it gives MTL the NIC ports and the setup below, and each boot does it again. This guide tells what that setup is, how to check and change it, how to do it by hand, and how to run the sample applications.

For an error message, see [Troubleshooting and FAQ](troubleshooting.md#3-run-problems).

## Network Security

Media Transport Library implements the transport layer for SMPTE ST 2110
protocols. It does not provide user or peer authentication, authorization,
traffic encryption, or media-content protection. Deployments must provide these
security controls externally and restrict network access using appropriate
infrastructure, such as trusted media networks, VLANs, firewalls, and
access-control policies.

## 1. The Host Setup

The DPDK PMD of MTL needs the IOMMU, access to the VFIO devices, hugepages and the NIC ports on `vfio-pci`. For more than one MTL process on a host the MtlManager is recommended. A VF is a part of a card that works as a card of its own. `mtl_host_setup` does each part one time, and makes it come back after each boot:

| Part | What `mtl_host_setup` does | By hand |
| --- | --- | --- |
| IOMMU | Checks that the BIOS gives it (the ACPI DMAR or IVRS table), and adds `intel_iommu=on iommu=pt` to the kernel command-line (`/etc/default/grub.d/99-mtl-iommu.cfg`, or `grubby` on RHEL). Then it tells you to reboot | [1.2](#12-the-iommu-by-hand) |
| VFIO access | Adds your user to the group `vfio` (GID 2110 when it is free), and gives the group the VFIO devices (`/etc/udev/rules.d/10-mtl-vfio.rules`) and locked memory (`/etc/security/limits.d/90-mtl-memlock.conf`) | [3](#3-give-your-user-access-to-vfio) |
| NIC ports | Keeps the ports in `/etc/mtl/host.conf`, one line for each: `BDF[:N] <vendor>:<device>`, for example `0000:af:00.0:6 8086:1592`. `mtl-ports.service` binds them at each boot: `BDF:N` gets N VFs (the script writes `:6` for an E810 or E830 PF), `BDF` puts the port itself on `vfio-pci`. At boot it refuses a line whose PCI device changed (a card that moved): give that port again with `--port`. `journalctl -b -u mtl-ports.service` tells what it did | [4](#4-bind-the-nic-ports-to-dpdk) |
| Hugepages | 2 MiB pages: the count that it kept before, else the count now, at least 2048, and at most a quarter of the memory. A run never lowers it (`/etc/tmpfiles.d/90-mtl-hugepages.conf`) | [5](#5-set-up-hugepages) |
| MtlManager | `mtl-manager.service` | [6](#6-start-the-mtlmanager) |

With no port and no IOMMU (a VM with no virtual IOMMU), the script gives a warning, does the other parts, and MTL can use only its kernel socket and AF_XDP backends. With a port and no IOMMU, it stops before any change.

The BIOS setting is the one part that no script can do: turn on VT-d (Intel) or AMD-Vi (AMD), and SR-IOV for the VFs of an E810 or E830. In a VM, the hypervisor must give a virtual IOMMU (on Proxmox, `machine: q35,viommu=intel`) and pass the NIC or the VF through.

### 1.1. Check and Change the Setup

```bash
mtl_host_setup --check                        # each part, and the ports that MTL uses
mtl_host_setup --port 0000:af:00.0            # add a port; a second run changes only what is missing
mtl_host_setup --port 0000:af:00.0:4          # an E810 or E830 PF with 4 VFs, not 6
MTL_HUGEPAGES=4096 mtl_host_setup             # more hugepages
```

`--check` shows, for example:

```text
SUCCESS: BIOS: the IOMMU is on
SUCCESS: Kernel: the IOMMU is active
SUCCESS: VFIO: user is in the group vfio
SUCCESS: Hugepages: 2048, kept after a reboot
SUCCESS: Port 0000:af:00.0: MTL uses 0000:af:01.0 0000:af:01.1 0000:af:01.2 0000:af:01.3 0000:af:01.4 0000:af:01.5
SUCCESS: MtlManager: the service runs
```

The script refuses a port that the host uses, as the port of your SSH connection: an IPv4 or IPv6 address, the default route, a bridge or a bond, a VLAN or macvlan on top, or a VFIO device that a process holds open, also through one of its VFs.
`auto` also skips an interface that is up with no address (for example one that `ptp4l` uses). An E810 or E830 PF with an address is accepted: it keeps its kernel network, and only its VFs go to DPDK. To remove a port, delete its line from `/etc/mtl/host.conf`, and give it back to the kernel with `sudo mtl_nicctl bind_kernel <BDF>` (or `disable_vf <BDF>` for an E810 or E830).
To undo the whole setup, disable the two services (`sudo systemctl disable --now mtl-ports.service mtl-manager.service`) and delete the files of the table above.

### 1.2. The IOMMU by Hand

On a host without GRUB or systemd, add `intel_iommu=on iommu=pt` (Intel) or `iommu=pt` (AMD) to the kernel command-line of your boot loader, and reboot. `ls /sys/kernel/iommu_groups/` then lists the groups. If it lists none, check `cat /proc/cmdline` and the BIOS setting. On a host where you cannot turn on the IOMMU, see [Can VFIO Run Without an IOMMU?](troubleshooting.md#45-can-vfio-run-without-an-iommu)

## 2. The NIC Drivers

The Quick Start installs them. The [NIC Driver Guide](nic_drivers.md) tells which driver each NIC uses, and the few cases where you must act.

## 3. Give Your User Access to VFIO

`mtl_host_setup` does this. By hand:

```bash
getent group vfio || sudo groupadd -g 2110 vfio     # with no -g when GID 2110 is taken
sudo usermod -aG vfio "$USER"
echo 'SUBSYSTEM=="vfio", GROUP="vfio", MODE="0660"' | sudo tee /etc/udev/rules.d/10-mtl-vfio.rules
printf '@vfio soft memlock unlimited\n@vfio hard memlock unlimited\n' | sudo tee /etc/security/limits.d/90-mtl-memlock.conf
sudo udevadm control --reload-rules && sudo udevadm trigger
```

Log in again, so that `groups` shows `vfio`.

## 4. Bind the NIC Ports to DPDK

`mtl_host_setup --port` does this at each boot. By hand, after each boot, find the PCI address (BDF) of the port, then give the command of your NIC:

```bash
mtl_nicctl list all
```

| NIC | Command | The port for the application |
| --- | --- | --- |
| Intel® E810, E830 | `sudo mtl_nicctl create_vf 0000:af:00.0` | Each VF that the command prints |
| Intel® E610, X540, X550, I225, I226, and the other NICs of DPDK | `sudo mtl_nicctl bind_pmd 0000:32:00.0` | The PF |

`mtl_nicctl` is in `/usr/local/bin` after the [Build Guide](build.md). In the source tree, it is `./script/mtl_nicctl.sh`.
On RHEL, Rocky Linux and CentOS Stream, `sudo` does not search `/usr/local/bin` (its `secure_path`): give the full path, `sudo /usr/local/bin/mtl_nicctl`, or add `/usr/local/bin` to `secure_path` as [Advanced Build Guide 3.6](build_advanced.md#36-secure_path-for-the-root-user) shows.

`create_vf` makes 6 VFs; give a count as a last argument for another number. It gives each VF a 512-entry RSS LUT: with the default 64-entry LUT, a VF gets at most 16 queue pairs, and its 16th video session fails with `fail to find free tx queue`. Create VFs made another way again with this script.

For the E610, use the DPDK of the [Build Guide](build.md): its patches make the PHY and the PTP of the E610 work, see the [PTP Guide](../features/ptp.md).
If DPDK has no PMD for your NIC, MTL can send and receive through the kernel instead. This backend is experimental, and its pacing is less accurate. See the [Kernel Socket Guide](../experimental/kernel_socket.md).
If `create_vf` fails, `sudo dmesg` tells why.

## 5. Set Up Hugepages

`mtl_host_setup` keeps them after each boot. By hand, for the running boot:

```bash
echo 2048 | sudo tee /sys/kernel/mm/hugepages/hugepages-2048kB/nr_hugepages
```

2048 pages of 2 MiB are 4 GiB. Give more if a memory allocation fails at runtime.

## 6. Start the MtlManager

`mtl_host_setup` runs it as the service `mtl-manager.service`. By hand, start it in a second terminal; it runs until you stop it with Ctrl+C:

```bash
sudo MtlManager
```

It gives each MTL process its CPU cores. It is the recommended way when several programs run.
Without it, the processes of one user share a table of the cores that are in use, and each takes a free one.
This can go wrong on a host with more CPUs than the DPDK build allows: then MTL warns `processes can share lcores`, and two processes on one core lose packets, or the second one stops with `no available lcore`. `taskset` does not help then: build DPDK again with `./script/mtl_build_dpdk.sh -f`, then MTL with `./build.sh`.
For the details, see the [MtlManager guide](../../manager/README.md).

## 7. Run the Sample Application

### 7.0. A First Stream

The samples of the [session API](../guide/README.md) need no input file. With two MTL ports, for example two VFs that `mtl_host_setup --check` shows, receive on one and send on the other:

```bash
./build/app/RxVideoSessionSample "0000:af:01.1=192.168.85.80/24" &
./build/app/TxVideoSessionSample "0000:af:01.0=192.168.85.60/24"
```

The receiver prints a line each second, for example `ok: 50.0 of 50 frames/s, 2.178 Gb/s`. Stop the sender with Ctrl+C, then type `fg` and stop the receiver. The two ports must be on the same network, as two VFs of one PF. [Recipes](../guide/recipes.md) has more programs: a file player, a recorder, audio and ANC.

RxTxApp, below, is a test application with many options. It uses the old API, which will be deprecated in the next release. It reads its files as follows.

### 7.1. Prepare Source Files

Please note that the input YUV source file for the sample application is in the RFC4175 YUV422BE10 (big-endian 10-bit) pixel group format, which is defined in the ST2110 specification. This project includes a simple tool to convert the format from YUV422 planar 10-bit little-endian format.

#### 7.1.1. Prepare a yuv422p10le File

The following command shows how to decode two frames from the encoder file and convert it from 420 to 422 planar file. Change the 'vframes' value if you want to generate more frames.

```bash
wget https://larmoire.org/jellyfish/media/jellyfish-3-mbps-hd-hevc-10bit.mkv
ffmpeg -i jellyfish-3-mbps-hd-hevc-10bit.mkv -vframes 2 -c:v rawvideo yuv420p10le_1080p.yuv
ffmpeg -s 1920x1080 -pix_fmt yuv420p10le -i yuv420p10le_1080p.yuv -pix_fmt yuv422p10le yuv422p10le_1080p.yuv
```

#### 7.1.2. Convert yuv422p10le to yuv422rfc4175be10

Below is the command to convert yuv422p10le file to yuv422rfc4175be10 pg format(ST2110-20 supported pg format for 422 10bit)

```bash
./build/app/ConvApp -width 1920 -height 1080 -in_pix_fmt yuv422p10le -i yuv422p10le_1080p.yuv -out_pix_fmt yuv422rfc4175be10 -o yuv422rfc4175be10_1080p.yuv
```

The yuv422rfc4175be10 files can be viewed by [YUV Viewer tools](https://github.com/IENT/YUView). Below is the custom layout.
![yuview yuv422rfc4175be10 custom layout](../png/yuview_yuv422rfc4175be10_layout.png)

#### 7.1.3. Convert yuv422rfc4175be10 Back to yuv422p10le

Below is the command to convert yuv422rfc4175be10 pg format(ST2110-20 supported pg format for 422 10bit) to yuv422p10le file

```bash
./build/app/ConvApp -width 1920 -height 1080 -in_pix_fmt yuv422rfc4175be10 -i yuv422rfc4175be10_1080p.yuv -out_pix_fmt yuv422p10le -o out_yuv422p10le_1080p.yuv
```

#### 7.1.4. v210 Support

This tools also support v210 format, use "v210" for the in_pix_fmt/out_pix_fmt args instead.

```bash
./build/app/ConvApp -width 1920 -height 1080 -in_pix_fmt yuv422rfc4175be10 -i yuv422rfc4175be10_1080p.yuv -out_pix_fmt v210 -o v210_1080p.yuv
./build/app/ConvApp -width 1920 -height 1080 -in_pix_fmt v210 -i v210_1080p.yuv -out_pix_fmt yuv422rfc4175be10 -o out_yuv422rfc4175be10_1080p.yuv
```

#### 7.1.5. yuv422 12bit Support

```bash
ffmpeg -s 1920x1080 -pix_fmt yuv420p10le -i yuv420p10le_1080p.yuv -pix_fmt yuv422p12le yuv422p12le_1080p.yuv
./build/app/ConvApp -width 1920 -height 1080 -in_pix_fmt yuv422p12le -i yuv422p12le_1080p.yuv -out_pix_fmt yuv422rfc4175be12 -o yuv422rfc4175be12_1080p.yuv
./build/app/ConvApp -width 1920 -height 1080 -in_pix_fmt yuv422rfc4175be12 -i yuv422rfc4175be12_1080p.yuv -out_pix_fmt yuv422p12le -o out_yuv422p12le_1080p.yuv
```

#### 7.1.6. yuv444 10bit Support

```bash
ffmpeg -s 1920x1080 -pix_fmt yuv420p10le -i yuv420p10le_1080p.yuv -pix_fmt yuv444p10le yuv444p10le_1080p.yuv
./build/app/ConvApp -width 1920 -height 1080 -in_pix_fmt yuv444p10le -i yuv444p10le_1080p.yuv -out_pix_fmt yuv444rfc4175be10 -o yuv444rfc4175be10_1080p.yuv
./build/app/ConvApp -width 1920 -height 1080 -in_pix_fmt yuv444rfc4175be10 -i yuv444rfc4175be10_1080p.yuv -out_pix_fmt yuv444p10le -o out_yuv444p10le_1080p.yuv
```

#### 7.1.7. yuv444 12bit Support

```bash
ffmpeg -s 1920x1080 -pix_fmt yuv420p10le -i yuv420p10le_1080p.yuv -pix_fmt yuv444p12le yuv444p12le_1080p.yuv
./build/app/ConvApp -width 1920 -height 1080 -in_pix_fmt yuv444p12le -i yuv444p12le_1080p.yuv -out_pix_fmt yuv444rfc4175be12 -o yuv444rfc4175be12_1080p.yuv
./build/app/ConvApp -width 1920 -height 1080 -in_pix_fmt yuv444rfc4175be12 -i yuv444rfc4175be12_1080p.yuv -out_pix_fmt yuv444p12le -o out_yuv444p12le_1080p.yuv
```

#### 7.1.8. Interlaced Support

ConvApp offers a `frame2field` option to convert a progressive YUV file into an interlaced file. The interlaced YUV file stores the first field followed by the second field, repeating this sequence.

For yuv422p10le:

```bash
./build/app/ConvApp --in_pix_fmt yuv422p10le --width 1920 --height 1080 --i yuv422p10le_1080p.yuv --o yuv422p10le_1080i.yuv --frame2field
```

For yuv422rfc4175be10:

```bash
./build/app/ConvApp --in_pix_fmt yuv422rfc4175be10 --width 1920 --height 1080 --i yuv422rfc4175be10_1080p.yuv --o yuv422rfc4175be10_1080i.yuv --frame2field
```

### 7.2. Run RxTxApp with JSON Config

Before running samples the JSON configuration files must be modified. The "name" tag in "interfaces" must be updated to VF BDF, e.g. 0000:af:01.0. No other changes are required to run samples.

```json
"interfaces": [
        {
            "name": "0000:af:01.0",
            "ip": "192.168.88.189"
        }
```

For the supported parameters in the JSON, please refer to [the JSON Configuration Guide](configuration_guide.md) for details.

Below is the command to run one video tx/rx session with JSON config.

```bash
./tests/tools/RxTxApp/build/RxTxApp --config_file config/tx_1v.json
```

If it runs well, you will see similar log output periodically:

```text
MTL: 2024-04-16 15:38:31, * *    M T    D E V   S T A T E   * *
MTL: 2024-04-16 15:38:31, DEV(0): Avr rate, tx: 2610.119496 Mb/s, rx: 0.001091 Mb/s, pkts, tx: 2465576, rx: 4
MTL: 2024-04-16 15:38:31, SCH(0:sch_0): tasklets 3, lcore 28(t_pid: 106158), avg loop 102 ns
MTL: 2024-04-16 15:38:31, CNI(0): eth_rx_rate 0.001091 Mb/s, eth_rx_cnt 4
MTL: 2024-04-16 15:38:31, PTP(0): time 1713253074859051552, 2024-04-16 15:37:54
MTL: 2024-04-16 15:38:31, TX_VIDEO_SESSION(0,0:app_tx_st20p_0): fps 59.900091, frame 599 pkts 2467208:2466608 inflight 147987:148099
MTL: 2024-04-16 15:38:31, TX_VIDEO_SESSION(0,0): throughput 2611.215061 Mb/s: 0.000000 Mb/s, cpu busy 0.655173
MTL: 2024-04-16 15:38:31, TX_st20p(0,app_tx_st20p_0), p(0:in_transmitting) c(1:converted)
MTL: 2024-04-16 15:38:31, TX_st20p(0), frame get try 600 succ 599, put 600
MTL: 2024-04-16 15:38:31, * *    E N D    S T A T E   * *
```

Then run a RX in another node/port.

```bash
./tests/tools/RxTxApp/build/RxTxApp --config_file config/rx_1v.json
```

If it runs well, you will see similar log output periodically:

```text
MTL: 2024-04-16 15:39:18, * *    M T    D E V   S T A T E   * *
MTL: 2024-04-16 15:39:18, DEV(0): Avr rate, tx: 0.000048 Mb/s, rx: 2602.516773 Mb/s, pkts, tx: 1, rx: 2465849
MTL: 2024-04-16 15:39:18, SCH(0:sch_0): tasklets 2, lcore 29(t_pid: 106309), avg loop 59 ns
MTL: 2024-04-16 15:39:18, CNI(0): eth_rx_rate 0.000000 Mb/s, eth_rx_cnt 0
MTL: 2024-04-16 15:39:18, PTP(0): time 1713253121113848589, 2024-04-16 15:38:41
MTL: 2024-04-16 15:39:18, RX_VIDEO_SESSION(0,0:app_rx_st20p_0): fps 59.999295 frames 600 pkts 2466461
MTL: 2024-04-16 15:39:18, RX_VIDEO_SESSION(0,0:app_rx_st20p_0): throughput 2611.054741 Mb/s, cpu busy 0.505297
MTL: 2024-04-16 15:39:18, RX_VIDEO_SESSION(0,0): succ burst max 96, avg 1.036124
MTL: 2024-04-16 15:39:18, RX_st20p(0,app_rx_st20p_0), p(1:free) c(0:ready)
MTL: 2024-04-16 15:39:18, RX_st20p(0), frame get try 599 succ 599, put 599
app_rx_st20p_stat(0), avrage latency 18.263382ms
MTL: 2024-04-16 15:39:18, * *    E N D    S T A T E   * *
```

This project also provides many loop tests (1 port as tx, 1 port as rx) config files. Please refer to [loop config](../../tests/tools/RxTxApp/script/).

If the sample does not run, see [Run Problems](troubleshooting.md#3-run-problems). To report a problem, collect the status of the host with `mtl_status_report.sh` and attach the `.tar` file.

```bash
./script/mtl_status_report.sh
```

### 7.3. Available Parameters in RxTxApp

```text
--config_file <URL>                  : the json config file path
--ptp                                : Enable the built-in PTP implementation, default is disabled and system time is selected as PTP time source.
--lcores <lcore list>                : the DPDK lcore list for this run, e.g. --lcores 28,29,30,31. If not assigned, lib will allocate lcore from system socket cores.
--test_time <seconds>                : the run duration, unit: seconds
--dma_dev <DMA1,DMA2,DMA3...>        : DMA dev list to offload the packet memory copy for RX video frame session.
--dma_auto                           : Use each Intel DMA device on vfio-pci on the NUMA node of a port, without a --dma_dev list.
--log_level <level>                  : set log level. e.g. debug, info, notice, warning, error.
--log_file <file path>               : set log file for mtl log. If you're initiating multiple RxTxApp processes simultaneously, please ensure each process has a unique filename path. Default the log is writing to stderr.

--arp_timeout_s <sec>                : debug option, set the arp timeout in seconds if using unicast address. Default timeout value is 60 seconds.
--allow_across_numa_core             : debug option, allow the usage of cores across NUMA nodes
--no_multicast                       : debug option, disable the multicast join message, usually for the SDN switch case.
--rx_separate_lcore                  : debug option, if enabled, RX video session will run on dedicated lcores, it means TX video and RX video is not running on the same core.
--rx_mix_lcore                       : debug option, if enabled, it means TX video and RX video are possible to run on the same core.
--runtime_session                    : debug option, start instance before create video/audio/anc sessions, similar to runtime tx/rx create.
--rx_timing_parser                   : debug option, enable timing check for video rx streams.
--pcapng_dump <n>                    : debug option, dump n packets from rx video streams to pcapng files, with NIC RX timestamps (MTL_FLAG_ENABLE_HW_TIMESTAMP).
--rx_video_file_frames <n>           : debug option, dump the received video frames to a yuv file, n is dump file size in frame unit.
--rx_video_fb_cnt<n>                 : debug option, the frame buffer count.
--tx_video_fb_cnt <n>                : debug option, the frame buffer count of st20p TX sessions only, 2 to 8, default 2.
--rx_pkt_convert                     : debug option, every st20p RX session converts each packet to its output format instead of each frame (`ST20P_RX_FLAG_PKT_CONVERT`). It needs the YUV_422_10bit transport and a YUV422PLANAR10LE, Y210, UYVY or YUV422PLANAR16LE output, no `--rx_video_multi_thread` and at most 40 Gb/s a session; any other session fails to create.
--promiscuous                        : debug option, enable RX promiscuous( receive all data passing through it regardless of whether the destination address of the data) mode for NIC.
--cni_thread                         : debug option, use a dedicated thread for cni messages instead of tasklet.
--sch_session_quota <count>          : debug option, max sessions count for one lcore, unit: 1080P 60FPS TX.
--p_tx_dst_mac <mac>                 : debug option, destination MAC address for primary port.
--r_tx_dst_mac <mac>                 : debug option, destination MAC address for redundant port.
--nb_tx_desc <count>                 : debug option, number of transmit descriptors for each NIC TX queue, affect the memory usage and the performance.
--nb_rx_desc <count>                 : debug option, number of receive descriptors for each NIC RX queue, affect the memory usage and the performance. Default on ice/iavf: the largest power of 2 from 1024 to 2048 whose RX mbufs on the NUMA socket's queues (audio/anc included) fit in 3/4 of its L3, 1024 when less fits; else 2048 (other drivers, --tasklet_thread, shared RX queue or RSS, unknown L3).
                                     : no-DMA ST20 RX frame sessions pack 11 a scheduler on such an ice/iavf port, user ring included, when a 1024 ring's RX mbufs on the socket's queues fit the whole L3 and the ring is 512 to 1024, else 8. In a VM, and on CPUs other than x86 where DPDK cannot tell a VM, the L3 counts as unknown for both.
                                     : a 1024 ring holds about 4 ms of 1080p59.94 but about 1 ms of 2160p59.94; for UHD or high frame rate RX on cores that are not isolated, 2048 gives more margin against a scheduler stall. An ST20 RX session warns at create for each DPDK port whose ring holds less than 0.75 ms of its packets, unless it auto-detects the format.
--tasklet_time                       : debug option, enable stat info for tasklet running time.
--tsc                                : debug option, force to use tsc pacing.
--pacing_way <way>                   : debug option, set pacing way, available value: "auto", "rl", "tsc", "tsc_narrow", "ptp", "tsn".
--shaping <shaping>                  : debug option, set st21 shaping type, available value: "narrow", "wide".
--vrx <n>                            : debug option, set st21 vrx value, refer to st21 spec for possible vrx value.
--ts_first_pkt                       : debug option, to set the st20 RTP timestamp at the time the first
packet egresses from the sender.
--ts_delta_us <n>                    : debug option, to set the st20 rtp timestamp delta(us) to the start time of frame.
--mono_pool                          : debug option, use mono pool for all tx and rx queues(sessions).
--tasklet_thread                     : debug option, run the tasklet under thread instead of a pinned lcore.
--tasklet_sleep                      : debug option, enable sleep if all tasklet report done status.
--tasklet_sleep_us                   : debug option, set the sleep us value if tasklet decide to enter sleep state.
--app_bind_lcore                     : debug option, run the app thread under a pinned lcore.
--rxtx_simd_512                      : debug option, enable dpdk simd 512 path for rx/tx burst function, see --force-max-simd-bitwidth=512 in dpdk for detail.
--rss_mode <mode>                    : debug option, available modes: "l3_l4", "l3", "none".
--tx_no_chain                        : debug option, use memcopy rather than mbuf chain for tx payload.
--tx_st20p_fused                     : debug option, build each st20p TX frame from 8-line blocks of the file frame with `st20p_tx_convert_block`, ignoring `--tx_copy_once`. Applies to every st20p TX session, one with an unsupported format or width aborts init. File format `yuv422p10le`, or `v210` at a width that is a multiple of 48, 4:2:2 10-bit transport; per session `"fused": true` in JSON.
--tx_st20p_source_sibling_node       : debug option, keep each st20p TX session's source file, which the default copy and `--tx_st20p_fused` read every frame from, in memory that prefers the nearest other NUMA node to the session's primary port's by the kernel's node distances,
                                     : not in hugepages on the node of the first port, so that reading it does not load the memory the NIC fetches frames from. With SNC2 that is the paired node, without SNC usually the other socket's. Falls back to hugepages, with a warning, if no other node is online and allowed to the process.
--multi_src_port                     : debug option, use multiple src port for st20 tx stream.
--audio_fifo_size <count>            : debug option, the audio fifo size between packet builder and pacing.
--dhcp                               : debug option, enable DHCP for all ports.
--virtio_user                        : debug option, enable virtio_user ports for control plane packets. Linux only, need to set capability for the app before running, `sudo setcap 'cap_net_admin+ep' ./tests/tools/RxTxApp/build/RxTxApp`.
--phc2sys                            : debug option, enable the built-in phc2sys function to sync the system time to our internal synced PTP time. Linux only, need to set capability for the app before running, `sudo setcap 'cap_sys_time+ep' ./tests/tools/RxTxApp/build/RxTxApp`.
--ptp_sync_sys                       : debug option, enabling the synchronization of PTP time from MTL to the system time in the application. On Linux, need to set capability for the app before running, `sudo setcap 'cap_sys_time+ep' ./tests/tools/RxTxApp/build/RxTxApp`.
--rss_sch_nb <number>                : debug option, set the schedulers(lcores) number for the RSS dispatch.
--log_time_ms                        : debug option, enable a ms accuracy log printer by the api mtl_set_log_prefix_formatter.
--rx_video_file_frames <count>       : debug option, dump the received video frames to one yuv file
--rx_audio_dump_time_s <seconds>     : debug option, dump the received audio frames to one pcm file
--dedicated_sys_lcore                : debug option, run MTL system tasks(CNI, PTP, etc...) in a dedicated lcore
--bind_numa                          : debug option, all MTL threads bind to same numa of NIC
--not_bind_numa                      : debug option, MTL threads runs without NIC numa aware
--force_numa <id>                    : debug option, force the NIC port numa id instead of reading from PCIE topology
```

## 8. Check the Setup with the Tests

This project includes many automated test cases based on gtest. Below there is an example command to run. Customize the argument according to your setup.

```bash
./build/tests/KahawaiTest --p_port 0000:af:01.0 --r_port 0000:af:01.1
```

In case the test requires large huge page settings, please expand it to 8GB.

```bash
echo 4096 | sudo tee /sys/kernel/mm/hugepages/hugepages-2048kB/nr_hugepages
```

## 9. Optional Setup

You can skip this section if you do not need it.

- **PTP time.** To synchronize the time with a PTP grandmaster, see the [PTP Guide](../features/ptp.md).
- **Automatic NUMA balancing.** See below.

### 9.1. Disable Automatic NUMA Balancing

On timing-critical hosts, disable automatic NUMA balancing. Its periodic scans run on the busy MTL scheduler threads and can stall them for up to a few hundred microseconds:

```bash
sudo sysctl -w kernel.numa_balancing=0
# keep it across reboots
echo "kernel.numa_balancing=0" | sudo tee /etc/sysctl.d/99-mtl-numa-balancing.conf
```

MTL moves scheduler threads that run with the default memory policy to `MPOL_LOCAL`, which only shortens those scans. See also the [sysctl tuning list](../experimental/performance_optimizations.md).

## Troubleshooting

For an error message, see [Run Problems](troubleshooting.md#3-run-problems). For a frequent question, such as how to find a BDF or how to bind a port back to the kernel, see [Frequent Questions](troubleshooting.md#4-frequent-questions).
