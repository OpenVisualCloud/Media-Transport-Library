# Tests

MTL has four tiers of tests. Each tier has one document here:

| Tier | Where | Runner | Needs | Document |
| --- | --- | --- | --- | --- |
| Unit | `tests/unit/`, `ecosystem/ffmpeg_plugin/tests/` | `UnitTest`, `FfmpegPluginUnitTest` (GoogleTest) | no NIC, no root | [unit.md](unit.md) |
| Integration | `tests/integration_tests/` | `KahawaiTest` (GoogleTest) | NIC ports (VFs or PFs), hugepages, root | [integration.md](integration.md) |
| Acceptance | `tests/acceptance/` | pytest | one or two hosts with NICs, the sample apps, FFmpeg or GStreamer plugins | [acceptance.md](acceptance.md) |
| Fuzz | `tests/fuzz/` | libFuzzer targets | a fuzzing build | [fuzz.md](fuzz.md) |

The [test plan](test_plan.md) lists the features of MTL, their priority, and the
cases of each tier that cover them.

## Which tier for a new test

| The test checks | Tier |
| --- | --- |
| A function of the library with no NIC: a format conversion, a parser, a pacing calculation, a state machine with its callers replaced | Unit |
| The public API on real ports: a session, its stats, its errors, a pacing way, an init option | Integration: a shared case, or a `NoCtxTest` case when it needs its own `mtl_init()` parameters or a NIC timestamp oracle |
| An application end to end: RxTxApp, FFmpeg or GStreamer, media integrity, compliance, performance | Acceptance |
| A parser against bad input | Fuzz |

## The tests in CI

| Job | Workflow | Runs on | What it runs |
| --- | --- | --- | --- |
| `unit-tests` | `cicd-pr-check.yml`, `nightly.yml` | a GitHub-hosted VM | the unit suite and the FFmpeg plugin unit tests (`.github/actions/unit-tests`) |
| `unit-tests-simd` | `nightly.yml` | a self-hosted Xeon | the unit suite, and checks that the AVX-512 VBMI2 `Cvt` kernels ran |
| `fuzz-tests` | `cicd-pr-check.yml` (60 s), `nightly.yml` (600 s) | a GitHub-hosted VM | each fuzz target (`.github/actions/fuzz-tests`) |
| `run-gtest-tests` | `cicd-pr-check.yml` | `e810`, `e830`, `e835` | `gtest.sh <card> --pr` |
| `run-noctx-rl` | `cicd-pr-check.yml`, for a change of the RL pacing paths | `e810` | the 2 RL wire cases |
| `run-gtest` | `nightly.yml` | `e810`, `e830`, `e835` | `gtest.sh <card>`; on e830 then `gtest.sh e830_pf` |
| `run-smoke-tests` | `cicd-pr-check.yml` | each NIC | the pytest smoke set |
| `run-pytest` | `nightly.yml` | each NIC and directory of `tests/acceptance/tests/single` | the acceptance suite |
| `combined-report` | `nightly.yml` | a GitHub-hosted VM | one HTML report of the pytest, gtest and unit results |

### The nightly report

`combined-report` writes `combined_nightly_report.html`
(`.github/scripts/combine_all_reports.py`). It has a summary, a section for each
tier, a support matrix (one row per gtest case, one column per card tag), and
the regressions and fixes against the last nightly of `main`. It reads the
pytest HTML reports, one directory of GoogleTest JSON files for each card tag,
and the unit JSON files. A missing card tag or a missing unit result is a FAILED
row, so a gap does not look like a pass.

## Test tools

`tests/tools/` holds the tools that the tests use:

