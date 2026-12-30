# Your First Stream in 10 Minutes

After this page you have built MTL, and two programs on your computer send and receive video.
You need no network card and no special driver.

![TxVideoSessionSample sends 1080p50 video to RxVideoSessionSample, through kernel:lo, the network inside the computer.](../png/guide/first_stream.svg)

## What You Need

- Linux on an x86 computer with 4 CPUs or more. The commands were tried on Ubuntu 24.04.
- About 2 GB of disk and 4 GB of free memory.
- `sudo` for two steps: to install packages, and to reserve memory. All other steps run as an ordinary user.

## 1. Get MTL and the Build Packages

```bash
git clone https://github.com/OpenVisualCloud/Media-Transport-Library.git
cd Media-Transport-Library
./script/mtl_install_dependencies.sh
```

The script asks for your password, because it installs packages. It works on Ubuntu. For other
systems see [the list of packages](../getting_started/build.md#2-install-the-build-packages).

Stay in this directory for all steps.

## 2. Build

```bash
export MTL_INSTALL_PREFIX=$PWD/.local_install/mtl
./script/mtl_build_dpdk.sh
./build.sh
```

The first line keeps everything inside this directory, so no `sudo` is needed. Set it again in each
new terminal in which you build. DPDK is the library that MTL uses for memory and network cards.

On 4 CPUs the second line takes about 5 minutes, and the third one about 1 minute. It worked if this
prints two names:

```bash
ls build/app/*xVideoSessionSample
```

```text
build/app/RxVideoSessionSample
build/app/TxVideoSessionSample
```

## 3. Reserve Memory

MTL keeps its frames in huge pages. These are blocks of 2 MB that Linux sets aside. This line
reserves 4 GB until the next restart:

```bash
sudo sysctl -w vm.nr_hugepages=2048
```

```text
vm.nr_hugepages = 2048
```

A smaller number means that Linux found no more free memory. Close some programs, and try again.

## 4. Receive

Open a terminal in the same directory and start the receiver:

```bash
taskset -c 0,1 ./build/app/RxVideoSessionSample
```

`taskset -c 0,1` gives it the CPUs 0 and 1. MTL looks at the network all the time, so one CPU is
always busy. Two programs of MTL must not share it. MTL looks for a free one itself, but so it is sure.

After some warnings, which are explained [below](#the-warnings), it waits:

```text
no frame for a second
no frame for a second
```

## 5. Send

Open a second terminal in the same directory:

```bash
taskset -c 2,3 ./build/app/TxVideoSessionSample
```

Now the receiver prints one line each second. It is a grey picture that gets brighter:

```text
1 complete, 0 damaged, brightness 64
51 complete, 0 damaged, brightness 114
101 complete, 0 damaged, brightness 164
```

This is 1080p50 video with 10 bit, about 2.1 Gb/s, in standard ST 2110-20 packets.

## 6. Stop

Press Ctrl-C in the terminal of the sender, then in that of the receiver:

```text
246 frames submitted
```

```text
246 complete, 0 damaged
leg 0: 1012290 packets, 0 missing
```

Your numbers will differ. If the two numbers of frames are the same, nothing was lost. A damaged frame now and then means
that the computer was busy: see [If it does not work](#if-it-does-not-work).

## The Warnings

MTL writes what it finds unusual to the terminal. These are normal here:

| Text | Meaning |
| --- | --- |
| `No free 1048576 kB hugepages reported` | There are no huge pages of 1 GB. Those of 2 MB are enough |
| `connect to manager fail, assume single instance mode` | The service MtlManager does not run. It gives each program its CPUs, and `taskset` does it here |
| `open json file kahawai.json fail`, `st_plugin_register, dlopen ... fail` | An optional codec is not there |
| `rcvbuf ... in force but 4194304 asked` | Linux gives a small buffer to the receiver. If frames are damaged: `sudo sysctl -w net.core.rmem_max=4194304` |
| `performance may limited as possible across numa access` | The CPU and the port are on different processors of the computer |
| `lead ... frames fall behind` | The CPU was busy for a moment. Once at the end it means nothing |
| `sch_stop(0), not started` | Comes at the end, and means nothing |

## If It Does Not Work

| You see | Do this |
| --- | --- |
| `open: MTL did not start. The log says: ... no available lcore` | The program has only one CPU. Give it two with `taskset -c 0,1` |
| The same, and before it `processes can share lcores` | DPDK was built for fewer CPUs than you have. Build both here: `./script/mtl_build_dpdk.sh -f`, then `./build.sh` |
| `open: MTL did not start.` and something about memory | Do step 3 again. `grep HugePages_Free /proc/meminfo` shows what is free |
| `no frame for a second` does not end | Start the sender too, and look at its terminal |
| Many frames are damaged | 1. Another program uses these CPUs: take others with `taskset`. 2. The receive buffer of Linux is small: `sudo sysctl -w net.core.rmem_max=4194304` |
| `libmtl.so: cannot open shared object file` | Do step 2 again, in the same directory |

More: [Errors and numbers](errors.md).

## With a Real Network Card

The program is the same, only the name of the port changes:

```bash
./build/app/TxVideoSessionSample "0000:af:01.0=192.168.85.60/24"
```

The card must be set up for MTL first: see the [Build Guide](../getting_started/build.md) and the
[Run Guide](../getting_started/run.md). `kernel:eth0` works with any card without a setup. But then
Linux sends the packets, and not at the exact times of ST 2110-21.

**Two computers.** Start the receiver on one and the sender on the other. If `no frame for a second` does not end, check:

- Each port has an address of its own in the same network: here 192.168.85.60 and 192.168.85.80. The group 239.168.85.20 is the same on both.
- Both are in the same VLAN. If the switch has IGMP snooping, it also needs a querier.
- Only with `kernel:` ports: the firewall of the receiver lets UDP port 20000 in.
- PTP runs on both, if streams of both must fit together: see [Time](time.md#which-clock).

**Next:** [How it works](how_it_works.md), or look at the program:
[`tx_video.c`](../../app/sample/session/tx_video.c), 90 lines.
