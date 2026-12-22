# PTP Guide

The Precision Time Protocol (PTP) facilitates global timing accuracy in the microsecond range for all essences.
Typically, a PTP grandmaster is deployed within the network, and clients synchronize with it using tools like ptp4l.
This library includes its own PTP implementation, and a sample application offers the option to enable it.
Please refer to section [Built-in PTP](#2-built-in-ptp) for instructions on how to enable it.

By default, the built-in PTP feature is disabled, and the PTP clock relies on the system time source of the user application (clock_gettime). However, if the built-in PTP is enabled, the internal NIC time will be selected as the PTP source.

PTP pacing (`--pacing_way ptp` / `ST21_TX_PACING_WAY_PTP`) does not take that default: it needs the built-in PTP or a `ptp_get_time_fn` in `mtl_init_params`, which can read a clock that phc2sys disciplines (section 1). Without either, or with `MTL_FLAG_PTP_SOURCE_TSC`, `mtl_init` fails.

## 1. Linux ptp4l Setup to Sync System Time with Grandmaster

Firstly run ptp4l to sync the PHC time with grandmaster, customize the interface as your setup.

```bash
sudo ptp4l -i ens801f2 -m -s -H
```

Then run phc2sys to sync the PHC time to system time, please make sure NTP service is disabled as it has conflict with phc2sys.

```bash
sudo phc2sys -s ens801f2 -m -w
```

## 2. Built-in PTP

This project includes built-in support for the Precision Time Protocol (PTP) protocol, which is also based on the hardware Network Interface Card (NIC) timesync feature. This combination allows for achieving a PTP time clock source with an accuracy of approximately 30ns.

To enable this feature in the RxTxApp sample application, use the `--ptp` argument. The control for the built-in PTP feature is the `MTL_FLAG_PTP_ENABLE` flag in the `mtl_init_params` structure.

Note: Currently, the VF (Virtual Function) does not support the hardware timesync feature. Therefore, for VF deployment, the timestamp of the transmitted (TX) and received (RX) packets is read from the CPU TSC (TimeStamp Counter) instead. In this case, it is not possible to obtain a stable delta in the PTP adjustment, and the maximum accuracy achieved will be up to 1us.

Note: For Intel® E810 and E830 Series Ethernet Adapters, the built-in PTP relies on the hardware timesync feature of the primary port (port 0) of the NIC. If the primary port is not opened/used by MTL (for example, only a secondary port is passed to `mtl_init`), `--ptp` will not work on the secondary port.

Note: For Intel® E610 (ixgbe PMD), use the PF and DPDK 26.07.95_mtl_ or later from `script/mtl_build_dpdk.sh`.
Its patch `0016-net-ixgbe-set-IEEE1588-Tx-timestamp-bit-at-runtime` makes the ixgbe PMD latch the TX timestamp of a PTP packet with no `RTE_LIBRTE_IEEE1588` build option. Do not build DPDK with that option: it also turns off the vector RX path of ixgbe and i40e.

## 3. The PTP modes of MTL

![PTP modes](../png/ptp_modes.svg)

MTL gets the PTP time in one of four ways. The TX pacing way that a session
can use depends on it:

| Mode | How MTL gets the time | Set it with | TX pacing |
| --- | --- | --- | --- |
| Built-in PTP, NIC timestamps | The MTL PTP client (L2 or L4, `MTL_FLAG_PTP_PI` for the PI servo) adjusts the PHC of an E810 or E830 PF, and reads the time from that PHC | `MTL_FLAG_PTP_ENABLE` (`--ptp`) | TSC, RL, PTP, TSN |
| Built-in PTP, software timestamps | The same client on a VF or a NIC with no timesync: the TX and RX timestamps come from the CPU TSC | `MTL_FLAG_PTP_ENABLE` (`--ptp`) | TSC, RL, PTP |
| Time of the application | MTL calls `ptp_get_time_fn`, for example a read of the system clock that `ptp4l` and `phc2sys` sync (section 1). The FFmpeg devices do this with no PTP option | `ptp_get_time_fn` | TSC, RL, PTP |
| PTP shared memory in a VM | `ptp4l` on the host syncs the PHC of a PF, `mtl-ptp-shared-memory-pub` writes the time into an ivshmem page, and MTL in the VM reads that page (section 4.2) | `MTL_FLAG_PTP_SHARED_MEMORY` | TSC, RL |

TSN launch time needs the built-in PTP on a PF with hardware timesync: the
NIC compares the launch time with its PHC, and only the built-in PTP syncs
that PHC. PTP pacing needs `MTL_FLAG_PTP_ENABLE` or `ptp_get_time_fn`, and
`MTL_FLAG_PTP_SHARED_MEMORY` goes with neither. With
none of the four, MTL takes the system time (`CLOCK_REALTIME`) and paces with
TSC or RL. With `MTL_FLAG_PTP_SOURCE_TSC`, MTL takes the CPU TSC.

## 4. PTP on Windows

This part tells how PTP works with MTL on Windows, in a VM and on bare
metal. For the Windows setup, see the [run guide](../platforms/windows_run.md)
and the [VM guide](../platforms/windows_vm.md).

### 4.1. Choose a PTP mode

| Deployment | Recommended mode | Flag (C API / RxTxApp / FFmpeg) | Clock source | Typical accuracy | Supported TX pacing |
| --- | --- | --- | --- | --- | --- |
| Windows VM (VF or passthrough PF) | Host PF over ivshmem | `MTL_FLAG_PTP_SHARED_MEMORY` / `-ptp_shared_memory 1` | Host `ptp4l` PHC through `mtl-ptp-shared-memory-pub` and guest TSC | 50 to 100 ns | RL, TSC |
| Windows VM (no host publisher) | Built-in wire PTP | `MTL_FLAG_PTP_ENABLE` / `--ptp` / `-ptp_enable 1` | Guest CPU TSC on a VF or non-owner PF, or HW PHC on an owner PF | 350 ns to 1 us (SW), 30 ns (owner PF) | RL, TSC, PTP (TSN on owner PF only) |
| Bare-metal Windows (`ice` PF on NetUIO) | Built-in wire PTP | `MTL_FLAG_PTP_ENABLE` / `--ptp` / `-ptp_enable 1` | Hardware PHC on the PF (`rte_eth_timesync_*`) | 30 ns (owner PF), 350 ns to 1 us (non-owner PF) | RL, TSC, PTP, TSN (owner PF only) |

### 4.2. PTP in a VM

#### Option A: Host PF PTP over ivshmem (`MTL_FLAG_PTP_SHARED_MEMORY`)

Use this mode for a Windows VM on a Linux KVM or Proxmox host.
The VM sends no PTP packets on the wire, and guest timer jitter does not affect
the PTP servo.

The host runs `ptp4l` on a physical PF so the hardware PHC locks to the
grandmaster. The host tool `mtl-ptp-shared-memory-pub` reads pairs of host TSC and PHC
timestamps every 20 ms, tracks the PHC rate, converts the host TSC to the guest
TSC with KVM debugfs data, and writes a 96-byte seqlock page (`MTLPTP01`) into
shared memory. QEMU exposes that file to the VM as an `ivshmem-plain` PCI
device (`1af4:1110`). Inside the VM, MTL maps BAR 2 through NetUIO, caches the
anchor in each thread for 5 ms, and computes `ptp_ns + (TSC - guest_tsc) *
ns_per_tsc`. See section 5.4.3 of [doc/design.md](../design.md) for the page
layout.

##### Host steps (Linux KVM / Proxmox)

1. Run `ptp4l` on a host PF in slave mode with hardware timestamps:

    ```bash
    sudo ptp4l -i <pf_netdev> -m -s -H
    ```

1. Add an `ivshmem-plain` device to each VM (Proxmox
   `/etc/pve/qemu-server/<vmid>.conf`):

    ```text
    args: -object memory-backend-file,id=mtlptp,share=on,mem-path=/run/mtl-ptp/vm<vmid>,size=1M -device ivshmem-plain,memdev=mtlptp
    ```

    QEMU does not make `/run/mtl-ptp`: start `mtl-ptp-shared-memory-pub` before the VM.

    `sudo script/mtl_win_vm_host.sh vm <vmid> --ivshmem` adds the device
    with the CPU line of the [VM guide](../platforms/windows_vm.md#vm).

1. Mount debugfs (`/sys/kernel/debug`) so `mtl-ptp-shared-memory-pub` can read KVM TSC
   offsets and scaling.

1. Build and start `mtl-ptp-shared-memory-pub` (see
   [tools/ptp_shared_memory_pub/README.md](../../tools/ptp_shared_memory_pub/README.md)):

    ```bash
    cd tools/ptp_shared_memory_pub
    meson setup build && meson compile -C build
    sudo meson install -C build
    sudo mtl-ptp-shared-memory-pub -d <domain> -s /var/run/ptp4l <pf_netdev> <vmid1> [<vmid2> ...]
    ```

    If you use `mtl-ptp-shared-memory-pub.service`, set `CPUAffinity` to a host CPU that
    no VM uses.

##### Guest steps (Windows VM)

1. Bind the `ivshmem-plain` device to NetUIO in an administrator PowerShell
   window:

    ```powershell
    powershell -ExecutionPolicy Bypass -File "C:\Program Files\MTL\scripts\install_drivers.ps1" apply -Ivshmem
    ```

    The installer does it with the task "Also give NetUIO the ivshmem-plain
    device" (`drivers\ivshmem`), which it shows when the VM has the device.

1. Enable `MTL_FLAG_PTP_SHARED_MEMORY` in MTL:

    - C API: set `params.flags |= MTL_FLAG_PTP_SHARED_MEMORY`. Do not combine it with
      `MTL_FLAG_PTP_ENABLE`, `MTL_FLAG_PTP_SOURCE_TSC` or `ptp_get_time_fn`:
      `mtl_init` fails.
    - FFmpeg: pass `-ptp_shared_memory 1`.

`mtl_init()` fails if no ivshmem device holds a valid `MTLPTP01` page. If the
host stops writing for more than 1 s, MTL marks PTP unlocked and continues to
extrapolate from the last valid anchor.

##### Limits of `MTL_FLAG_PTP_SHARED_MEMORY`

- TSN launch-time pacing (`ST21_TX_PACING_WAY_TSN`) fails `mtl_init()` because
  nothing disciplines the NIC PHC of the VM port. Use RL or TSC pacing.
- Only Linux KVM hosts with `ptp4l` and `mtl-ptp-shared-memory-pub` provide the page.
- In a Windows VM, one MTL process at a time can use the flag: `mtl_init()` of a second
  one fails with `-EBUSY`. So do not use `-ptp_shared_memory 1` in a TX and an RX
  `ffmpeg` process of one VM. Put both in one process, or use Option B for the second.

#### Option B: Built-in wire PTP in a VM (`--ptp`)

Use built-in wire PTP when the host does not run `mtl-ptp-shared-memory-pub`.

- **VF (`iavf`):** A VF has no hardware TX or RX PTP timestamps. MTL uses
  software timestamps from the guest CPU TSC (`no_timesync` mode) and achieves
  about 350 ns to 1 us accuracy.
- **Passthrough PF (`ice`):** Passing through the PHC owner function (typically
  port 0) gives hardware TX and RX timestamps (~30 ns). Passing through only a
  secondary port causes 8 TX timestamp timeouts in a row, after which MTL
  switches to software TSC timestamps (~350 ns).

Follow these rules for wire PTP in a VM:

1. Always pass `--dedicated_sys_lcore` (or `-Ptp` in `run_test.ps1`) so PTP
   runs on its own lcore.
1. Place the PTP grandmaster across the physical network switch, not on the
   host PF of the same card. A `Delay_Req` that loops back inside the adapter
   switch gets no RX timestamp.
1. Build DPDK 26.07 with all Windows patches `0001` to `0011` (see the
   [build guide](../platforms/windows_build.md)). Patches `0007` and `0011` fix crashes on alarm cancel,
   and patch `0008` keeps `WB_ON_ITR` active with `INTENA` cleared so sparse
   PTP packets write back immediately without freezing Windows on legacy INTx.

### 4.3. PTP on bare-metal Windows

Bare-metal Windows has no hypervisor and no ivshmem page. Do not set
`MTL_FLAG_PTP_SHARED_MEMORY`. Use the built-in MTL PTP client (`MTL_FLAG_PTP_ENABLE` /
`--ptp` / `-ptp_enable 1`) directly on the physical PF bound to NetUIO.

#### Requirements

1. **Bind the PF to NetUIO.** Pass the PF PCI device ID to the installer or to
   `install_drivers.ps1` (for example `PCI\VEN_8086&DEV_1592` for E810-C QSFP
   or `PCI\VEN_8086&DEV_12D2` for E830-CC QSFP). Never bind the Windows
   management NIC.
1. **Include the PHC owner port (port 0) in the MTL process.** On multi-port
   Intel E810 and E830 adapters, only one PCI function (typically port 0) owns
   the shared hardware PHC (`src_tmr_owned`). If your MTL process opens both
   port 0 and port 1, DPDK initializes the owner port automatically. If your
   process opens only port 1 while port 0 is not opened in that process, DPDK
   logs `PHC source timer owner port ... is not probed in this process`, and TX
   timestamps time out 8 times. Then a port that never had a hardware TX
   timestamp changes to software TSC timestamps. A port with TSN pacing keeps
   hardware timestamps, does not sync, and logs one error.
1. **Plan multi-process layouts carefully.** Windows has no `ptp4l` or
   `phc2sys` daemon that shares a NetUIO PHC between processes. If two
   processes split a single dual-port card, only the process that owns port 0
   gets hardware PHC timestamps (~30 ns). The process on port 1 falls back to
   software timestamps (~350 ns to 1 us). For hardware timestamps in both TX
   and RX processes, use two physical cards (port 0 on each) or run one
   process.
1. **Match TX pacing to the port:**
   - **RL pacing:** Works with `--ptp`. An `ice` PF with more than 64 TX queues
     (including the system queue) falls back to TSC in `auto` mode and fails
     with `-ENOTSUP` for explicit `rl`.
   - **TSC pacing:** Works with `--ptp` on any port.
   - **TSN pacing:** Requires hardware timesync (`--ptp` on the PHC owner PF
     and at least one TX queue).
1. **Use DPDK 26.07 with Windows patches `0007`, `0008` and `0011`.** Patches
   `0007` and `0011` prevent crashes when MTL cancels PTP alarms on every
   Sync. Patch `0008` keeps IRQ0 and `INTENA` masked while keeping
   `WB_ON_ITR` active so sparse PTP Rx descriptors write back on every ITR
   interval.

#### Commands on bare-metal Windows

With `run_test.ps1` (`-Ptp` adds `--ptp --dedicated_sys_lcore`):

```powershell
.\run_test.ps1 -Sets 1 -Seconds 60 -Ptp
```

With `RxTxApp.exe`:

```powershell
RxTxApp.exe --config_file my.json --lcores 8-15 --ptp --dedicated_sys_lcore --test_time 60
```

With FFmpeg:

```powershell
ffmpeg ... -f mtl_st20p -p_port 0000:15:00.0 -p_sip 192.168.151.10 -ptp_enable 1 -dedicated_sys_lcore 1 ...
```

### 4.4. Check and troubleshoot

#### Expected healthy logs

- **VM with `MTL_FLAG_PTP_SHARED_MEMORY`:**
  `PTP(0): shared memory fallbacks 0, all ports` and
  `PTP(0): shared memory gm_offset ..., host locked 1`, with `gm_offset`
  within +/-200 ns.
- **Bare-metal PF with hardware `--ptp`:** `PTP(0): delta avg` below 100 ns,
  stable microsecond `path_delay`, `t3 tx timestamp timeout 0`, and
  `t3 sequence id mismatch 0`.
- **VF or non-owner PF with software `--ptp`:** Logs
  `no tx timestamp for 8 delay_req in a row, PTP takes software timestamps now`,
  then locks with `delta avg` around 300 to 1000 ns and `path_delay` around
  12 to 15 us. A known limit: after a PF changes to software timestamps,
  nothing adjusts the PHC of the port. So with `MTL_FLAG_ENABLE_HW_TIMESTAMP`
  the RX hardware timestamps of the port run free and move away from the PTP
  time.

#### Common issues

| Symptom | Cause | Fix |
| --- | --- | --- |
| `mtl_init` fails with `MTL_FLAG_PTP_SHARED_MEMORY` | No ivshmem device on NetUIO, or `mtl-ptp-shared-memory-pub` is not running on the host | Run `install_drivers.ps1 apply -Ivshmem` in the VM and verify `/run/mtl-ptp/vm<id>` updates on the host |
| `tsn pacing needs the ptp service on the phc, not MTL_FLAG_PTP_SHARED_MEMORY` | TSN pacing combined with `MTL_FLAG_PTP_SHARED_MEMORY` | Use RL or TSC pacing in a VM, or run bare-metal PF with `--ptp` |
| `no tx timestamp for 8 delay_req in a row, PTP keeps hardware timestamps` | The port had hardware TX timestamps before, or it uses TSN pacing: it does not change to software timestamps, because the PHC must stay synced | Check the link and the PTP grandmaster. A valid TX timestamp resets the count |
| `PHC source timer owner port ... is not probed` | Secondary PF opened without port 0 in the same process | Open port 0 (`func 0`) of the NIC in the same process, or use a port that owns the PHC |
| `path_delay` spikes to 5 to 60 ms with `t3 sequence id mismatch` on a Windows PF | DPDK built without updated Windows patch `0008` (`WB_ON_ITR` disabled) | Rebuild DPDK 26.07 with all Windows patches `0001` to `0011` |
| Process with `--ptp` crashes after minutes on Windows | DPDK built without Windows patch `0007` or `0011` | Rebuild DPDK 26.07 with all Windows patches `0001` to `0011` |
| Timestamps off by 37 seconds against external equipment | TAI versus UTC leap-second offset | Verify GM `utc_offset` or pass `--utc_offset 37` (section 5.4.4 of [doc/design.md](../design.md)) |
| MTL locks to the wrong grandmaster | MTL takes the first Announce in domain 0 | Move the lab grandmaster and MTL to a non-zero domain (`mtl-ptp-shared-memory-pub -d <N>`) |