| Tool | What it is |
| --- | --- |
| `isolate/isolate.sh` | Runs one command in an exclusive CPU partition: [CPU isolation](#cpu-isolation-isolatesh) |
| `RxTxApp/` | The sample application of the acceptance tests, and its loop test scripts: [RxTxApp test scripts](#rxtxapp-test-scripts) |
| `latency_measurement/` | End-to-end latency with FFmpeg and OCR: [End-to-end latency measurement](#end-to-end-latency-measurement) |
| `gstreamer_tools/` | GStreamer elements for the acceptance tests: an ancillary data generator and a time inserter |
| `perf_debug_mcp/` | A performance debugging MCP server: see [its README](../../tests/tools/perf_debug_mcp/README.md) |

### CPU isolation (isolate.sh)

`isolate.sh [--] <command...>` runs one command at nice −20 inside a cgroup v2
cpuset partition that exists only while the command runs. `KahawaiTest --nic`
uses it (`MTL_ISOLATE_SH`) for the NoCtx cases that need `isolated_cpus`, and
the acceptance tests that are sensitive to CPU stalls use it for RxTxApp
(`cpu_isolation="require"`). Background on static and dynamic CPU isolation:
[doc/performance/isolation.md](../performance/isolation.md).

#### Environment

| Variable | Set by | Values |
|---|---|---|
| `MTL_ISOLATE` | caller | `off` (default) runs the command as is; `try`; `require` |
| `MTL_ISOLATE_PORTS` | caller | Comma-separated PCI BDFs, the MTL primary port (port P) first |
| `MTL_ISOLATE_MEM_PORTS` | caller | Comma-separated PCI BDFs whose NUMA nodes join `cpuset.mems` only, no CPUs: RX ports timed by their NIC on another node |
| `MTL_CPU_ISOLATION` | wrapper, for the command | `exclusive` or `none` |

If the partition is unavailable, `try` prints one `WARNING` with the reason and
runs the command unconfined; `require` prints `isolate.sh: ERROR ... (<why>)`
and exits without running it: 3 when another wrapper holds the lock, else 1.
Usage errors exit 2. Otherwise the command's exit status is the wrapper's.
`KahawaiTest --nic` sets `MTL_ISOLATE=require` when the caller did not set it.

#### Requirements

- Root (the acceptance hook calls it through `sudo -n`).
- cgroup v2 with the `cpuset` controller (`/sys/fs/cgroup/cgroup.controllers`).
  If it is not enabled for the root's children (`cgroup.subtree_control`),
  `isolate.sh` enables it, which restricts nothing; systemd may turn it off
  again, and the next wrapper enables it again.
- The `isolated` value of `cpuset.cpus.partition`, Linux 6.1 or later.
  `cpuset.cpus.exclusive` (Linux 6.7) is written when present. Validated on 6.8.
- No root-level sibling cgroup with an explicit overlapping `cpuset.cpus`, such
  as the `kubepods.slice` of k3s (`AllowedCPUs=0-255`): the kernel then refuses
  the partition. `isolate.sh` never changes other cgroups to make room.
- At least 6 physical cores on the NUMA node of each port.

#### What it does

- **Partition.** Creates `/sys/fs/cgroup/mtl-isolate-<pid>` with `cpuset.cpus`
  = the chosen CPUs (and `cpuset.cpus.exclusive`), `cpuset.cpus.partition` =
  `isolated`, and reads the state back. Those CPUs leave every other cgroup and
  load balancing, so no foreign task (containers, pods) runs there. The cgroup
  gets `cgroup.pressure=0`, which stops its PSI averaging.
- **CPUs.** For each distinct NUMA node of the ports: the 4 highest-numbered
  physical cores plus their SMT siblings, never the first 2 cores of the node.
  The partition is the union, and `cpuset.mems` is the nodes of the ports plus
  those of `MTL_ISOLATE_MEM_PORTS`. MTL binds each scheduler to the node of its
  port, so each port node needs CPUs. Setup fails if the node of a port cannot
  be resolved or has too few cores.
- **Port P.** The EAL main lcore is the first CPU of the partition, and
  `mtl_init()` binds the main thread to the node of port P (`numa_bind`). Setup
  fails unless that CPU is on the node of port P: the node of port P must hold
  the lowest-numbered CPU of the partition. Do not pass `--lcores`: EAL then
  pins its main lcore to CPU 0, outside the cgroup.
- **Start CPU.** The command starts on the first CPU of the partition, the EAL
  main lcore, which runs no MTL scheduler.
- **Housekeeping, exclusive mode only.** IRQ affinities
  (`/proc/irq/*/smp_affinity_list`) move off the partition where the kernel
  allows it, `/proc/irq/default_smp_affinity` excludes it (VF MSI-X vectors are
  only allocated when the ports open), `vm.stat_interval` goes to 120 s, and
  `kernel.numa_balancing` goes to 0 where the kernel has it: its scan runs as
  task work on the busiest threads, the MTL schedulers, and stalls them for up
  to ~400 µs. The originals go to `/run/mtl-isolate-<pid>.restore` first and
  come back on exit.
- **Host impact.** While the command runs, the CPUs of the partition are taken
  from all other workloads, movable IRQs run only on the other CPUs, the VM
  counters of the system fold per-CPU deltas only every 120 s, and automatic
  NUMA balancing migrates no memory of any process.

#### Cleanup and sweep

On exit the wrapper ends what is left in its cgroup, removes it and restores the
saved settings. If the wrapper gets SIGKILL, a watcher in its own session does
this, so a kill of the session or process group of the wrapper does not reach
it, and it ignores SIGPIPE in case its stderr pipe is already gone. If both die,
the next wrapper or `isolate.sh --sweep` (root) does it; the sweep exits 1 if a
partition is left, 3 if the lock is held. The acceptance suite sweeps at session
start, and `task cleanup` at the start of each CI test job. `/run` is tmpfs, so
a reboot also resets the settings. Wrappers and sweeps serialize on
`flock /run/mtl-isolate.lock` (a wrapper waits 10 s, then gives up), and remove
the stale `mtl-isolate-*` cgroups of dead wrappers.

#### Limits

- An isolated partition does no load balancing, so a thread runs where it
  starts: each unpinned thread shares the first CPU of the partition.
- Only the start CPU of the wrapper places the main thread of the app, because
  EAL init runs in its own pthread.
- The 4th scheduler on a node lands on the SMT sibling of the main CPU.
- Not covered without boot parameters: the timer tick (`nohz_full=`), RCU
  callbacks and expedited grace periods (`rcu_nocbs=`), per-CPU work queued on
  the CPU that triggered it, and managed or per-CPU IRQs.
- RL video queues packet 0 behind warm-up pads that the NIC shaper drains up to
  its target, so a late tasklet delays it only when it misses the warm-up window
  (`warm_pkts` packets, ~120 µs at 2160p59), or when there is no pad plan
  (unmeasured pad interval, unknown burst bucket) or a stall inside a pad burst
  (over 2 µs) and `WAIT_TARGET` holds it until its target.

### RxTxApp test scripts

`tests/tools/RxTxApp/script/` holds loop tests of RxTxApp with JSON
configurations.

1. Copy the test resource files to the script folder:
   - `test.yuv` for 1080p video, `test_720p.yuv` for 720p video,
     `test_4k.yuv` for 4k video, `test_8k.yuv` for 8k video
   - `test.pcm` for audio, `test.txt` for ancillary data
   - `test.pcap` for RTP pcap models, `test_st22.pcap` for ST 2110-22 pcap files
2. Loop test with each JSON file of `loop_json/`. To change the port, edit
   `change_port.sh` for the setup and run it; for random IP addresses run
   `random_ip.sh`:

   ```bash
   cd loop_json/
   ./change_port.sh
   ./random_ip.sh
   ./loop_test.sh
   ./loop_TP_test.sh   # the software timing parser test in loop mode
   ```

3. AF_XDP loop test with each JSON file of `afxdp_json/`. Edit `setup.sh` and the
   JSON files for the setup, then:

   ```bash
   cd afxdp_json/
   ./setup.sh
   ./afxdp_test.sh
   ```

4. Dual core redundant test: `./redundant_test.sh`
5. Header split test, PF PMD mode only. Bind the PFs to the PMD as root, then run
   the test:

   ```bash
   export PATH=$PATH:/usr/local/bin/
   ../../script/mtl_nicctl.sh bind_pmd 0000:af:00.0
   ../../script/mtl_nicctl.sh bind_pmd 0000:af:00.1
   ./hdr_split_test.sh
   ```

6. Sample test: change `sample_test.sh` for the setup, then run `./sample_test.sh`.

### End-to-end latency measurement

`tests/tools/latency_measurement/` measures the end-to-end latency of MTL. FFmpeg
prints the current time on the sender (TX) and the receiver (RX), and Optical
Character Recognition (OCR) reads the two times out of each received frame and
calculates the difference. OCR reads the text even after a lossy video
compression in the path. For an accurate result, synchronize the TX and RX hosts
with PTP. Only ST 2110-20 and ST 2110-22 video are supported.

```mermaid
flowchart LR
   tx-file((Input video file))
   tx-ffmpeg(Tx FFmpeg)
   mtl1(ST2110)
   NET(network)
   mtl2(ST2110)
   rx-ffmpeg(Rx FFmpeg)
   rx-file((Output video file))

   tx-file --> tx-ffmpeg --> mtl1 --> NET --> mtl2 --> rx-ffmpeg --> rx-file

   classDef netStyle fill:#ffcccc;
   class NET netStyle;
```

How it works:

1. On the TX side, start FFmpeg with a configuration that streams video through ST 2110.
2. On the RX side, start FFmpeg with a configuration that receives the stream.
3. TX FFmpeg prints the current time as large text at the top of each frame and sends it.
4. RX FFmpeg prints the current time as large text at the bottom of each received frame and saves the frames to an MPEG file.
5. When the transmission ends, run the script on the MPEG file. It reads the TX and RX times in each frame, calculates the average latency, and writes a latency diagram as a JPEG file.

<img src="../../tests/tools/latency_measurement/ffmpeg_based_latency_solution_diagram.jpg" width="520" alt="End-to-End Latency diagram">

The average latency depends on the hardware and the CPU background load, so it is
not an absolute value. Use it to compare network configurations and streaming
parameters, and to check that the latency is stable.

#### Build and install

Install MTL on the TX and RX hosts as the [Build Guide](../getting_started/build.md)
tells. If the FFmpeg plugin was installed before, remove its directory first.

1. Install the packages:

   ```bash
   sudo apt install libfreetype6-dev libharfbuzz-dev libfontconfig1-dev
   ```

2. Clone, build and install FFmpeg:

   ```bash
   git clone https://github.com/FFmpeg/FFmpeg.git
   cd FFmpeg
   git checkout release/7.0
   # apply the build patch
   git am <repo_dir>/ecosystem/ffmpeg_plugin/7.0/*.patch
   # copy the mtl in/out implementation code
   cp <repo_dir>/ecosystem/ffmpeg_plugin/mtl_*.c -rf libavdevice/
   cp <repo_dir>/ecosystem/ffmpeg_plugin/mtl_*.h -rf libavdevice/
   ./configure --enable-shared --enable-mtl --enable-libfreetype --enable-libharfbuzz --enable-libfontconfig
   make -j "$(nproc)"
   sudo make install
   sudo ldconfig
   ```

3. Install Tesseract OCR: `apt install tesseract-ocr`
4. Install the Python packages:

   ```bash
   pip install "opencv-python>=5.0.0" "pytesseract>=0.3.13" matplotlib~=3.10.3
   ```

5. Synchronize the clocks of the hosts. Connect `network_interface_1` and
   `network_interface_2` to the same network.
   - host-1, controller clock:

     ```bash
     sudo ptp4l -i <network_interface_1> -m 2
     sudo phc2sys -a -r -r -m
     ```

   - host-2, worker clock:

     ```bash
     sudo ptp4l -i <network_interface_2> -m 2 -s
     sudo phc2sys -a -r
     ```

#### Example: the latency between two FFmpeg instances on two hosts

1. Start the receiver FFmpeg:

   ```bash
   sudo ffmpeg -y                                                            \
      -f mtl_st20p                                                           \
         -p_port 0000:af:01.0                                                \
         -p_sip 192.168.96.2                                                 \
         -p_rx_ip 239.168.85.20                                              \
         -udp_port 20000                                                     \
         -payload_type 96                                                    \
         -fps 59.94                                                          \
         -pix_fmt yuv422p10le                                                \
         -video_size 1920x1080                                               \
          -i -                                                               \
      -vf                                                                    \
          "drawtext=fontsize=40:                                             \
          text='Rx timestamp %{localtime\\:%H\\\\\:%M\\\\\:%S\\\\\:%3N}':    \
          x=10: y=70: fontcolor=white: box=1: boxcolor=black: boxborderw=10" \
      -vcodec mpeg4 -qscale:v 3 recv.mp4
   ```

2. Start the sender FFmpeg:

   ```bash
   sudo ffmpeg -i <video-file-path>                                       \
   -vf                                                                    \
       "drawtext=fontsize=40:                                             \
       text='Tx timestamp %{localtime\\:%H\\\\\:%M\\\\\:%S\\\\\:%3N}':    \
       x=10: y=10: fontcolor=white: box=1: boxcolor=black: boxborderw=10" \
   -f mtl_st20p                                                           \
      -fps 59.94                                                          \
      -p_port 0000:af:01.1                                                \
      -p_sip 192.168.96.3                                                 \
      -p_tx_ip 239.168.85.20                                              \
      -udp_port 20000                                                     \
      -payload_type 96 -
   ```

   For a raw video file, for example YUV, give the file format `-f rawvideo`, the
   pixel format `-pix_fmt` and the resolution `-s WxH`:

   ```bash
   ffmpeg -f rawvideo -pix_fmt yuv422p10le -s 1920x1080 -i <video-file-path> ...
   ```

   Also give the read rate `-readrate` at which FFmpeg reads the frames of the file:

   ```bash
   ffmpeg -f rawvideo -readrate 2.4 -pix_fmt yuv422p10le -s 1920x1080 -i <video-file-path> ...
   ```

   `-readrate` comes from the frame rate: $readrate=framerate\div25$.

   | frame_rate | readrate |
   |------------|----------|
   | 25 | 25 / 25 = 1 |
   | 50 | 50 / 25 = 2 |
   | 60 | 60 / 25 = 2.4 |

3. Run the script of `<repo_dir>/tests/tools/latency_measurement` on the
   recorded MPEG file. The first argument is the input video file, the second
   the optional JPEG file of the latency diagram:

   ```bash
   python text_detection.py recv.mp4 recv-latency.jpg
   ```

   Console output:

   ```bash
   ...
   Processing Frame:  239
   Processing Frame:  240
   Saving the latency chart to:  recv-latency.jpg
   File: recv.mp4 | Last modified: 2025-06-02 13:49:54 UTC
   Resolution: 640x360 | FPS: 25.00
   Average End-to-End Latency: 564.61 ms
   ```

#### Customization

If you change the `drawtext` filter of an FFmpeg command, especially `fontsize`,
`x`, `y` or `text`, change `text_detection.py` too: see its function
`extract_text_from_region(image, x, y, font_size, length)`.

## Sphinx documentation of the tests

`tests/doc/` builds the API documentation of the tests with Sphinx: the pytest
modules, the GoogleTest cases (through Doxygen and Breathe) and the fuzz targets.

```bash
pip install sphinx sphinx_rtd_theme breathe
sudo apt-get install doxygen   # for the C++ pages
cd tests/doc
make html                      # output: _build/html/index.html
make latexpdf                  # needs LaTeX; also: make epub, make text
```

| File | Content |
| --- | --- |
| `tests/doc/conf.py` | The Sphinx configuration: `autodoc_mock_imports` mocks external modules, `breathe_projects` gives the Doxygen XML path, `html_theme` the theme |
| `tests/doc/index.rst` | The main index |
| `tests/doc/pytest/` | `index.rst`, `kernel_socket.rst`, `common.rst`: the Python tests |
| `tests/doc/gtest/index.rst` | The C++ tests |
| `tests/doc/fuzz/index.rst` | The libFuzzer harnesses |

To document a Python test, give its module and function a docstring with
`:param name:` and `:type name:` fields, and add the module to an `.rst` file
with `.. automodule:: path.to.module` and `:members:`. To document a C++ test,
add a Doxygen comment (`@brief`, `@param`, `@return`) and make the XML with
`cd tests/integration_tests && doxygen Doxyfile`. View the result with
`open _build/html/index.html`, or `cd _build/html && python -m http.server 8000`.

In CI, `sphinx-build -W -b html doc _build/html` treats each warning as an error
(`pip install -r requirements-docs.txt` first). An import error means a wrong
`sys.path` in `conf.py`; a missing dependency goes into `autodoc_mock_imports`;
missing C++ pages mean a missing Doxygen XML or a wrong Breathe configuration.
