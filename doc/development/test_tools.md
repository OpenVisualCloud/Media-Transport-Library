# Test Tools

How to use the tools of `tests/tools/`. The list of tools is in
[doc/tests/README.md](../tests/README.md#test-tools).

## CPU isolation (isolate.sh)

`tests/tools/isolate/isolate.sh [--] <command...>` runs one command at nice −20
in a cgroup v2 cpuset partition. The partition exists only while the command
runs. Background: [CPU isolation](../performance/isolation.md).

`KahawaiTest --nic` runs the `isolated_cpus` cases under it (`MTL_ISOLATE_SH`).
The acceptance tests use it for RxTxApp (`cpu_isolation="require"`).

### Environment

| Variable | Set by | Values |
| --- | --- | --- |
| `MTL_ISOLATE` | caller | `off` (default): run the command as is. `try`. `require`. |
| `MTL_ISOLATE_PORTS` | caller | PCI BDFs, comma-separated, the MTL primary port (port P) first |
| `MTL_ISOLATE_MEM_PORTS` | caller | PCI BDFs whose NUMA nodes join `cpuset.mems` only, with no CPUs: RX ports that their NIC times on another node |
| `MTL_CPU_ISOLATION` | the wrapper, for the command | `exclusive` or `none` |

Exit status:

- No partition and `try`: one `WARNING` with the reason, then the command runs with no partition.
- No partition and `require`: `isolate.sh: ERROR ... (<why>)`, and the command does not run. The exit status is 3 when another wrapper holds the lock, else 1.
- A usage error: 2.
- Else: the exit status of the command.

`KahawaiTest --nic` sets `MTL_ISOLATE=require` when the caller did not set it.

### Requirements

- Root. The acceptance hook calls it with `sudo -n`.
- cgroup v2 with the `cpuset` controller. If `cgroup.subtree_control` of the root
  does not enable `cpuset`, `isolate.sh` enables it. systemd can disable it
  again, and the next wrapper enables it again.
- Linux 6.1 or later for the `isolated` value of `cpuset.cpus.partition`.
  `isolate.sh` writes `cpuset.cpus.exclusive` (Linux 6.7) when it exists.
  Validated on 6.8.
- No root-level sibling cgroup with an explicit overlapping `cpuset.cpus`, for
  example the `kubepods.slice` of k3s. The kernel then refuses the partition.
  `isolate.sh` does not change other cgroups.
- At least 6 physical cores on the NUMA node of each port.

### What it does

- **Partition.** It makes `/sys/fs/cgroup/mtl-isolate-<pid>` with the chosen
  CPUs, sets `cpuset.cpus.partition` to `isolated`, and reads the state back. No
  other task runs on these CPUs, and the kernel does no load balancing there.
  `cgroup.pressure=0` stops the PSI averages of the cgroup.
- **CPUs.** On each NUMA node of the ports it takes the 4 highest physical cores
  and their SMT siblings, never the first 2 cores of the node. `cpuset.mems` is
  the nodes of the ports and of `MTL_ISOLATE_MEM_PORTS`. MTL binds each scheduler
  to the node of its port, so each port node needs CPUs.
- **Port P.** The first CPU of the partition is the EAL main lcore. `mtl_init()`
  binds the main thread to the node of port P. So the node of port P must hold
  the lowest CPU of the partition. Do not give `--lcores`: EAL then pins the main
  lcore to CPU 0, outside the partition.
- **Housekeeping**, in exclusive mode only. It moves the IRQ affinities off the
  partition where the kernel allows it, removes the partition from
  `/proc/irq/default_smp_affinity`, sets `vm.stat_interval` to 120 s, and sets
  `kernel.numa_balancing` to 0. The NUMA balancing scan can stall an MTL
  scheduler for up to about 400 µs. It saves the old values in
  `/run/mtl-isolate-<pid>.restore` and restores them on exit.

While the command runs, the other workloads lose the CPUs of the partition.

### Cleanup and sweep

- On exit the wrapper stops what is left in its cgroup, removes the cgroup, and
  restores the saved settings.
- If the wrapper gets SIGKILL, a watcher in its own session does the cleanup.
- If both die, the next wrapper or `isolate.sh --sweep` (root) does it. The sweep
  exits 1 if a partition is left, 3 if the lock is held.
- The acceptance suite sweeps when its session starts. `task cleanup` sweeps at
  the start of each CI test job. A reboot also resets the settings (`/run` is
  tmpfs).
- Wrappers and sweeps use `flock /run/mtl-isolate.lock`. A wrapper waits 10 s
  for it.

### Limits

- The partition does no load balancing. Each thread that is not pinned shares
  the first CPU of the partition.
- The start CPU of the wrapper places the main thread of the app, because EAL
  init runs in its own pthread.
- The 4th scheduler on a node runs on the SMT sibling of the main CPU.
- Not covered without boot parameters: the timer tick (`nohz_full=`), RCU
  callbacks (`rcu_nocbs=`), per-CPU work, managed and per-CPU IRQs.
- RL video sends packet 0 behind warm-up pads. A late tasklet delays packet 0
  only when it misses the warm-up window (`warm_pkts` packets, about 120 µs at
  2160p59), when no pad plan exists, or on a stall inside a pad burst of more
  than 2 µs.

## RxTxApp test scripts

`tests/tools/RxTxApp/script/` runs RxTxApp loop tests with JSON configurations.

1. Copy the test files to the script folder: `test.yuv` (1080p),
   `test_720p.yuv`, `test_4k.yuv`, `test_8k.yuv`, `test.pcm` (audio), `test.txt`
   (ancillary), `test.pcap` (RTP pcap), `test_st22.pcap` (ST 2110-22 pcap).
2. For the loop test, go to `loop_json/`. Set the port in `change_port.sh` and
   run it. To use random IP addresses, run `random_ip.sh`.
3. Run `./loop_test.sh`. For the software timing parser, run `./loop_TP_test.sh`.
4. For the AF_XDP loop test, go to `afxdp_json/`. Set `setup.sh` and the JSON
   files for your setup. Run `./setup.sh`, then `./afxdp_test.sh`.
5. For the dual core redundant test, run `./redundant_test.sh`.
6. For the header split test (PF PMD mode only), bind the PFs as root, then run
   the test:

   ```bash
   export PATH=$PATH:/usr/local/bin/
   ../../script/mtl_nicctl.sh bind_pmd 0000:af:00.0
   ../../script/mtl_nicctl.sh bind_pmd 0000:af:00.1
   ./hdr_split_test.sh
   ```

7. For the sample test, set `sample_test.sh` for your setup and run it.

## End-to-end latency measurement

`tests/tools/latency_measurement/` measures the latency from the TX FFmpeg to the
RX FFmpeg. Each FFmpeg prints its local time in each frame. `text_detection.py`
reads the two times with OCR and calculates the difference. Only ST 2110-20 and
ST 2110-22 video are supported. Synchronize the two hosts with PTP.

<img src="../../tests/tools/latency_measurement/ffmpeg_based_latency_solution_diagram.jpg" width="520" alt="End-to-End Latency diagram">

The result depends on the hardware and the CPU load. Use it to compare setups
and to check that the latency is stable, not as an absolute value.

### Set up

1. Install MTL on both hosts as the [Build Guide](../getting_started/build.md)
   tells. Remove an old FFmpeg plugin directory.
2. Install the packages:

   ```bash
   sudo apt install libfreetype6-dev libharfbuzz-dev libfontconfig1-dev tesseract-ocr
   pip install "opencv-python>=5.0.0" "pytesseract>=0.3.13" matplotlib~=3.10.3
   ```

3. Build and install FFmpeg with the MTL plugin:

   ```bash
   git clone https://github.com/FFmpeg/FFmpeg.git
   cd FFmpeg
   git checkout release/7.0
   git am <repo_dir>/ecosystem/ffmpeg_plugin/7.0/*.patch
   cp <repo_dir>/ecosystem/ffmpeg_plugin/mtl_*.c -rf libavdevice/
   cp <repo_dir>/ecosystem/ffmpeg_plugin/mtl_*.h -rf libavdevice/
   ./configure --enable-shared --enable-mtl --enable-libfreetype --enable-libharfbuzz --enable-libfontconfig
   make -j "$(nproc)"
   sudo make install
   sudo ldconfig
   ```

4. Connect `network_interface_1` and `network_interface_2` to the same network.
   Start PTP on host-1 (controller clock):

   ```bash
   sudo ptp4l -i <network_interface_1> -m 2
   sudo phc2sys -a -r -r -m
   ```

5. Start PTP on host-2 (worker clock):

   ```bash
   sudo ptp4l -i <network_interface_2> -m 2 -s
   sudo phc2sys -a -r
   ```

### Measure

1. Start the receiver:

   ```bash
   sudo ffmpeg -y -f mtl_st20p -p_port 0000:af:01.0 -p_sip 192.168.96.2 \
      -p_rx_ip 239.168.85.20 -udp_port 20000 -payload_type 96 -fps 59.94 \
      -pix_fmt yuv422p10le -video_size 1920x1080 -i - \
      -vf "drawtext=fontsize=40: text='Rx timestamp %{localtime\\:%H\\\\\:%M\\\\\:%S\\\\\:%3N}': x=10: y=70: fontcolor=white: box=1: boxcolor=black: boxborderw=10" \
      -vcodec mpeg4 -qscale:v 3 recv.mp4
   ```

2. Start the sender:

   ```bash
   sudo ffmpeg -i <video-file-path> \
      -vf "drawtext=fontsize=40: text='Tx timestamp %{localtime\\:%H\\\\\:%M\\\\\:%S\\\\\:%3N}': x=10: y=10: fontcolor=white: box=1: boxcolor=black: boxborderw=10" \
      -f mtl_st20p -fps 59.94 -p_port 0000:af:01.1 -p_sip 192.168.96.3 \
      -p_tx_ip 239.168.85.20 -udp_port 20000 -payload_type 96 -
   ```

   For a raw video file, add `-f rawvideo -pix_fmt yuv422p10le -s 1920x1080` and
   the read rate `-readrate <frame rate / 25>`, for example `-readrate 2.4` for
   60 fps.

3. Run the script on the recorded file. The second argument is the optional
   JPEG file of the latency diagram:

   ```bash
   python text_detection.py recv.mp4 recv-latency.jpg
   ```

   The last line gives the result, for example
   `Average End-to-End Latency: 564.61 ms`.

If you change the `drawtext` filter (`fontsize`, `x`, `y` or `text`), change
`extract_text_from_region(image, x, y, font_size, length)` in
`text_detection.py` too.

## Sphinx documentation of the tests

`tests/doc/` builds the API documentation of the tests: the pytest modules, the
GoogleTest cases (Doxygen and Breathe) and the fuzz targets.

1. Install the tools:

   ```bash
   pip install sphinx sphinx_rtd_theme breathe
   sudo apt-get install doxygen
   ```

2. For the C++ pages, make the Doxygen XML:
   `cd tests/integration_tests && doxygen Doxyfile`.
3. Build: `cd tests/doc && make html`. The output is `_build/html/index.html`.
   Other formats: `make latexpdf`, `make epub`, `make text`.

To document a Python test, give the module and the function a docstring with
`:param name:` and `:type name:`. Add the module to an `.rst` file with
`.. automodule:: path.to.module` and `:members:`. To document a C++ test, give it
a Doxygen comment (`@brief`, `@param`, `@return`).

| Problem | Fix |
| --- | --- |
| An import error | Correct `sys.path` in `tests/doc/conf.py`. |
| A missing dependency | Add it to `autodoc_mock_imports` in `conf.py`. |
| No C++ pages | Make the Doxygen XML, and check `breathe_projects` in `conf.py`. |

CI builds with `sphinx-build -W -b html doc _build/html`: a warning stops the build.
