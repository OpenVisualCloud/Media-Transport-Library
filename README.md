# Media Transport Library

![Media Transport Library: send and receive live video, audio and ancillary data over IP networks, in software, on standard Intel Xeon servers and Ethernet NICs](doc/png/mtl-banner.svg)

> [!TIP]
> [Full Documentation](https://openvisualcloud.github.io/Media-Transport-Library/) for [Media Transport Library](https://openvisualcloud.github.io/Media-Transport-Library/).

[![License](https://img.shields.io/badge/license-BSD_3_Clause-stable.svg)](https://github.com/OpenVisualCloud/Media-Transport-Library/blob/main/LICENSE)
[![OpenSSF Scorecard](https://api.securityscorecards.dev/projects/github.com/OpenVisualCloud/Media-Transport-Library/badge)](https://securityscorecards.dev/viewer/?uri=github.com/OpenVisualCloud/Media-Transport-Library)
[![OpenSSF Best Practices](https://www.bestpractices.dev/projects/7351/badge)](https://www.bestpractices.dev/projects/7351)

[![Base build](https://github.com/OpenVisualCloud/Media-Transport-Library/actions/workflows/base_build.yml/badge.svg)](https://github.com/OpenVisualCloud/Media-Transport-Library/actions/workflows/base_build.yml)
[![Coverity Scan Build Status](https://scan.coverity.com/projects/30596/badge.svg)](https://scan.coverity.com/projects/media-transport-library)
[![PR check Status](https://github.com/OpenVisualCloud/Media-Transport-Library/actions/workflows/cicd-pr-check.yml/badge.svg)](https://github.com/OpenVisualCloud/Media-Transport-Library/actions/workflows/cicd-pr-check.yml)
[![Trivy Scan Status](https://github.com/OpenVisualCloud/Media-Transport-Library/actions/workflows/trivy.yml/badge.svg)](https://github.com/OpenVisualCloud/Media-Transport-Library/actions/workflows/trivy.yml)
[![Dependency Review](https://github.com/OpenVisualCloud/Media-Transport-Library/actions/workflows/dependency-review.yml/badge.svg)](https://github.com/OpenVisualCloud/Media-Transport-Library/actions/workflows/dependency-review.yml)

> [!IMPORTANT]  
> All Source code and features on the main branch are for the purpose of testing or evaluation and not production ready. Evaluated code is tagged with the corresponding release version.

## 1. Overview

The Media Transport Library(MTL) is a software based solution designed for high-throughput, low-latency transmission and reception of media data, and comes equipped with a built-in SMPTE ST 2110-compliant implementation for Professional Media over Managed IP Networks.

The Media Transport Library solves the strict timing challenges of transporting ST2110 compliant media streams using a software library and through IP networks. Instead of specialized hardware, this library leverages existing  commonly available CPU platforms with conventional NICs that incorporate rate limiting to meet the strict timing challenges in the SMPTE ST 2110 standard.

The demo below shows SMPTE ST 2022-7 seamless redundancy with the [MTL with MXL](ecosystem/MTL_with_MXL/README.md) bridge. MTL receives an ST 2110-20 stream over a primary and a redundant path on Intel E835 NICs, merges the two copies and hands the frames to the Media eXchange Layer (MXL) over RDMA.
While one path is cut or loses packets, or both paths drop different packets, the merged output keeps playing.

![ST 2022-7 seamless redundancy demo: the merged output keeps playing while the primary or the redundant path is cut or drops packets](doc/png/mtl-st2022-7-redundancy-demo.gif)

If you find value in our project, please consider giving it a star. Your support helps us grow and reach more people in the open-source community. Every star counts and is greatly appreciated.

### 1.1. Features

* Supported data path backend: DPDK PMD, native kernel socket, and AF_XDP with eBPF filter.
* Non-root run.
* Multi-process handling, allowing for up to 8 NICs per process.
* Virtualization support by SR-IOV.
* Built-in PTP protocol with hardware timestamp offload.
* FFMPEG plugin, OBS(Open Broadcaster Software) plugin.
* In addition to the native C/C++ API, it also offers bindings for [Python](python/README.md) and [Rust](rust/README.md).

#### 1.1.1. ST2110 features

* Narrow and wide pacing. Please see [compliance](doc/performance/compliance.md) page for the ST2110 narrow report on our software solution.
* ST2110-10, ST2110-20, ST2110-21, ST2110-30, ST2110-40, ST2022-7.
* 1080p, 1080i, 720p, 4k, 8k and others.
* FPS: 120, 119.88, 100, 60, 59.94, 50, 30, 29.97, 25, 24, 23.98.
* All video formats listed in ST2110-20, including YUV 4:2:2 10-bit and others, are supported.
* SIMD color space converter between big-endian and little-endian.
* ST2110-22 with encoder/decoder plugin interface.
* ST2022-6 by RTP passthrough interface.
* ST2110-20 RX timing compliance parser with hardware RX timestamp offload.

### 1.2. Architecture

The Media Transport Library leverages DPDK (Data Plane Development Kit) EAL (Environment Abstraction Layer including the memory and core management) to implement a highly efficient, real-time, and low-latency media transport solution. This software-based media transport stack enables deployment on edge and cloud environments using COTS hardware.

The library incorporates a virtual data path backend layer, designed to abstract various NIC implementation and provide a unified packet TX/RX interface to the upper network layer. It currently supports three types of NIC devices:

* DPDK Poll-Mode Drivers (PMDs): These drivers fully bypass the kernel's networking stack, utilizing the 'poll mode' driver. This approach provides direct hardware access, eliminates heavy user/kernel context switches, and avoids IRQ (Interrupt Request) switches. As a result, DPDK PMDs deliver ultra-low latency and high throughput, making them ideal for demanding networking applications.
* Native Linux Kernel Network Socket Stack: This option supports the full range of kernel ecosystems.
* AF_XDP with eBPF filter: AF_XDP represents a significant advancement in the Linux networking stack, striking a balance between raw performance and integration with the kernel's networking ecosystem. It's particularly valuable in scenarios where performance is critical, but a full kernel bypass solution like DPDK is not feasible or desired.

The library introduces a tasklet-based asynchronous scheduler that optimizes CPU resource utilization, facilitating integration with various packet processing units and accelerators.

Additionally, the packet pacing module offers support for various pacing algorithms, including RL (Rate Limit), which is partially hardware-offloaded, and TSC (timestamp Counter), which is fully software-based.

MTL also incorporates SIMD (Single Instruction, Multiple Data) for CSC (Color Space Format Conversion) of the big-endian and little-endian, DMA (Direct Memory Access), and plugin interfaces, enabling the creation of a comprehensive video production ecosystem.

For the detail design, please refer to [Design Guide](doc/design.md).

![Overall Architecture](doc/png/arch.svg)

### 1.3. Ethernet supported

MTL offers versatile Ethernet support, thanks to its compatibility with DPDK PMD, kernel socket, and AF_XDP backends.

For DPDK PMD support, you can refer to the DPDK PMD site <https://doc.dpdk.org/guides/nics/> for a comprehensive list of supported Ethernet hardware.

In cases where your NIC is not supported by DPDK, MTL provides a fallback option with kernel (Linux) socket transport support.

However, please note that our daily development and validation is primarily conducted on the Intel E810 and E830 series cards, so we can't guarantee the status for other network interface cards (NICs).

An important point to note is that narrow pacing of TX is only supported for the Intel E810 and E830 series together with DPDK PMD due to the rate limit feature. All other type of usage have to use TSC (Timestamp Counter) as the pacing source, which can only ensure a broad wide pacing.

### 1.4. Platform support matrix

This matrix shows the tests that continuous integration runs for each operating system.
It does not limit MTL to these operating systems.
MTL should build and run on other Linux systems that provide the required compiler, DPDK, and library dependencies.
A system without hardware validation is not known to be incompatible.

| Operating system | Container build | Unit tests | Bare-metal integration tests | Acceptance tests | Validation kernel |
| --- | --- | --- | --- | --- | --- |
| Ubuntu 22.04 LTS | Yes | Yes | Not run in CI | Not run in CI | Not applicable |
| Ubuntu 24.04 LTS | Yes | Yes | Yes, E810/E830/E835 | Yes, smoke and nightly suites | `6.8.0-137-generic` |
| Ubuntu 26.04 LTS | Yes | Yes | Not run in CI | Not run in CI | Not applicable |
| Rocky Linux 9 | Yes | Yes | Not run in CI | Not run in CI | Not applicable |
| Other Linux systems | Expected | Not run in CI | Not run in CI | Not run in CI | Not applicable |

The container build includes DPDK, MTL, sample applications, plugins, and the selected data path backends.
The unit tests run without a NIC or root access.
The bare-metal integration tests run the C++ gtest suite with physical NICs.
The hardware validation runs the end-to-end pytest suites with media traffic.

The Ubuntu 24.04 validation kernel value records the fleet state on September 18, 2026.
Kernel updates can change this value without changing the supported operating system.

## 2. Where to start

| I want to | Start here |
| --- | --- |
| try MTL now, without a network card | [Your first stream in 10 minutes](doc/guide/first_stream.md) |
| write a program that sends or receives | [Guide to the session API](doc/guide/README.md) |
| move an old program (`st20p_*`, `st20_*` and the like) | [From the old API](doc/guide/from_old_api.md) |
| find anything else | [Documentation Map](doc/README.md) |

Use the session API, `mtl_session.h`, for new programs. It is still marked experimental: build your program again with each release. The old API (`st20p_*`, `st20_*` and the like) [will be deprecated](doc/guide/from_old_api.md) in the next release.

With the session API a program sends video in a few lines:

```c
while (!stopped) {
  struct mtl_frame* frame;
  if (mtl_frame_acquire(tx, &frame, MTL_MS(100)) < 0) continue; /* a free frame */
  draw(frame);                                                  /* your picture */
  mtl_frame_submit(tx, frame, 0);                               /* send it */
  mtl_frame_release(frame);                                     /* give it back */
}
```

## 3. Build

On Ubuntu, one command builds and installs all parts, and sets up the host:

```bash
MTL_PORTS=auto ./script/mtl_install.sh --quickstart
```

The [Build Guide](doc/getting_started/build.md#quick-start-one-command) explains it, and has the single steps for other systems. For Windows see the [Windows Build Guide](doc/platforms/build_WIN.md). How to build the fuzz targets is in [tests/doc/fuzz/index.rst](tests/doc/fuzz/index.rst).

## 4. Run

| Where | Guide |
| --- | --- |
| Linux with a network card for DPDK | [Run Guide](doc/getting_started/run.md). The [NIC Driver Guide](doc/getting_started/nic_drivers.md) tells which driver each card uses |
| Linux with any network card, through the kernel | [Kernel socket guide](doc/experimental/kernel_socket.md) |
| Windows | [Run Guide on Windows](doc/platforms/run_WIN.md) |
| A virtual machine | [VM Guide](doc/platforms/vm.md), [Windows VM Guide](doc/platforms/vm_WIN.md) |
| AWS | [AWS Run Guide](doc/platforms/aws.md) |

## 5. Publication

MHV'23: A Real-time Media Transport Stack Based on Commercial Off-the-shelf Hardware. <https://dl.acm.org/doi/10.1145/3588444.3591002>

Whitepaper: Open Source Library Enables Real-Time Media over IP Networks. <https://www.intel.com/content/www/us/en/content-details/786203/open-source-library-enables-real-time-media-over-ip-networks.html>

2022 DPDK Userspace Summit: Real-time and low latency media transport stack based on DPDK. <https://www.youtube.com/watch?v=fiiOvHezpBs>

## 6. How to Contribute

We welcome community contributions to the Media Transport Library project. If you have any ideas or issues, please share them with us by using GitHub issues or opening a pull request.

### 6.1. Fork this repository

Before opening a pull request, please follow these steps:

1. [Fork](https://github.com/OpenVisualCloud/Media-Transport-Library/fork) this repository to your own space.
2. Create a new branch for your changes.
3. Make your changes and commit them.
4. Push your changes to your forked repository.
5. Open a pull request to the main repository.

If you do not want the main branch automatically synced to the upstream, please go to `Actions` and disable the `Upstream Sync` workflow.

### 6.2. Set up the checks once

```bash
./checkpatch.sh --bootstrap      # install pre-commit, the only prerequisite
./checkpatch.sh --install-hooks  # run the checks automatically on commit
```

`--bootstrap` uses pipx or `pip --user`. If your distribution marks its system
Python as externally managed (Fedora, Arch, Debian 12+ and others), it prints the
package to install instead; the same list is in
[doc/development/coding_standard.md §6](doc/development/coding_standard.md#6-platforms), together with the
Windows and macOS routes.

### 6.3. Coding style

Every language in this repository is checked by one command, and it is the same
command the git hooks and CI run:

```bash
./checkpatch.sh                  # verify every tracked file
./checkpatch.sh --staged         # verify what you are about to commit
./format-coding.sh               # apply every autofix
```

You do not need clang-format, shfmt, shellcheck, Node.js or any other linter on
your `PATH`. `pre-commit` installs the pinned version of each tool itself, which
is also what stops a different locally-installed version from silently
reformatting hundreds of unrelated files.

[doc/development/coding_standard.md](doc/development/coding_standard.md) is the reference: the rules, which
check runs where, and how to change one.

### 6.4. Before you open a pull request

1. `./format-coding.sh` and then `./checkpatch.sh`, until it reports `clean`.
2. If you touched code: `./build.sh` succeeds, `./build.sh unit` passes, and a
   test covers the change at the cheapest tier that can catch it --
   [unit](tests/unit) needs no NIC, [integration](tests/integration_tests) needs
   VFs, [acceptance](tests/acceptance) is end-to-end.
3. Write the commit message as
   [Conventional Commits](https://www.conventionalcommits.org/en/v1.0.0/) with a
   capitalized type: `Fix: ...`, `Add: ...`, `Docs: ...`. The full list is in
   [doc/development/coding_standard.md §7](doc/development/coding_standard.md#7-commit-messages).
