# NIC Driver Guide

`./script/mtl_install.sh --quickstart` of the [Build Guide](build.md#quick-start-one-command) installs the driver of each NIC below, and it builds the E810 and E830 driver again for each new kernel. You need this page only in the cases of [section 2](#2-when-you-must-act).

## 1. The Drivers

| NIC | Kernel driver | How the script installs it |
| --- | --- | --- |
| Intel® E810, E830 | `ice` 2.7.6, from Intel, built from source | `./script/mtl_build_drivers.sh --driver ice` downloads, builds, installs and loads it, with its DDP package, and adds a kernel hook that builds it for each new kernel |
| Intel® E610, X540, X550 | `ixgbe` of the kernel | `--driver ixgbe` installs the module package of the running kernel when it has no `ixgbe` |
| Intel® I225, I226 | `igc` of the kernel | `--driver igc`, the same. See also the [I226-V Guide](i226.md) |
| Other | See the guide of the NIC on the [DPDK site](http://doc.dpdk.org/guides/nics/overview.html) | |

`./script/mtl_build_drivers.sh` with no option installs all three. It does nothing for a driver that is already installed; `--force` builds `ice` again.

The `ice` of the kernel (the in-tree driver) is not sufficient for MTL.
Before Linux 6.13 it gives a VF no rate limiter.
From 6.13 it has VF queue rate limits, but it has no handler for `VIRTCHNL_OP_CONFIG_QUEUE_TC_MAP`, which the iavf PMD sends to apply them, it keeps the 15 KB default burst size, and it has no `rss_lut_vf_attr`, so a VF gets at most 16 queue pairs.
MTL then uses TSC pacing, not rate-limit pacing, and logs `fallback to tsc as rl init fail`.
The other two NICs use the PF with the DPDK PMD, so the driver of the kernel only shows the port and its link before DPDK takes it.

## 2. When You Must Act

| Case | What to do |
| --- | --- |
| You want to check the E810 or E830 driver | [2.1](#21-check-the-e810-and-e830-driver) |
| A kernel update failed to build `ice` (the boot log or `/var/log/mtl-ice-<kernel>.log` tells) | Install the headers of the new kernel, then `./script/mtl_build_drivers.sh --driver ice` |
| The DDP package is older than 1.3.35.0 | [2.2](#22-the-ddp-package) |
| The NIC firmware (NVM) is old | [2.3](#23-update-the-firmware) |
| RHEL, CentOS Stream or Rocky Linux | [2.4](#24-rhel-centos-stream-and-rocky-linux) |
| Debian, or another distribution | [2.5](#25-other-distributions) |
| The host must keep a driver before 2.7.6 | [2.6](#26-a-driver-before-276) |

A driver install or reload removes the VFs of each E800-series PF. Stop each application that uses them first. `mtl-ports.service` of the host setup makes them again at the next boot, or now with `sudo systemctl restart mtl-ports.service`.

### 2.1. Check the E810 and E830 Driver

Replace `enp175s0f0` with the interface name of your E810 or E830 port:

```bash
ethtool -i enp175s0f0 | head -3
```

```text
driver: ice
version: 2.7.6
firmware-version: 4.91 0x800214af 1.3909.0
```

| `version` | Meaning |
| --- | --- |
| `2.7.6` | The verified driver. |
| Later than `2.7.6` | A later Intel release. MTL works with it, but we did not verify it. |
| `Kahawai_<version>` | A release before 2.7.6 with the patches of MTL, see [2.6](#26-a-driver-before-276). |
| Before `2.7.6`, with no `Kahawai_` | No rate limiter for the VFs: run `./script/mtl_build_drivers.sh --driver ice`. |
| A kernel release, for example `6.8.0-87-generic` | The in-tree driver: run `./script/mtl_build_drivers.sh --driver ice`. |

### 2.2. The DDP Package

MTL needs DDP version 1.3.35.0 or later. The driver of section 1 installs a newer one. `devlink` shows it as `fw.app` of the PF:

```bash
devlink dev info pci/0000:af:00.0 | grep fw.app
```

An older package stays only when an old package overrides the new one. Install the package of the driver source tree again: from the top of the tree (`./script/mtl_build_drivers.sh --driver ice --build-only` gives it in `script/ice-2.7.6`):

```bash
sudo mtl_nicctl disable_vf 0000:af:00.0          # for each E800-series PF
sudo rmmod irdma
DDP_PKG=$(ls ddp/ice-*.pkg)
sudo mkdir -p /lib/firmware/updates/intel/ice/ddp
sudo cp "${DDP_PKG}" /lib/firmware/updates/intel/ice/ddp/
sudo ln -sf "$(basename "${DDP_PKG}")" /lib/firmware/updates/intel/ice/ddp/ice.pkg
sudo rmmod ice && sudo modprobe ice
sudo update-initramfs -u -k "$(uname -r)"        # RHEL: sudo dracut --force --kver "$(uname -r)"
```

A device-specific `ice-<serial>.pkg` in that folder overrides the `ice.pkg` link. If `fw.app` still shows the old version, read `sudo dmesg | tail` for an `ice` message.

### 2.3. Update the Firmware

Do this one time for each adapter. Download the [Intel Ethernet Adapter Complete Driver Pack](https://downloadcenter.intel.com/download/22283/Intel-Ethernet-Adapter-CompleteDriver-Pack), unpack the NVM update package of your adapter (`NVMUpdatePackage/E810/E810_NVMUpdatePackage_v<version>_Linux.tar.gz`, or `E830`), and run the update tool in its `Linux_x64` folder:

```bash
sudo ./nvmupdate64e
```

The `firmware-version` line of `ethtool -i` then shows the new version.

### 2.4. RHEL, CentOS Stream and Rocky Linux

The driver source makes an RPM package for the running kernel. Run it from the top of the MTL source tree:

```bash
sudo dnf install gcc make tar gzip wget rpm-build kernel-rpm-macros kernel-abi-stablelists elfutils-libelf-devel "kernel-devel-$(uname -r)"
. ./versions.env
wget "https://downloadmirror.intel.com/${ICE_DMID}/ice-${ICE_VER}.tar.gz"
rpmbuild -tb "ice-${ICE_VER}.tar.gz"
sudo dnf localinstall ~/rpmbuild/RPMS/x86_64/ice-${ICE_VER}-1.x86_64.rpm
sudo rmmod irdma 2>/dev/null; sudo rmmod ice; sudo modprobe ice
```

The package installs the DDP package too. Build the package again after a kernel update.

### 2.5. Other Distributions

On Debian, `mtl_install_dependencies.sh` stops: install the build tools and the headers with `sudo apt-get install gcc make tar gzip wget "linux-headers-$(uname -r)"`, then run `./script/mtl_build_drivers.sh`. The driver does not build for the Debian cloud kernel (`-cloud-amd64`), which has no hwmon: use the kernel of `linux-image-amd64`.

On another distribution, install the same tools and headers, then build by hand:

```bash
. ./versions.env
wget "https://downloadmirror.intel.com/${ICE_DMID}/ice-${ICE_VER}.tar.gz"
tar xzf "ice-${ICE_VER}.tar.gz" && cd "ice-${ICE_VER}/src"
make && sudo make install
sudo rmmod irdma 2>/dev/null; sudo rmmod ice; sudo modprobe ice
```

`make install` installs the module and the DDP package, and refreshes the boot image. The source is also the tag `v<version>` of [intel/ethernet-linux-ice](https://github.com/intel/ethernet-linux-ice).

### 2.6. A Driver Before 2.7.6

A version before 2.7.6 needs the rate limit patches of MTL, one folder for each version in [patches/ice_drv](../../patches/ice_drv/). The script applies them:

```bash
./script/mtl_build_drivers.sh --driver ice --ice-version <version> --ice-download-id <id>
```

`<id>` is the number in the Intel download URL of that version; without it, the script downloads the source from GitHub. A patched driver shows `Kahawai_<version>`.

For a build error, a module that does not unload, or missing headers, see [Driver Problems](troubleshooting.md#2-driver-problems).
