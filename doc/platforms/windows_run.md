# Run guide for Windows

Install MTL with the installer, then test it. To build MTL from the
source, see the [build guide](windows_build.md). For a Windows VM with VFs, see the
[VM guide](windows_vm.md). For PTP on a Windows VM and on bare metal, see
[PTP on Windows](../features/ptp.md#4-ptp-on-windows).

## 1. Install MTL

> **Use MTL on Windows on a test or lab host only.** The drivers are
> test-signed, so Windows runs in test mode with Secure Boot off. The setup
> tasks that say "lab host only" lower the security of Windows more: they
> are off by default. Do not install MTL on a production host.

1. Turn off Secure Boot in the firmware: the drivers are test-signed. If
   BitLocker is on, suspend it first: `manage-bde -protectors -disable C:`.

1. Download the Enterprise WDK (EWDK) ISO from the Microsoft page "Download
   the Windows Driver Kit" to your Downloads folder. Setup finds it there and
   builds the drivers with it.

1. Get the installer. On GitHub, open **Actions > Windows build and
   installer**, select the newest run of `main`, and download an artifact
   (sign in to GitHub first):

    | Artifact | Setup file | It holds |
    | --- | --- | --- |
    | `mtl-windows-installer` | `mtl-<version>-win64-setup.exe` | MTL, RxTxApp, the drivers and the scripts |
    | `mtl-windows-installer-ffmpeg` | `mtl-<version>-win64-ffmpeg-setup.exe` | The same, and FFmpeg with the MTL devices and ffplay (the task `ffmpeg`) |

    Or make the installer of your own build: part 4 of the
   [build guide](windows_build.md).

1. Run the installer. On the "Host settings" page:

    - **Scheduler CPUs**: keep `auto` (the last half of the cores of the NUMA
      node of the NetUIO ports, at most 8 cores with all their threads, in
      one processor group), give `auto:<cores>`, or give a list, for example
      `8-15`. Give one core for each MTL scheduler, and one more for each
      process with a dedicated system lcore: on a host that copies with the
      CPU, a 2160p59.94 stream takes one scheduler at a scheduler quota of 4
      (`--sch_session_quota 4`), so 11 TX and 11 RX 2160p59.94 streams in two
      processes take `auto:24`. A CPU number counts the CPUs of
      processor group 0 first, then of group 1, and so on. Windows runs no
      other thread on these CPUs. Setup writes the lcores of MTL, one thread
      of each reserved core, to the machine variable `MTL_LCORES`, and the
      last page of setup shows them.
    - **NetUIO device IDs**: nothing for a VF. For a PF, its ID, for example
      `PCI\VEN_8086&DEV_1592` (E810-C for QSFP) or `PCI\VEN_8086&DEV_12D2`
      (E830-CC for QSFP). Never give the ID of the NIC that Windows uses for
      its own network.

    Setup also gives NetUIO to each Intel DSA (Data Streaming Accelerator)
    device of the host: the DSA of Sapphire Rapids, Granite Rapids and
    Diamond Rapids. MTL can then use it for DMA: see
    [DMA setup](../features/dma.md). In a VM with an ivshmem-plain device,
    the task "Also give NetUIO the ivshmem-plain device" gives NetUIO that
    device too, for the PTP time of the host
    ([PTP on Windows](../features/ptp.md#42-ptp-in-a-vm)).

    On the task page, the tasks that say "lab host only" are off by default.
    Each one makes one change for the measurements of part 3:

    | Task | What it changes | Why |
    | --- | --- | --- |
    | `defender` | Defender exclusions for the MTL folder, `C:\dpdk`, and `RxTxApp.exe`, `ffmpeg.exe`, `ffplay.exe` and `ffprobe.exe` of the MTL `bin` folder (full paths) | With no exclusion, Defender used 1.8 CPUs to scan the files that FFmpeg wrote, and the RX lost each stream |
    | `dps` | The Diagnostic Policy Service is disabled and stopped | It stops each CPU for about 1 ms about each 16 minutes |
    | `search` | Windows Search (`WSearch`) and `SysMain` are disabled and stopped | Their index and prefetch work stalled the RX of a VM. Start and File Explorer then search with no index |
    | `vbs` | Virtualization-based security, Memory Integrity (HVCI) and Credential Guard off | Nobody has tested NetUIO and virt2phys with Memory Integrity on. Select it only when a driver does not load |
    | `updates` | Windows Update is disabled (`wuauserv`, `UsoSvc` and the policy `NoAutoUpdate`) | An update stopped the VM for up to 45 ms |

    To install a test host with no questions and with each task, run this
    in a PowerShell window as administrator (add `,ffmpeg` for the FFmpeg
    setup, and `,drivers\ivshmem` in a VM with an ivshmem-plain device):

    ```powershell
    .\mtl-<version>-win64-setup.exe /VERYSILENT /SUPPRESSMSGBOXES /NORESTART /TASKS="host,drivers,desktopicon,defender,dps,search,vbs,updates" /SCHEDCPUS=auto
    ```

    Give a PF with `/HWIDS="PCI\VEN_8086&DEV_12D2"`. The logs are in
    `C:\ProgramData\MTL\logs`; `windows_setup.log` ends with the scheduler
    CPUs.

1. Restart Windows.

Setup installs MTL in `C:\Program Files\MTL`, puts the DDP package of the
E810 and E830 in `C:\dpdk\lib\ice.pkg`, and writes its logs in
`C:\ProgramData\MTL\logs`. To remove MTL and put each Windows setting back,
uninstall MTL in Settings > Apps.

## 2. Test MTL

1. Double-click **MTL test** on the desktop, let it make changes, and give the
   number of sets and the test time (`30`, `20m`, `1h`). Each set is two
   1080p59 video, two audio and two ancillary streams, from port 0 to port 1.
   A key stops the test early. The test ends with `PASS` or `FAIL`. The two
   ports must reach each other: two VFs of one PF, or two PFs on one network.
   A VF takes 2 sets, or more with a large VF (VM guide).

1. From a PowerShell window as administrator, `run_test.ps1` of
   `C:\Program Files\MTL\scripts` takes options. The execution policy of
   Windows is `Restricted`, so a script that you start by hand needs
   `powershell -ExecutionPolicy Bypass -File <script> <options>`, for example
   `powershell -ExecutionPolicy Bypass -File 'C:\Program Files\MTL\scripts\install_drivers.ps1' status`.
   The examples below need `Set-ExecutionPolicy -Scope Process Bypass` first
   in the window. The Start menu items of MTL do this already. Over
   SSH, give `-Detach`:
   Windows OpenSSH stops each process of a session when the session closes,
   and `-Detach` starts the test in a process that does not end with it. The
   output goes to `C:\ProgramData\MTL\test\run_test.out`.

    ```powershell
    .\run_test.ps1 -Sets 1 -Seconds 60 -Ptp              # MTL PTP client; gives the grandmaster and the delta
    .\run_test.ps1 -Sets 2 -Seconds 4h -Ptp -Avx512 -Detach
    .\run_test.ps1 -DstMac 00:00:00:00:01:01 -Ip 192.168.151.10,192.168.151.20
    .\run_test.ps1 -Ports 0000:01:00.0,0000:02:00.0,0000:03:00.0,0000:04:00.0 -Sets 4
    .\run_test.ps1 -Extra '--tx_copy_once --nb_rx_desc 4096'
    ```

    `-Ptp` adds `--ptp --dedicated_sys_lcore`. `-Avx512` adds
    `--rxtx_simd_512`. Four ports give two TX and RX pairs, with half of the
    sets on each pair: use it when one VF has too few queues (VM guide).
    `Get-Help .\run_test.ps1 -Full` gives each option.

1. To run your own streams, start from the configuration of the test,
   `C:\ProgramData\MTL\test\test.json`:

    ```powershell
    RxTxApp.exe --config_file my.json --test_time 30
    ```

    On Windows, MTL always raises each scheduler lcore thread with MMCSS
    ("Pro Audio" at critical priority), so run MTL only on the reserved
    CPUs. Give MTL one thread of each reserved core as its lcores. With no
    `--lcores` (RxTxApp) or `-lcores` (FFmpeg), MTL takes the lcores of
    `MTL_LCORES`, which are such a list; `run_test.ps1` uses it too. To run
    two processes, give each one a part of it (part 3). An lcore out of the
    scheduler CPUs shares its CPU with Windows threads, and two lcores on the
    two threads of one core make each other late: on a host with SMT, 16 4K
    RX streams on `--lcores 136-143` (4 cores) lost 14 % of the packets.
    `windows_setup.ps1 status` and **MTL status** give the lcores on the last
    lines.

**Start > MTL > MTL status** shows each Windows setting and the PCI address of
each NetUIO port. It marks a DSA device with `DSA`.

## 3. Performance

Measured on two E810 VFs in a Windows 11 VM: 10 st20p TX and 10 st20p RX
sessions of 2160p29.97 YUV 4:2:2 10-bit, with a format conversion on each
side (YUV422PLANAR10LE to RFC 4175 and back), 52 Gb/s TX and 52 Gb/s RX.
Each frame arrived. In a VM, also do the host steps of the
[VM guide](windows_vm.md).

1. **Run TX and RX in two processes, and put all the TX video sessions on
   one scheduler.** Each TX scheduler adds its own late visits, and in the
   tests the long stalls came only with TX and RX in one process.
   `--sch_session_quota N` sets the load of a scheduler in 1080p59 streams;
   give the total of the TX video streams (a 2160p29.97 stream counts 2, so
   10 of them need 20). Give each process its own lcores of `MTL_LCORES`
   (here a VM with no SMT), and start RX first:

    ```powershell
    RxTxApp.exe --config_file rx.json --lcores 25-31 --test_time 612
    RxTxApp.exe --config_file tx.json --lcores 24 --sch_session_quota 20 --test_time 600
    ```

    | Set-up, 10 min | `recalculate warmup` per min |
    | --- | --- |
    | One process, 2 TX schedulers | 881 |
    | TX and RX in two processes, 1 TX scheduler | 357 |

    The RX process runs longer than the TX process, so its fps verdict can
    say FAILED when each frame arrived. Compare the frame counts.

1. **Keep each lcore in the scheduler CPUs, and keep the other work off
   them.** In a demo, the lcores 8-11 with the scheduler CPUs 9-16 put the
   PTP lcore of MTL on CPU 8 with Windows threads, the interrupt of a new
   NIC was on an MTL CPU, and Windows Search and `UsoSvc` ran: the RX VM
   dropped up to 1 million packets in 2 s. With the lcores 9-12, the items
   `irq` and `updates` of `windows_setup.ps1`, Windows Search off and the
   CPU line of the VM guide, it dropped 2300 in 2 s on average. Run
   `windows_setup.ps1 apply -Items irq` after you add a device.

1. **Plan the Windows updates.** An update of the Defender security
   intelligence stopped the VM for 22 ms during a test, and the RX port
   dropped 333290 packets; a scan of Windows Update stopped it for 45 ms.
   The setup task `defender` (off by default) excludes the MTL folder,
   `C:\dpdk`, and `RxTxApp.exe`, `ffmpeg.exe`, `ffplay.exe` and `ffprobe.exe`
   of the MTL `bin` folder from the Defender scans: with no exclusion,
   Defender used 1.8 CPUs to scan the files that FFmpeg wrote, and the RX lost
   each stream. Setup does not stop the updates. Let them run outside
   the times when MTL sends streams. `Stop-Service` is not sufficient: a
   trigger starts the services again. For a long test, the item `updates` of
   `windows_setup.ps1` disables Windows Update (the services `wuauserv` and
   `UsoSvc`, and the policy `NoAutoUpdate`), and with it the Defender
   signature updates, and records the old values. The installer does it
   with the task `updates` (off by default). Put them back after
   the test:

    ```powershell
    .\windows_setup.ps1 apply -Items updates
    # the test
    .\windows_setup.ps1 undo -Items updates
    ```

1. **Give the EAL its memory at the start for many streams.** The EAL of
   Windows has no `--socket-mem`. Set `MTL_EAL_MEMORY_MB` to the memory in
   MB that the EAL reserves at the start (its option `-m`), for example
   `$env:MTL_EAL_MEMORY_MB = 16384` before RxTxApp or FFmpeg. With no
   variable, the EAL reserves memory as MTL asks for it.

1. **Do not start a long test just after a start of Windows.** In the first
   minutes the start-up work stopped all CPUs at one time for up to 4 ms.
   With TX and RX in two processes, the 10 min tests that started 5 to 17
   min after a start of Windows had 2 stalls of 0.08 to 45 ms each; the tests
   that started 40 and 62 min after a start had none.

These gave no change in the measurements: the Windows dynamic tick off
(`bcdedit /set disabledynamictick yes`), and no timer resolution request of
DPDK.

### Windows and the `recalculate warmup` lines

Windows is not a real-time operating system. It stops each CPU from time
to time for its own work, also a CPU that `ReservedCpuSets` keeps for MTL:

- The clock interrupt of Windows comes to each CPU, busy or idle. In the
  tests (a VM) Windows took about 530 clock interrupts each second on each
  CPU, and each one stopped a busy thread for 5 us or more. Windows has no
  setting that stops the clock interrupt on a CPU, as `nohz_full` does on
  Linux.
- Deferred procedure calls, interrupts between the CPUs, and the work of
  the Windows services, updates and start-up also take time on the CPUs.
- The Diagnostic Policy Service (DPS) reads the pool tag table of the
  kernel about each 16 minutes, two times. Each read stops each CPU for
  about 1 ms, and a TX scheduler then sends a frame up to 2 ms late. The
  `dps` item of `windows_setup.ps1` turns DPS off (the setup task `dps`,
  off by default).
- In a VM, the hypervisor adds its own stops (see the VM guide).

With the rate limit pacing, MTL sends pad packets before packet 0 of each
frame, so that the shaper of the NIC ends them at the time of packet 0. In
this short warm-up the scheduler thread must send each burst of pads in
time. When Windows stops the thread for more than about 2 us during a
burst, or so long between two bursts that the NIC sent all the queued pads,
MTL plans the rest of the pads from the real time, holds packet 0 until its
time when the pads can no longer end at it, and counts the event:
`TX_VIDEO_SESSION(m,s): transmitter recalculate warmup N`, with N the events
of the last 10 s.

The line is a notice, not an error: MTL does not send packet 0 before its
time, but a long stop can make it late. In the tests each frame arrived.

No set-up removes all of these lines on Windows. They come when a stop of
Windows falls into the warm-up of a frame, and MTL cannot stop the clock
interrupt of Windows. The steps of this part make the stops fewer, and make
fewer schedulers wait for them: for 10 streams of 2160p29.97 the events fell
from 881 to 357 per minute, for at most about 2 % of the frames.

Look into the cause when the number of lines grows, or when the RX side
loses packets or frames: check **MTL status** (`cpusets`, `irq`), the
Windows updates, the time since the start of Windows and, in a VM, the host
steps of the VM guide.

## 4. Troubleshooting

| Symptom | Fix |
| --- | --- |
| Setup tells "Secure Boot is on" | Turn off Secure Boot, then run setup again. |
| Setup shows no driver task | No EWDK found. Put the EWDK ISO in Downloads, then open **Start > MTL > MTL install drivers**. |
| `install_drivers.log`: "not on NetUIO: <PCI address> <device>" | Windows did not give NetUIO to that device. Open **Start > MTL > MTL install drivers** again. If the device stays, see its state in Device Manager. |
| MTL test: "The test needs two NetUIO ports" | Give NetUIO the device ID of each port (run setup again), or connect the second PF. |
| "MTL status": `build` is `error` | See `C:\ProgramData\MTL\drivers\build.log`. |
| "MTL status": a port is not `OK` after the restart | Test signing is off (the `testsign` item), or Secure Boot is on. |
| `RxTxApp.exe` is not found | Open a new PowerShell window after setup. |
| `VIRTCHNL_OP_CONFIG_TC_MAP` fails, or `rte_flow_create fail` on a VF | The host uses the in-tree `ice` driver. Use the out-of-tree driver (VM guide), or run with `--pacing_way tsc --rss_mode l3_l4`. |
| `arp_get_result ... timeout` | A unicast stream between two ports of one process. Give the MAC of the RX port (`--p_tx_dst_mac <MAC>`), or use a multicast address. |
| Millions of `pkts dropped: tmstamp outside OFO window`, but each frame arrives | A second sender uses the same multicast group and port. Give each sender its own group. |
