# mtl-ptp-shared-memory-pub

The host side of `MTL_FLAG_PTP_SHARED_MEMORY`. It reads the PHC of a PF that ptp4l keeps
on the grandmaster. It writes the PTP time for the TSC of each VM into the
ivshmem page of that VM. MTL in the VM reads the page, as section 5.4.3 of
doc/design.md tells. The page layout comes from `lib/src/mt_ptp_shared_memory.h`, so the
writer and the reader use one definition.

## Build

```bash
meson setup build && meson compile -C build
sudo meson install -C build     # installs /usr/local/sbin/mtl-ptp-shared-memory-pub
```

## Prepare the host

1. Run ptp4l on the PF, as a slave of the grandmaster. The PHC holds TAI.
2. Give each VM an ivshmem-plain device on the page file of the VM. For a
   Proxmox VM 191, add this line to `/etc/pve/qemu-server/191.conf`:

   ```text
   args: -object memory-backend-file,id=mtlptp,share=on,mem-path=/dev/shm/mtl-ptp-vm191,size=1M -device ivshmem-plain,memdev=mtlptp
   ```

3. Mount debugfs (`/sys/kernel/debug`). The tool reads the TSC offset and the
   TSC scaling of each VM there.

## Run

```bash
sudo mtl-ptp-shared-memory-pub -d 0 -s /var/run/ptp4l ens35f0np0 191 192
```

- `-d`: the PTP domain of ptp4l. The default is 0.
- `-s`: the UNIX socket of ptp4l, for pmc. The default is `/var/run/ptp4l`.
- `-i`: the time between two writes, in ms, 1 to 100. The default is 20.
- Then the PF interface and the Proxmox ID of each VM, 16 VMs at most.

`mtl-ptp-shared-memory-pub.service` is a sample systemd unit. Put `CPUAffinity` on a host
CPU that no VM uses. The unit runs the tool as SCHED_FIFO, so a busy host does
not delay a write.

In the VM, give MTL `MTL_FLAG_PTP_SHARED_MEMORY` (FFmpeg: `-ptp_shared_memory 1`). On Windows, run
`install_drivers.ps1 apply -Ivshmem` first.

## What it writes

- **The time:** each write takes the closest of 16 pairs of TSC and PHC reads.
  An alpha-beta tracker follows the PHC over the TSC. `ptp_ns` and `guest_tsc`
  are one point of the tracker, and `ns_per_tsc` is its rate. A PHC step of
  more than 100 us restarts the tracker.
- **The TSC of the VM:** `guest_tsc` is the host TSC with the KVM TSC scaling
  and offset of vcpu 0 of the VM, and `ns_per_tsc` is for the TSC of the VM. The
  tool reads them again each second, and after a restart of the VM.
- **The page of a VM that does not run:** the page has no valid header, so
  MTL refuses it at `mtl_init`.
- **The seqlock:** the tool makes `seq` odd, writes the page, and then makes
  `seq` even. A restart goes on from the `seq` of the page.
- **The state of ptp4l**, from pmc once each second: `gm_offset_ns`,
  `path_delay_ns`, `gm_id`, `utc_offset`, `domain`. `locked` is 1 when ptp4l is
  a slave with an offset below 100 us and the tracker has converged.

Only root can read and write the page files (mode 0600). QEMU of Proxmox runs
as root. QEMU maps the page file that it finds, so the tool does not open a
symbolic link, a file of another user, a file that other users can write, or a
file with a second hard link, and it stops with an error.

The sample unit lets the tool write only `/dev/shm` and `/run` (the socket of
pmc), and read only the PTP devices of `/dev`.
