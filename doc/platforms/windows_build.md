# Build guide for Windows

Build MTL from the source with MSYS2 UCRT64, the DPDK version of
`versions.env`, and the MTL patches. To use MTL with no build, install it: see
the [run guide](windows_run.md).

Tested on Windows 11 Pro (build 26300) with MinGW GCC 16.2 and DPDK 26.07.

## 1. Install MSYS2

1. In PowerShell:

    ```powershell
    $ProgressPreference = 'SilentlyContinue'
    Invoke-WebRequest https://repo.msys2.org/distrib/msys2-x86_64-latest.sfx.exe -OutFile msys2.sfx.exe
    .\msys2.sfx.exe -y -oC:\
    ```

1. Open the UCRT64 shell (`C:\msys64\ucrt64.exe`). Do all the next steps in
   this shell.

    On the first start, MSYS2 refreshes its keys. With no direct internet
    access this waits for minutes. Push Ctrl+C: the keys are already there.

    A script that sets up MSYS2 with no window (`bash -lc`) gets no pacman
    keyring at the first start, and `pacman -Syuu` then gives "Public keyring
    not found". Such a script must first run:

    ```bash
    pacman-key --init
    pacman-key --populate msys2
    ```

    In Windows PowerShell 5.1 with `$ErrorActionPreference = 'Stop'`, each
    stderr line of a native program with `2>&1` stops the script: use
    `Continue` for the calls of `bash` and `pacman`.

1. Behind a proxy, set it for MSYS2. MSYS2 does not use the proxy settings of
   Windows:

    ```bash
    echo 'export http_proxy=http://<proxy>:<port> https_proxy=http://<proxy>:<port>' > /etc/profile.d/proxy.sh
    . /etc/profile.d/proxy.sh
    ```

1. Update MSYS2. The first update can close the shell. Then open it again and
   run the update again:

    ```bash
    pacman -Syuu
    ```

1. Install the tools:

    ```bash
    pacman -S --needed git pactoys unzip
    pacboy -S --needed dlfcn:p gcc:p gtest:p json-c:p libpcap:p meson:p \
        mman-win32:p ninja:p pkgconf:p python-pyelftools:p
    ```

1. Install the npcap SDK:

    ```bash
    curl -LO https://npcap.com/dist/npcap-sdk-1.16.zip
    unzip -d npcap-sdk-1.16 npcap-sdk-1.16.zip
    cp -r npcap-sdk-1.16/lib/x64/. "$MSYSTEM_PREFIX/lib"
    ```

## 2. Build DPDK

MTL reads the DPDK source in `<MTL>/dpdk`. `git am` makes commits, so git
needs a name and an email address.

```bash
mkdir -p /c/mtl && cd /c/mtl
git clone https://github.com/OpenVisualCloud/Media-Transport-Library.git
cd Media-Transport-Library
MTL_PATH="$PWD"
. ./versions.env
git clone -b "v${DPDK_VER}" https://github.com/DPDK/dpdk.git

git config --global user.name "<name>"
git config --global user.email "<email>"
cd dpdk
git am "$MTL_PATH"/patches/dpdk/"${DPDK_VER}"/*.patch
git am "$MTL_PATH"/patches/dpdk/"${DPDK_VER}"/windows/*.patch

meson setup -Dplatform=generic -Dmax_lcores=256 build
meson compile -C build
meson install -C build
```

`-Dplatform=generic` makes a DPDK for each x86-64 CPU, not only for the CPU of
this machine. The installer of part 4 needs it.

The MTL clone warns that `RxTxApp.py` and `rxtxapp.py` collide. NTFS does
not tell upper case from lower case. The build does not use these files.

The Windows patches of DPDK 26.07:

| Patch | What it does |
| --- | --- |
| 0001 | MinGW build and run fixes, `ice.pkg` from `C:\dpdk\lib`, the timer resolution |
| 0002 | Builds the static libraries only. MinGW GCC 15 and later cannot share `rte_errno` between DLLs. |
| 0003 | Does not install `sched.h` over the `sched.h` of MinGW |
| 0004 | Fixes a crash in `rte_eal_alarm_cancel()` |
| 0005 | Lets the iavf VF read its admin queue on Windows. Without it, each VF command times out. |
| 0006 | Resets a VF that a killed process left active, so the next start works with no device restart |
| 0007 | Fixes a crash when a timer of a cancelled alarm has already expired. MTL PTP cancels an alarm at each Sync, so without it a process with `--ptp` stops in minutes. |
| 0008 | Keeps `ice` PF IRQ0 and `INTENA` masked without an interrupt handler, while keeping `WB_ON_ITR` active for Rx descriptor write-back. Without it, a PF freezes Windows on a shared legacy IRQ. |
| 0009 | Stops the Windows EAL CPU map at `RTE_MAX_LCORE`. Without it, a host with more CPUs than `max_lcores` overwrites static memory and crashes in `rte_eal_init()`. |
| 0010 | Reads the Windows ABI `GroupCount` of each NUMA node in MinGW builds. Without it, DPDK misses CPUs on a multi-group host. |
| 0011 | Cancels the timer of a cancelled alarm in the interrupt thread. Without it, a process with `--ptp` can stop with an access violation in the interrupt thread. |

