# Build Guide

> You have no network card for MTL, or want to try it first? [Your first stream](../guide/first_stream.md) builds MTL inside one directory, and needs no setup of the host.

This guide builds and installs the Media Transport Library (MTL) on Linux, and sets up the host to run it. On Ubuntu, one command does it: see the [Quick Start](#quick-start-one-command). On another distribution, or to do each step yourself, see [Step by Step](#step-by-step). For Windows, see the [Windows Build Guide](../platforms/build_WIN.md).

## Quick Start: One Command

### Before You Start

1. In the BIOS, turn on VT-d (Intel) or AMD-Vi (AMD), and SR-IOV for an E810 or E830. In a VM, the hypervisor must give a virtual IOMMU and pass the NIC or its VF through. This is the one step that no script can do.
2. Use Ubuntu 22.04, 24.04 or 26.04. For another distribution, see [Step by Step](#step-by-step).
3. Know which NIC ports MTL gets. `MTL_PORTS=auto` takes each Intel port that the host does not use (no IP address, no default route, not in a bridge or a bond). To give the ports yourself, find their PCI addresses with `lspci -D | grep -i ethernet`, and never give the port of your SSH connection.

### Install and Set Up the Host

```bash
sudo apt-get install -y git
git clone https://github.com/OpenVisualCloud/Media-Transport-Library.git
cd Media-Transport-Library
MTL_PORTS=auto ./script/mtl_install.sh --quickstart     # or MTL_PORTS=0000:af:00.0,0000:af:00.1
sudo reboot                                             # only when the script tells you to
```

The script asks for your `sudo` password, and then:

1. installs the build packages;
2. builds DPDK with the MTL patches, and installs it into `/usr/local`;
3. installs the kernel driver of each supported NIC: `ice` 2.7.6 for the Intel® E810 and E830, built from source and loaded, and the drivers of the kernel for the others: `igc` for the I225 and I226, and `ixgbe` for the E610, X540 and X550. A kernel update builds `ice` again by itself;
4. builds MTL, the sample applications, RxTxApp and the MtlManager, and installs them into `/usr/local`;
5. sets up the host (`mtl_host_setup`): the IOMMU on the kernel command-line, VFIO access for your user, hugepages, the NIC ports on the DPDK PMD (an E810 or E830 port gets 6 VFs) and the MtlManager service. Each boot does it again.

It tells you to reboot when it changed the kernel command-line. After the reboot, the host is ready. Check it:

```bash
mtl_host_setup --check
```

The [Run Guide](run.md#1-the-host-setup) tells what the setup did, and how to add a port later.

### Send a First Stream

The samples need no input file. With two of the ports that `mtl_host_setup --check` shows, for example two VFs:

```bash
./build/app/RxVideoSessionSample "0000:af:01.1=192.168.85.80/24" &
./build/app/TxVideoSessionSample "0000:af:01.0=192.168.85.60/24"
```

The receiver prints a line each second, for example `ok: 50.0 of 50 frames/s, 2.178 Gb/s`. Stop the sender with Ctrl+C, then type `fg` and stop the receiver. [Recipes](../guide/recipes.md) has more programs. To send with many options, see [Run the Sample Application](run.md#7-run-the-sample-application).

### Common Options

Put an option before the command:

```bash
ECOSYSTEM_BUILD_AND_INSTALL_FFMPEG_PLUGIN=1 MTL_PORTS=auto ./script/mtl_install.sh --quickstart
```

| Option | What it does |
| --- | --- |
| `MTL_PORTS=0000:af:00.0,0000:af:00.1` | The NIC ports for MTL, or `auto`. `0000:af:00.0:4` gives an E810 or E830 PF 4 VFs, not 6. Without it, the setup gives MTL no port; add one later with `mtl_host_setup --port` |
| `ECOSYSTEM_BUILD_AND_INSTALL_FFMPEG_PLUGIN=1` | Also builds FFmpeg with the MTL input and output devices |
| `ECOSYSTEM_BUILD_AND_INSTALL_GSTREAMER_PLUGIN=1` | Also builds the MTL GStreamer plugins |
| `PLUGIN_BUILD_AND_INSTALL_JPEGXS=1` | Also builds SVT JPEG XS and its ST 2110-22 plugin |
| `SETUP_BUILD_AND_INSTALL_EBPF_XDP=1` | Also builds the AF_XDP backend (experimental) |
| `MTL_HUGEPAGES=4096` | More hugepages of 2 MiB than the 2048 of the setup |
| `SETUP_BUILD_AND_INSTALL_DRIVERS=0` | Installs no NIC driver. Use it on a host with Secure Boot, where the kernel refuses the `ice` module that the script builds, and in a container |
| `SETUP_HOST=0` | Builds only, and changes no host setting. Use it in a container, or to set up the host later with `mtl_host_setup` |
| `MTL_INSTALL_PREFIX=$PWD/.local_install/mtl` | Installs into `.local_install` instead of `/usr/local`, with no `sudo`, see [Install into a Predefined Directory](build_advanced.md#1-install-into-a-predefined-directory) |

`./script/mtl_install.sh --quickstart --dry-run` shows the steps and changes nothing.
`./script/mtl_install.sh -h` gives all the options. The [one-command install guide](../../script/README.md#set-up-a-host-with-one-command-mtl_installsh) tells how to keep your options in a file for the next host.

If a step fails, the script stops, and the steps before it stay installed. Fix the cause, then run the same command again. See [Build Problems](troubleshooting.md#1-build-problems).

## Step by Step

Do the steps in this order:

1. [Get the source code](#1-get-the-source-code).
2. [Install the build packages](#2-install-the-build-packages).
3. [Build and install DPDK](#3-build-and-install-dpdk). MTL uses DPDK for the CPU, memory and NIC queues, so DPDK comes first.
4. [Build and install MTL and the sample applications](#4-build-and-install-mtl-and-the-sample-applications).
5. [Check the build](#5-check-the-build).

Then set up the NIC driver and run a sample: see [Next Steps](#next-steps).

Step 2 is different for each distribution: the script of step 2 runs on Ubuntu only. Steps 3 to 5 are the same on Ubuntu, Debian, CentOS Stream, RHEL 9, Rocky Linux and Arch Linux.

## 1. Get the Source Code

```bash
sudo apt-get install -y git         # a fresh Ubuntu may not have it
git clone https://github.com/OpenVisualCloud/Media-Transport-Library.git
cd Media-Transport-Library
export mtl_source_code=${PWD}
```

Do all the next steps from this folder. The guides use `$mtl_source_code` for it.

## 2. Install the Build Packages

### Ubuntu

```bash
./script/mtl_install_dependencies.sh
```

The script installs the packages of the Debian section below with `sudo`, and some tools that the other scripts use.

### Debian

The script of the Ubuntu section stops on Debian. Install the packages yourself:

```bash
sudo apt-get update
sudo apt-get install git gcc make meson ninja-build python3 python3-pyelftools pkg-config libnuma-dev libjson-c-dev libpcap-dev libgtest-dev libgmock-dev libssl-dev systemtap-sdt-dev llvm clang libsdl2-dev libsdl2-ttf-dev patch unzip wget
sudo apt-get install --no-install-recommends libc6-dev-i386
```

Use the distribution packages of `meson`, `ninja` and `pyelftools`, not `pip`: newer releases block `pip` installs into the system Python (PEP 668), and a `pip install --user meson` breaks `sudo ninja install` (see [Troubleshooting 1.6](troubleshooting.md#16-meson-refuses-the-build-directory)).
The SDL2 packages give RxTxApp a display. Without them, MTL builds with no display.

### CentOS Stream, RHEL, Rocky Linux and Arch Linux

Install the packages of your distribution, as [Packages for Other Distributions](build_advanced.md#3-packages-for-other-distributions) shows. Then continue with step 3.

## 3. Build and Install DPDK

```bash
./script/mtl_build_dpdk.sh
```

The script downloads the DPDK version in `versions.env`, applies the MTL patches of `patches/dpdk/`, builds DPDK, and installs it into `/usr/local` with `sudo`.
It does nothing when that version is already installed. Use `-f` to build it again.

To do the same steps by hand, or to change the build options of DPDK, see [Build DPDK by Hand](build_advanced.md#2-build-dpdk-by-hand).

## 4. Build and Install MTL and the Sample Applications

```bash
./build.sh
sudo ldconfig
```

`build.sh` builds and installs the library, the sample applications of `app/`, RxTxApp, the MtlManager service and the sample plugins.
`sudo ldconfig` lets the runtime linker find the new DPDK and MTL libraries in `/usr/local`.
Without it, an application fails to start with an error such as `libmtl.so: cannot open shared object file`.

## 5. Check the Build

```bash
pkg-config --modversion mtl           # the MTL version, for example 26.09.0
pkg-config --modversion libdpdk       # the DPDK version of versions.env
ls ./tests/tools/RxTxApp/build/RxTxApp ./build/app/
```

If `pkg-config` does not find `mtl` or `libdpdk`, or a step fails, see [Build Problems](troubleshooting.md#1-build-problems).

## More Build Options

The [Advanced Build Guide](build_advanced.md) holds the options that the steps above do not need:

* install into a directory of your choice instead of `/usr/local`;
* build DPDK by hand, or with a different number of lcores;
* the packages of CentOS Stream, RHEL 9 and Arch Linux;
* optional components: the E810/E830 driver, the AF_XDP backend, the plugins, FFmpeg, GStreamer, OBS and the Python binding;
* build with clang, build a portable package, and the compiler hardening options.

## Next Steps

1. Set up the host and run a sample application: [Run Guide](run.md). The Quick Start did the host setup already.
2. The [NIC Driver Guide](nic_drivers.md) tells which driver each NIC uses, and the few cases where you must act. For an Intel I226-V, see the [I226-V Guide](i226.md).
