# Unit Tests

The unit tier tests the code of the library in one process, with no NIC, no PTP clock, no hugepages and no root. It has two GoogleTest binaries:

- `UnitTest`, from `tests/unit/`. It calls the RX and TX session code, the pipeline code, the device layer, the scheduler, PTP, DMA and the format code of `lib/` directly. It uses real DPDK mbufs from an EAL that runs with no hugepages.
- `FfmpegPluginUnitTest`, from `ecosystem/ffmpeg_plugin/tests/`. It tests `ecosystem/ffmpeg_plugin/mtl_common.c` of the FFmpeg plugin, with MTL and FFmpeg replaced by stubs.

The other tiers are in the [test overview](README.md).

## What the unit tier tests

| Property | Value |
| --- | --- |
| Hardware | None: no NIC, no PTP clock, no hugepages |
| Privileges | None: a regular user runs it |
| Memory check | Partial: AddressSanitizer checks `libmtl.so` only, not the `UnitTest` objects. See [AddressSanitizer](#addresssanitizer) |
| Code under test | The production `.c` files of `lib/src/`, not a separate test build |
| Input | Synthetic packets and frames. Some cases start threads |
| Isolation | One EAL for each process (`ut_eal_init()`). Each case resets the harness ring and the session state |

`UnitTest` covers the RX side of ST 2110-20 (video), ST 2110-22 (compressed video), ST 2110-30 (audio) and ST 2110-40 (ancillary data). It also covers the pipeline layer above the sessions. On the TX side, it covers these parts through harnesses:

- The epoch and pacing calculation, frame completion, the destination update and the rate limit lookup of the video TX session (`session/st20_tx_harness.c`).
- The ST 2110-40 packet builders, also in the fast metadata mode (`session/st40_tx_harness.c`).
- The kernel socket TX send path over loopback (`datapath/mt_dp_socket_harness.c`).
- RX queue selection without a flow (`datapath/mt_queue_harness.c`).
- The DMA map table (`dma/mt_map_harness.c`), and the `MTL_FLAG_DMA_AUTO` probe over a fake PCI device tree (`dma/mt_dma_auto_harness.c`).
- The CPU fallback of the le10-to-be10 DMA converter over a fake DMA device, and the be12-to-yuv422p12le VBMI DMA converter. The copies run through the software `dma_skeleton` dmadev of DPDK (`dma/st_cvt_dma_harness.c`).
- The lock of the port stats (`dev/mt_dev_harness.c`).
- The IPC send to MtlManager (`main/mt_instance_harness.c`).
- The CNI RX dispatch of control frames (`cni/mt_cni_harness.c`).

Packet build and queue on a real NIC, hardware DMA engines, AF_XDP and multi-process cases are out of scope. The [integration tests](../../tests/integration_tests/) and the [acceptance tests](../../tests/acceptance/) cover them.

Some cases skip on a host that does not have what they need:

- A case that needs a CPU instruction set, such as AVX-512 VBMI2, skips on a CPU without it. So a CI runner without that instruction set does not run it.
- A case that needs a DPDK driver, such as `dma_skeleton`, skips on a DPDK built without it.
- `DpdkIavfPatch` skips on a DPDK that is not an MTL-patched DPDK 26.07 or later, and when EAL loads no iavf driver. Else it checks that the iavf driver has the MTL patches of `patches/dpdk/`.

A failed case is a defect of the library. There is one exception: a case with a wall-clock budget can fail when the host is busy. If the case also fails on an idle host, it is a defect. [Cases with a time budget](#cases-with-a-time-budget) lists these cases. No other case has a budget, and no case depends on network timing.

The whole suite runs in about one minute on a Xeon server, at the time of writing.

## Layout of tests/unit

Each directory holds the harnesses and the cases of one part of `lib/src/`. The counts come from `UnitTest --gtest_list_tests` at the time of writing.

| Directory | What it tests | Suites | Cases |
| --- | --- | --- | --- |
| `common/` | The shared helpers of the harnesses (see [Shared helpers](#shared-helpers)), `mt_bitmap` and the mempool helpers of `mt_util.c`, and the TX ring model of `ut_tx_ring.c` against the DPDK iavf code that it ports | 3 | 19 |
| `dev/` | `mt_dev.c`: RX and TX descriptors, TX pools, TX reclaim, flush and done cleanup, RSS RETA, devargs, the EAL arguments and driver directory, link poll, port stats, the rate limit (`mt_dev_pacing_test.cpp`, `mt_dev_set_tx_bps_test.cpp`), igc and ixgbe timesync. `mt_flow.c`: retry and the iavf VF reset. The MTL patches of the DPDK iavf driver | 35 | 247 |
| `datapath/` | `mt_dp_socket.c`: the kernel socket TX and RX paths over loopback. `mt_queue.c`: RX queue selection without a flow | 3 | 4 |
| `dma/` | The IOVA map table (`mt_map_add()`, `mt_map_remove()`), the `MTL_FLAG_DMA_AUTO` probe of `mt_dma.c` and `mt_dma_auto.c`, and the DMA converters of the format conversion | 5 | 40 |
| `fmt/` | The color format conversions (`Cvt`, each SIMD level against the scalar code), the format, frame and frame rate API, and `st_frame_period_ns()` | 13 | 55 |
| `main/` | The TSC calibration of `mt_main.c`, the `mtl_init()` parameter checks, the Sapphire Rapids tuning, the version, memcpy and media clock API, the IPC to MtlManager, and the admin thread: session migration and wake | 12 | 64 |
| `cni/` | `mt_cni.c` and `mt_dhcp.c`: the bounds of the CNI RX dispatch | 7 | 34 |
| `ptp/` | `mt_ptp.c`: the servo, the delta adjustment, user sync, the delta calculation, T3 and the parse bounds | 9 | 39 |
| `sch/` | `mt_sch.c`: the scheduler API, the memory policy, the loop average, the file lock, the lcore allocation, also in shared memory, and the quiescent state | 9 | 21 |
| `session/` | The cases of more than one media type: the same `USER_TIMESTAMP` on ST 2110-20, -30 and -40 TX, and the IP rules of a redundant RX session | 2 | 27 |
| `session/st20/` | The ST 2110-20 and ST 2110-22 RX session: slots, redundancy, the bitmap, header validation, reorder, stats, the timing parser (`tp_*`), pcap dump, DMA offload, the external frame API, the session lock, header split | 59 | 342 |
| `session/st20_tx/` | The ST 2110-20 TX session and the video transmitter: the epoch, pacing, the RL pacing (`rl_*`), the TSC and PTP pacing ways (`trs_*`), zero copy, the packet builders, link down, the RTP timestamp, stats | 123 | 1372 |
| `session/st30/` | The ST 2110-30 RX session: redundancy, timestamps, header validation, stats, reorder, corruption, the bitmap bounds | 10 | 78 |
| `session/st30_tx/` | The ST 2110-30 TX session: pacing, the RL pads and profiling, link down, the redundant allocation | 10 | 83 |
| `session/st40/` | The ST 2110-40 RX session: redundancy, timestamps, the F bits, the marker, frame assembly, the RFC 8331 codec, fast metadata. Also the TX parity check | 18 | 168 |
| `session/st40_tx/` | The ST 2110-40 TX session: pacing, the packet builders with fast metadata, the redundant allocation | 17 | 149 |
| `session/rtcp/` | `mt_rtcp.c`: the NACK parse bounds, a NACK attack, the copy pool, the buffer reset | 5 | 41 |
| `pipeline/` | The ST 2110-20, -22, -30 and -40 pipelines (`st20p`, `st22p`, `st30p`, `st40p`), RX and TX: blocking get, concurrency, the packet convert, external frame release, the callbacks, and the plugin session of `st_plugin.c` | 58 | 295 |
| Total | | 398 | 3078 |

`FfmpegPluginUnitTest` has 54 cases in one suite, `FfmpegMtlCommonTest`, at the time of writing. They test the device and session options of the plugin, and the port and IP checks. They also test the pacing and quality maps, the software clock, and the shared MTL handle of the devices.

For the current list of suites and cases:

```bash
./build_unit/tests/unit/UnitTest --gtest_list_tests
```

## The harness pattern

A harness is a C file of `tests/unit/` (`*_harness.c`) that gives the C++ cases a small C API. The C++ cases cannot include most internal headers of `lib/src/`, because these headers are C only. For example, some use the C++ keyword `new` as an identifier.

Most harnesses `#include` a production `.c` file of `lib/src/`. The file-local `static` functions of that file are then visible in the harness. For example, `session/st40_harness.c` has these lines:

```c
#undef MTL_HAS_USDT
#include "common/ut_common.h"
#include "st2110/st_rx_ancillary_session.c"
```

Some harnesses, such as `dma/mt_map_harness.c` and `main/mt_instance_harness.c`, include no `.c` file. They only call internal functions of `libmtl.so` through the C headers.

The rules of a harness that includes a production `.c` file:

- `#undef MTL_HAS_USDT` comes before the `#include`, so that the copy has no link references to the USDT probe semaphores.
- The included file also defines the non-static symbols of `libmtl.so`. `UnitTest` links `libmtl.so`, and the definition in the executable preempts the definition in the shared library. This is also true for a call from inside `libmtl.so`. So the harness copy shadows the production symbol for the whole binary.
- Two harnesses must not define the same global symbol. When they would, one of them renames the symbol with `#define` and `#undef` around the `#include`. `pipeline/st22p_harness.c` renames `st22_rx_put_framebuff` to a local stub in this way.
- `tests/unit/meson.build` does not set `-Wl,--allow-multiple-definition`. A real duplicate fails the link.
- A harness replaces a dependency with a stub at a seam: a `#define` rename, a stub function, or a simulated clock (`main/tsc_calibrate_harness.c`).

`tests/unit/meson.build` also sets these link options of `UnitTest`:

- `-Wl,--disable-new-dtags` and a build rpath to the library directory of DPDK. `rte_eal_init()` loads each driver of `RTE_EAL_PMD_PATH`. With a second DPDK on the `ld.so` path, a bus library can load twice and its constructor stops the process. The `DT_RPATH` keeps the process on the DPDK that the binary compiled against.
- The compiler hardening flags of [the Advanced Build Guide](../getting_started/build_advanced.md), on Linux.
- The `gpu_direct` library, when it is found, because the included production files reference `gpu_allocate_shared_buffer`.

### Shared helpers

`common/` holds the helpers of the harnesses:

| File | What it gives |
| --- | --- |
| `ut_common.h`, `ut_common.c` | `ut_eal_init()`: the EAL, once for each process (`--no-huge --no-shconf -c1 -n1 --no-pci`). `ut_pool()`, `ut_ring_create()`, `ut_ring_drain()`. The HW RX timestamp field. `ut_guarded_copy()`: a copy that ends at a `PROT_NONE` page, so a read past it faults. `ut_rte_alloc_count()`. A fake TSC (`ut_clock_*`) for the `mt_get_tsc()` seams |
| `ut_fault.h`, `ut_fault.c` | Fault injection for the attach tests: when armed, the N-th call that can fail at a seam fails. It also counts each resource that a seam gives or takes back |
| `ut_tx_ring.h`, `ut_tx_ring.c` | A model of the TX ring of the DPDK Intel drivers, ported from DPDK 26.07 |
| `ut_known_bug.h` | `UT_KNOWN_BUG(reason)`: see [Add a test](#add-a-test) |

The cases of one media type share a fixture: `session/st20/st20_rx_test_base.h`, `session/st30/st30_rx_test_base.h` and `session/st40/st40_rx_test_base.h`. Each feature file derives a thin subclass, for example `class St20RxSlotTest : public St20RxBaseTest {};`. So `--gtest_filter='St20RxSlotTest.*'` selects only the cases of that feature.

## Build and run

### UnitTest

From the repository root:

```bash
./build.sh unit
```

This configures `build_unit/` with `-Denable_unit_tests=true`, builds it and runs `build_unit/tests/unit/UnitTest`. It is a release build with no AddressSanitizer. `./build.sh debug unit` and `MTL_BUILD_ENABLE_ASAN=true ./build.sh unit` make a debug build with `-Denable_asan=true`. These two commands also preload the ASan runtime when they run `UnitTest`.

When `MTL_INSTALL_PREFIX` is set, `build.sh` finds the DPDK that `script/mtl_build_dpdk.sh` installed beside the prefix, so you do not have to set `PKG_CONFIG_PATH`. `MTL_BUILD_AND_INSTALL=1 MTL_BUILD_AND_INSTALL_UNIT_TESTS=1 script/mtl_install.sh` also runs `./build.sh unit`, and installs nothing.

To configure, build and run by hand:

```bash
# 1. configure (one time)
meson setup build_unit -Denable_unit_tests=true

# 2. build
ninja -C build_unit

# 3. run (an enable_asan build needs the runtime preloaded, see Troubleshooting)
./build_unit/tests/unit/UnitTest
```

To select cases with a GoogleTest filter:

```bash
# one suite
./build_unit/tests/unit/UnitTest --gtest_filter='St40RxRedundancyTest.*'

# one case
./build_unit/tests/unit/UnitTest \
    --gtest_filter='St20RxErrPacketsTest.WrongPtCountedAsErr'

# the err_packets cases of all media types
./build_unit/tests/unit/UnitTest --gtest_filter='*ErrPackets*'

# list the cases and run none
./build_unit/tests/unit/UnitTest --gtest_list_tests

# run the known-bug cases (UT_KNOWN_BUG in common/ut_known_bug.h) to see that they still fail
UT_RUN_KNOWN_BUGS=1 ./build_unit/tests/unit/UnitTest

# write the result as JSON, as CI does
GTEST_OUTPUT=json:unit-results/ ./build_unit/tests/unit/UnitTest
```

### FfmpegPluginUnitTest

```bash
script/mtl_build_ffmpeg_plugin.sh unit
```

This builds `ecosystem/ffmpeg_plugin/tests` in `script/build/ffmpeg_plugin_unit/` and runs `FfmpegPluginUnitTest`. Each run removes the build directory first.
It needs a C and a C++ compiler, meson, ninja and GoogleTest. It does not need MTL or FFmpeg installed: `ecosystem/ffmpeg_plugin/tests/mtl/meson.build` copies the MTL headers of the checkout, and `mtl_common_harness.c` replaces MTL and FFmpeg with stubs.

### Example: the ST 2110-20 continuation bounds regression

`St20RxHeaderValidationTest.FinalRowContinuationPastFrameDropped` gives the production RFC 4175 frame handler a continuation SRD whose second row starts after the end of its frame buffer. It needs no NIC, root, hugepages or packet injector.

```bash
meson setup build_unit -Denable_unit_tests=true
ninja -C build_unit tests/unit/UnitTest
./build_unit/tests/unit/UnitTest \
    --gtest_filter='St20RxHeaderValidationTest.FinalRowContinuationPastFrameDropped'
```

The frame has two 40-byte rows with a padded stride of 48 bytes, so it is 80 bytes. The case sends row 1 with a 12-byte first SRD and a 12-byte continuation. The original offset check accepts the first copy, but the second copy starts at byte 96.
The correct result is a negative return code and one increment of `stat_pkts_offset_dropped`. Before the continuation bound check, the case fails with `rc` equal to `0` and a drop counter equal to `0`.

`St20RxHeaderValidationTest.PaddedLineContinuationAccepted` is the positive case. It checks that the handler still accepts a valid padded continuation.

## AddressSanitizer

AddressSanitizer (ASan) covers this tier only in part:

- `./build.sh debug unit` and `MTL_BUILD_ENABLE_ASAN=true ./build.sh unit` set `-Denable_asan=true`. `lib/meson.build` adds `-fsanitize=address` to the compile arguments of `libmtl.so` only. Both commands build and run the whole suite.
- No object of `UnitTest` gets `-fsanitize=address`. So ASan does not check the production `.c` files that the harnesses `#include`. Each symbol of `libmtl.so` that `UnitTest` also defines resolves to the copy in `UnitTest`, which has no instrumentation. This copy comes from an included `.c` file or from a harness stub.
- ASan checks the symbols that `UnitTest` resolves from `libmtl.so`. They come from the files that no harness includes, for example `st2110/st_ancillary.c`.
- `build.sh` preloads the ASan runtime (`cc -print-file-name=libasan.so`), so the instrumented `libmtl.so` does not fault on an interposition at init.

To list the shadowed symbols and the symbols that come from `libmtl.so`, run `nm` on the build:

```sh
cd build_unit
nm --defined-only tests/unit/UnitTest.p/*.o | grep -oP '^\S+ [A-Z] \K\S+' | sort -u > own
nm -D --defined-only lib/libmtl.so | grep -oP '^\S+ [A-Z] \K\S+' | sort -u > dso
nm -u tests/unit/UnitTest.p/*.o | grep -oP '^ +U \K\S+' | sort -u > undef
comm -12 own dso                     # shadowed: no instrumentation
comm -12 undef dso | comm -23 - own  # resolved from libmtl.so: instrumented
```

`-Denable_asan=true` also changes the allocator API. It adds `-DMTL_HAS_ASAN` to `mtl_c_args`, next to the sanitizer flag.
With this macro, `lib/src/mt_mem.h` changes `mt_rte_zmalloc_socket()` and the related functions from `static inline` DPDK wrappers to extern allocators that count each allocation. The harness copies do not get the macro, so they compile the `static inline` form, which makes no global symbol.
The two forms have the same allocator names, but they do not collide at link time, and no linker flag is necessary.

For ASan over the code of the library, use the [integration tests](../../tests/integration_tests/). [AddressSanitizer](../debugging/asan.md) tells how to use ASan with MTL.

## Cases with a time budget

These cases start threads and have a wall-clock budget. On a busy host, a case can overrun its budget and fail. A failure that also occurs on an idle host is a defect.

<details>
<summary>The suites and cases with a budget</summary>

All the cases of these suites:

- The eight concurrency suites: `St20PipelineRxConcurrency`, `St20PipelineTxConcurrency`, `St20PipelineConcurrency`, `St20PipelineConcurrencyStress`, `St22PipelineConcurrency`, `St22PipelineConcurrencyStress`, `St30PipelineConcurrency`, `St40PipelineConcurrency`
- `St20PipelineTxBlocking`, `WaitSites/St20PipelineRxBlocking`, `St20PipelineRxBlockingConvert`, `PipelineTxWakeBlock`
- `Calls/St20TxSessionStatsCallTest`
- The `St20RxSessionLock*` suites
- The `*RxVideoCallbackTest` suites
- `MtSchQuiescentTest` and `Ends/MtSchQuiescentPassTest`

These cases of the other ST 2110-22, -30 and -40 pipeline blocking suites (`St22PipelineRxBlocking`, `St22PipelineTxBlocking`, `St22PipelineTxEncodeBlocking`, `St30PipelineRxBlocking`, `St30PipelineTxBlocking`, `St40PipelineRxBlocking`, `St40PipelineTxBlocking`):

- The 3 `*WakePostedBeforeWaitIsNotLost` cases
- The 5 `*FrameReadyWakesABlockedGet` cases
- The 2 `*FirstFrameEndsANotReadyWait` cases
- The 8 `*DestroyEndsEveryBlockedGet` cases

And these cases:

- `St22PipelineRxBlocking.WakeBlockEndsTheBlockedGetDespiteAFastPathGet`
- `St30PipelineRxBlocking.WakeBlockForABlockedGetIsNotSpentByAnotherFastPathGet`
- `St40PipelineRxBlocking.FastPathGetDoesNotStealTheWakeOfABlockedGet`
- `St20TxSessionLockTimeoutTest.GetTimeoutGivesUpOnAPassThatNeverEnds`
- `St20TxSessionStatsTest.GetDoesNotWaitForAReset`

</details>

## Add a test

For a fix, write the case first, and see it fail for the right reason before you change the library. Then:

1. Put the case in the directory of the code that it tests. Use one `.cpp` file for each feature.
2. For a session of one media type, derive a thin subclass of its fixture. Then a filter selects only the new cases.
3. To call a `static` function, use a C harness that `#include`s the production `.c` file. Put `#undef MTL_HAS_USDT` before the `#include`. Use an existing harness when one includes that file.
4. If two harnesses define the same global symbol, rename the symbol in one of them with `#define` and `#undef` around the `#include`, as `pipeline/st22p_harness.c` does. Do not add `-Wl,--allow-multiple-definition`.
5. Add each new `.cpp` file and each new harness `.c` file to `unit_sources` in [`tests/unit/meson.build`](../../tests/unit/meson.build). If you do not, the case does not build, and the suite total does not increase.
6. Use synthetic input only, with mbufs from `ut_pool()`. If the case needs a NIC or a capture, it belongs to another tier.
7. Call the `ut*_init()` function of the harness. The EAL is global to the process: the first call sets the EAL arguments, and a later call cannot change them.
8. Drain the harness ring and reset the shared state in `TearDown()`. A case must pass alone and in the suite, in any order, and when it runs again.
9. Use `GTEST_SKIP()` when the host does not have a CPU instruction set or a DPDK driver that the case needs.
10. For a known bug that a follow-up will fix, start the case with `UT_KNOWN_BUG("<reason>")` from `common/ut_known_bug.h`. The case then skips, unless `UT_RUN_KNOWN_BUGS` is set in the environment.
11. Do not wait on the wall clock. If a case with threads must have a budget, add it to [Cases with a time budget](#cases-with-a-time-budget).
12. Run `./format-coding.sh`, then `./build.sh unit`.

## CI

| Job | Workflow | Runs on | When |
| --- | --- | --- | --- |
| `unit-tests` | `.github/workflows/cicd-pr-check.yml` | a GitHub-hosted `ubuntu-22.04` VM | A pull request or a push to `main` or `maint-*` that changes a path of the `unit_tests` filter of `.github/path_filters.yml`, and each manual run |
| `unit-tests` | `.github/workflows/nightly.yml` | a GitHub-hosted `ubuntu-22.04` VM | Each nightly run with the input `unit` (default `true`) |
| `unit-tests-simd` | `.github/workflows/nightly.yml` | a self-hosted Xeon runner | Each nightly run with the input `unit` |

The `unit_tests` filter has `tests/unit/`, `lib/`, `include/`, the root meson files, `build.sh` and the DPDK inputs (`versions.env`, `patches/dpdk/`, the install scripts). It also has `ecosystem/ffmpeg_plugin/tests/`, `ecosystem/ffmpeg_plugin/mtl_common.c` and `mtl_common.h`, `script/mtl_build_ffmpeg_plugin.sh`, and the workflow files.
The `ci-result` job of `cicd-pr-check.yml` fails when a requested `unit-tests` job does not pass.

Each job uses the composite action `.github/actions/unit-tests`. It runs these steps:

1. `script/mtl_install.sh` with `SETUP_BUILD_AND_INSTALL_DPDK=1` and `MTL_INSTALL_PREFIX=<workspace>/.local_install/mtl`. This builds DPDK into the workspace and installs no MTL.
2. `./build.sh unit`, with `GTEST_OUTPUT=json:<workspace>/unit-results/`.
3. `script/mtl_build_ffmpeg_plugin.sh unit`, with the same `GTEST_OUTPUT`.

GoogleTest writes one JSON file for each binary into `unit-results/`: `UnitTest.json` and `FfmpegPluginUnitTest.json`.

The `unit-tests` job of `nightly.yml` uploads `unit-results/` as the artifact `nightly-unit-report`, also when a case fails. The `combined-report` job gives these files to `combine_all_reports.py` (`--unit-dir`).
`combined_nightly_report.html` then has a Unit summary and a section "Unit Test Results by Suite". When the nightly run expects a unit result and finds none, the report shows a FAILED row and the report job fails. [The nightly report](README.md#the-nightly-report) tells more.

A GitHub-hosted VM can have a CPU without AVX-512 VBMI2, and then the `Cvt` cases skip the SIMD levels that the CPU does not have. The `unit-tests-simd` job runs the same action on a self-hosted Xeon runner.
Then it runs `UnitTest --gtest_filter='Cvt.*'` again, and fails when the output does not show the line `CPU SIMD level: avx512_vbmi...` of `Cvt.simd_level`. The combined report does not read the results of this job.

## Troubleshooting

| Symptom | Cause | Fix |
| --- | --- | --- |
| `ASan runtime does not come first in initial library list` | A `libmtl.so` built with `enable_asan=true` started without `LD_PRELOAD=libasan.so` | Start it through `./build.sh debug unit` or `MTL_BUILD_ENABLE_ASAN=true ./build.sh unit`. Both preload the runtime. By hand: `LD_PRELOAD=$(cc -print-file-name=libasan.so) ./build_unit/tests/unit/UnitTest` |
| `libasan: failed to find runtime library` | The wrong major version of libasan, for example `.so.5` and not `.so.6` | `cc -print-file-name=libasan.so` gives the correct path |
| Linker: multiple definition of `<symbol>` | Two harness objects of `unit_sources` each `#include` a production `.c` file that defines that symbol | Rename the symbol in one of them with `#define` and `#undef` around the `#include`, as `pipeline/st22p_harness.c` does |
| A case passes alone and fails in the suite | A ring or session state of a harness was not drained | Add the cleanup to `TearDown()` of the fixture. Do not depend on the order of the cases |
| A new case passes, but the suite total did not increase | The `.cpp` file is not in `unit_sources` | Add it to [`tests/unit/meson.build`](../../tests/unit/meson.build) |
| `DpdkIavfPatch`: `librte_net_iavf.so... lacks patch <N>` | The DPDK that `UnitTest` loads was built without the MTL patches of `patches/dpdk/<version>/` | Build DPDK with `script/mtl_build_dpdk.sh`, and remove the other DPDK from `PKG_CONFIG_PATH` and the `ld.so` path |