## 3. Build MTL

```bash
cd "$MTL_PATH"
./build.sh release
```

`libmtl.dll` needs `wpcap.dll`, the runtime of npcap. Install npcap, or, if
you do not capture packets, copy the libpcap of MSYS2:

```bash
cp "$MSYSTEM_PREFIX/bin/libpcap.dll" "$MSYSTEM_PREFIX/bin/wpcap.dll"
```

To run the unit tests (no NIC needed):

```bash
./build.sh unit
```

## 4. Install your build

Make the installer of your build, and install MTL with it.

1. Install Inno Setup 6 from <https://jrsoftware.org/isdl.php>.

1. Make the installer in the UCRT64 shell. It takes the release build that
   `build.sh` installed:

    ```bash
    windows/scripts/package.sh
    ```

1. Do the [run guide](windows_run.md) with
   `build_installer\mtl-<version>-win64-setup.exe`.

The installer runs the scripts of `windows/scripts`. You can also run each
script yourself in PowerShell as administrator, with `status`, `apply` or
`undo`. The CI workflow "Windows build and installer" makes the same
installer on each run, and also the one of part 5.

## 5. FFmpeg with the MTL devices

`windows/scripts/build_ffmpeg.sh` builds FFmpeg (`FFMPEG_VERSION` of
`versions.env`) with the MTL devices of `ecosystem/ffmpeg_plugin`, and
`ffplay` to show a received stream. Build MTL first (part 3). The build
takes about 7 min on the 8 CPUs that Windows keeps of a 16 CPU VM.

```bash
pacboy -S --needed SDL2:p openh264:p
pacman -S --needed make nasm diffutils patch unzip
windows/scripts/build_ffmpeg.sh
windows/scripts/package.sh --ffmpeg build_ffmpeg/install
```

`package.sh --ffmpeg` makes `mtl-<version>-win64-ffmpeg-setup.exe`, with
FFmpeg as the task `ffmpeg` (on by default). The task adds about 9 MB to the setup.exe (19.6 MB in place of 11.2 MB)
and installs `ffmpeg.exe`, `ffprobe.exe`, `ffplay.exe` and their DLLs into the
bin folder of MTL. The build has no `--enable-gpl`: FFmpeg stays LGPL, and its
licence goes to `licenses\ffmpeg`.

Send a st20 stream from port 0 with the MTL PTP client on (`-ptp_enable 1`
is an option of the output device), and show it with `ffplay` on port 1:

```powershell
ffmpeg -re -stream_loop -1 -f rawvideo -pix_fmt yuv422p10le -video_size 1920x1080 -framerate 60000/1001 `
    -i src.yuv -f mtl_st20p -p_port 0000:01:00.0 -p_sip 192.168.151.10 -p_tx_ip 239.151.1.1 `
    -udp_port 20000 -ptp_enable 1 -
ffplay -f mtl_st20p -p_port 0000:02:00.0 -p_sip 192.168.151.20 -p_rx_ip 239.151.1.1 -udp_port 20000 `
    -video_size 1920x1080 -fps 59.94 -pixel_format yuv422p10le -i k
```

Two processes share the lcores of the reserved CPUs (`LockFileEx()`): start
the second one after the first one runs.

## 6. Troubleshooting

| Symptom | Fix |
| --- | --- |
| `error while loading shared libraries: libpcap.dll` | `wpcap.dll` is missing. See part 3. |
| `No response for cmd`, or a crash in `rte_eal_alarm_cancel()` | DPDK without the Windows patches 0004 and 0005. Build DPDK again. |
| `Warn: st_plugin_register, dlopen /usr/local/lib/...` | Only a warning: RxTxApp runs in the MTL tree, and its `kahawai.json` lists Linux plugins. Run it in another folder. |
| `Warn: config_parse_json, open json file kahawai.json fail` | Only a warning: there is no plugin list. Set `KAHAWAI_CFG_PATH` to a file with `{ "plugins": [] }`. The installer does this. |
| `failed retrieving file ... mirror.msys2.org ... local issuer certificate` | Only a warning: pacman uses the next mirror. |
