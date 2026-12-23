# Unit Tests

The unit tier tests the library code in one process, with no NIC, no PTP clock, no hugepages and no root. It has three GoogleTest binaries:

- `UnitTest`, from `tests/unit/`. It calls the code of `lib/` directly: the RX and TX sessions, the pipelines, the device layer, the scheduler, PTP, DMA and the format code. It uses real DPDK mbufs from an EAL with no hugepages.
- `FfmpegPluginUnitTest`, from `ecosystem/ffmpeg_plugin/tests/`. It tests `ecosystem/ffmpeg_plugin/mtl_common.c`, with stubs for MTL and FFmpeg.
- `RxTxAppUnitTest`, from `tests/tools/RxTxApp/tests/`. It tests the fast metadata mode of RxTxApp, with fakes for the session calls of the library.

[Unit tests: build and run](../development/unit_quickstart.md) tells how to build and run them. The other tiers are in the [test overview](README.md).

## What the unit tier tests

| Property | Value |
| --- | --- |
| Hardware | None: no NIC, no PTP clock, no hugepages |
| Privileges | None: a regular user runs it |
| Code under test | The production `.c` files of `lib/src/`, not a separate test build |
| Input | Synthetic packets and frames. Some cases start threads |
| Isolation | One EAL for each process (`ut_eal_init()`). Each case resets the harness ring and the session state |
| Memory check | Partial: see [AddressSanitizer coverage](#addresssanitizer-coverage) |

`UnitTest` covers the RX side of ST 2110-20, -22, -30 and -40, and the pipeline layer above the sessions. On the TX side, it covers the parts that a harness reaches: the `*_tx/`, `datapath/`, `dma/`, `dev/`, `main/` and `cni/` rows of the [layout](#layout-of-testsunit). Packet build and queue on a real NIC, hardware DMA engines, AF_XDP and multi-process cases are out of scope.
The [integration tests](integration.md) and the [acceptance tests](acceptance.md) cover them.

Some cases skip when the host does not have what they need:

- A case that needs a CPU instruction set, such as AVX-512 VBMI2, skips on a CPU without it.
- A case that needs a DPDK driver, such as `dma_skeleton`, skips on a DPDK built without it.
- `DpdkIavfPatch` skips on a DPDK that is not an MTL-patched DPDK 26.07 or later, and when EAL loads no iavf driver. When it runs, it checks that the iavf driver has the MTL patches of `patches/dpdk/`.

A failed case is a defect of the library. The one exception is a case with a wall-clock budget, which can fail on a busy host. If it also fails on an idle host, it is a defect. [Cases with a time budget](../development/unit_quickstart.md#cases-with-a-time-budget) lists them. No other case has a budget, and no case depends on network timing.

## Layout of tests/unit

Each directory holds the harnesses and the cases of one part of `lib/src/`. The counts come from `UnitTest --gtest_list_tests` at the time of writing.

| Directory | What it tests | Suites | Cases |
| --- | --- | --- | --- |
| `common/` | The [shared helpers](#shared-helpers), `mt_bitmap`, the mempool helpers of `mt_util.c`, and the TX ring model of `ut_tx_ring.c` against the DPDK iavf code that it ports | 3 | 19 |
| `dev/` | `mt_dev.c`: RX and TX descriptors, TX pools, reclaim, flush, done cleanup, RSS RETA, devargs, the EAL arguments and driver directory, link poll, port stats and their lock, the rate limit (`mt_dev_pacing_test.cpp`, `mt_dev_set_tx_bps_test.cpp`), igc and ixgbe timesync. `mt_flow.c`: retry and the iavf VF reset. The MTL patches of the DPDK iavf driver | 35 | 247 |
| `datapath/` | `mt_dp_socket.c`: the kernel socket TX and RX paths over loopback. `mt_queue.c`: RX queue selection without a flow | 3 | 4 |
| `dma/` | The IOVA map table (`mt_map_add()`, `mt_map_remove()`). The `MTL_FLAG_DMA_AUTO` probe of `mt_dma.c` and `mt_dma_auto.c`, over a fake PCI device tree. The DMA converters, through the software `dma_skeleton` dmadev of DPDK: the CPU fallback of le10-to-be10 over a fake DMA device, and the be12-to-yuv422p12le VBMI converter | 5 | 40 |
| `fmt/` | The color format conversions (`Cvt`: each SIMD level against the scalar code), the format, frame and frame rate API, `st_frame_period_ns()` | 13 | 55 |
| `main/` | `mt_main.c`: TSC calibration, the `mtl_init()` parameter checks, the Sapphire Rapids tuning, the version, memcpy and media clock API, the IPC send to MtlManager, the admin thread (session migration, wake) | 12 | 64 |
| `cni/` | `mt_cni.c`, `mt_dhcp.c`: the bounds of the CNI RX dispatch of control frames | 7 | 34 |
| `ptp/` | `mt_ptp.c`: the servo, the delta adjustment, user sync, the delta calculation, T3, the parse bounds | 9 | 39 |
| `sch/` | `mt_sch.c`: the scheduler API, the memory policy, the loop average, the file lock, the lcore allocation (also in shared memory), the quiescent state | 9 | 21 |
| `session/` | The cases of more than one media type: the same `USER_TIMESTAMP` on ST 2110-20, -30, -40 and -41 TX, the IP rules of a redundant RX session | 2 | 27 |
| `session/st20/` | ST 2110-20 and ST 2110-22 RX: slots, redundancy, bitmap, header validation, reorder, stats, the timing parser (`tp_*`), pcap dump, DMA offload, the external frame API, the session lock, header split | 59 | 342 |
| `session/st20_tx/` | ST 2110-20 TX and the video transmitter: epoch, pacing, RL pacing (`rl_*`), TSC and PTP pacing (`trs_*`), frame completion, the destination update, the rate limit lookup, zero copy, packet builders, link down, the RTP timestamp, stats | 123 | 1372 |
| `session/st30/` | ST 2110-30 RX: redundancy, timestamps, header validation, stats, reorder, corruption, bitmap bounds | 10 | 78 |
| `session/st30_tx/` | ST 2110-30 TX: pacing, the RL pads and profiling, link down, the redundant allocation | 10 | 83 |
| `session/st40/` | ST 2110-40 RX: redundancy, timestamps, the F bits, the marker, frame assembly, the RFC 8331 codec, fast metadata and its [bit patterns](#shared-helpers). Also the TX parity check | 20 | 269 |
| `session/st40_tx/` | ST 2110-40 TX: pacing, the packet builders (also in the fast metadata mode, with its [bit patterns](#shared-helpers)), the redundant allocation | 27 | 227 |
| `session/rtcp/` | `mt_rtcp.c`: the NACK parse bounds, a NACK attack, the copy pool, the buffer reset | 5 | 41 |
| `pipeline/` | `st20p`, `st22p`, `st30p` and `st40p`, RX and TX: blocking get, concurrency, packet convert, external frame release, callbacks, the plugin session of `st_plugin.c` | 62 | 316 |
| Total | | 414 | 3278 |

`FfmpegPluginUnitTest` has 54 cases in one suite, `FfmpegMtlCommonTest`, at the time of writing. They test the device and session options, the port and IP checks, the pacing and quality maps, the software clock, and the shared MTL handle of the devices.

`RxTxAppUnitTest` has 39 cases in three suites, `RxTxAppFmd*`, at the time of writing. They test RxTxApp: the json keys, the TX chunking and the RX verdict of an ST 2110-41 fast metadata session.
The pytest acceptance suite uses this verdict, so a fault in it can hide a fault in the library.
`tests/tools/RxTxApp/tests/fmd_harness.c` compiles `parse_json.c`, `tx_st40p_app.c`, `rx_st40p_app.c` and `rx_ancillary_app.c` in place, and a `#define` replaces each library call of these files with a fake.
A static archive holds the RxTxApp sources, with `main` renamed, for the link. The link takes no member of the four files, because the harness defines each of their symbols.
The app threads run on the test thread. The RxTxApp meson project builds it with `-Denable_unit_tests=true`, with the flags of RxTxApp, against an installed MTL.

## The harness pattern

A harness is a C file (`*_harness.c`) that gives the C++ cases a small C API. The C++ cases cannot include most internal headers of `lib/src/`, because these headers are C only. For example, some use the C++ keyword `new` as an identifier.

Most harnesses `#include` a production `.c` file, so that its `static` functions are visible in the harness. For example, `session/st40_harness.c` has these lines:

```c
#undef MTL_HAS_USDT
#include "common/ut_common.h"
#include "st2110/st_rx_ancillary_session.c"
```

Other harnesses, such as `dma/mt_map_harness.c` and `main/mt_instance_harness.c`, include no `.c` file. They call internal functions of `libmtl.so` through the C headers.

The rules of a harness that includes a production `.c` file:

- `#undef MTL_HAS_USDT` comes before the `#include`, so that the copy has no link references to the USDT probe semaphores.
- The included file also defines the non-static symbols of `libmtl.so`. `UnitTest` links `libmtl.so`, and the definition in the executable preempts the one in the shared library, also for a call from inside `libmtl.so`. So the harness copy shadows the production symbol for the whole binary.
- Two harnesses must not define the same global symbol. When they would, one of them renames the symbol with `#define` and `#undef` around the `#include`. `pipeline/st22p_harness.c` renames `st22_rx_put_framebuff` to a local stub in this way.
- `tests/unit/meson.build` does not set `-Wl,--allow-multiple-definition`. A real duplicate fails the link.
- A harness replaces a dependency with a stub at a seam: a `#define` rename, a stub function, or a simulated clock (`main/tsc_calibrate_harness.c`).

`tests/unit/meson.build` also sets these link options of `UnitTest`:

- `-Wl,--disable-new-dtags` and a build rpath to the library directory of DPDK. `rte_eal_init()` loads each driver of `RTE_EAL_PMD_PATH`. With a second DPDK on the `ld.so` path, a bus library can load twice, and its constructor stops the process. The `DT_RPATH` keeps the process on the DPDK that the binary compiled against.
- The compiler hardening flags of [the Advanced Build Guide](../getting_started/build_advanced.md), on Linux.
- The `gpu_direct` library, when meson finds it, because the included production files reference `gpu_allocate_shared_buffer`.

### AddressSanitizer coverage

`-Denable_asan=true` adds `-fsanitize=address` to `libmtl.so` only (`lib/meson.build`). No object of `UnitTest` gets it. [AddressSanitizer](../development/unit_quickstart.md#addresssanitizer) tells which build sets it.

- ASan does not check the production `.c` files that the harnesses `#include`. Each symbol that `UnitTest` also defines resolves to the copy in `UnitTest`, which has no instrumentation.
- ASan checks the symbols that `UnitTest` resolves from `libmtl.so`. They come from the files that no harness includes, for example `st2110/st_ancillary.c`.
- `-Denable_asan=true` also adds `-DMTL_HAS_ASAN` to `mtl_c_args`. With it, `lib/src/mt_mem.h` changes `mt_rte_zmalloc_socket()` and the related functions from `static inline` DPDK wrappers to extern allocators that count each allocation. The harness copies do not get the macro and compile the `static inline` form, which makes no global symbol. So the two forms do not collide at link time.

For ASan over the library code, use the [integration tests](integration.md). [AddressSanitizer](../debugging/asan.md) tells how to use ASan with MTL.

### Shared helpers

| File in `common/` | What it gives |
| --- | --- |
| `ut_common.h`, `ut_common.c` | `ut_eal_init()`: the EAL, once for each process (`--no-huge --no-shconf -c1 -n1 --no-pci`). `ut_pool()`, `ut_ring_create()`, `ut_ring_drain()`. The HW RX timestamp field. `ut_guarded_copy()`: a copy that ends at a `PROT_NONE` page, so a read past it faults. `ut_rte_alloc_count()`. A fake TSC (`ut_clock_*`) for the `mt_get_tsc()` seams |
| `ut_fault.h`, `ut_fault.c` | Fault injection for the attach tests: when armed, the N-th call that can fail at a seam fails. It also counts each resource that a seam gives or takes back |
| `ut_tx_ring.h`, `ut_tx_ring.c` | A model of the TX ring of the DPDK Intel drivers, ported from DPDK 26.07 |
| `ut_known_bug.h` | `UT_KNOWN_BUG(reason)`: see [Add a test](#add-a-test) |

`tests/common/st41_fmd_patterns.h` holds one table of ST 2110-41 fast metadata payloads, with the first header word of each written by hand. The `St41/` cases of `session/st40/` and `session/st40_tx/` send each pattern that applies through the TX or the RX session, as one named case.

The cases of one media type share a fixture: `session/st20/st20_rx_test_base.h`, `session/st30/st30_rx_test_base.h` and `session/st40/st40_rx_test_base.h`. Each feature file derives a thin subclass, for example `class St20RxSlotTest : public St20RxBaseTest {};`. So `--gtest_filter='St20RxSlotTest.*'` selects only the cases of that feature.

## Add a test

For a fix, write the case first. See it fail for the right reason before you change the library. Then obey these rules:

1. Put the case in the directory of the code that it tests. Use one `.cpp` file for each feature.
2. For a session of one media type, derive a thin subclass of its fixture. Then a filter selects only the new cases.
3. To call a `static` function, use a C harness that obeys the [harness rules](#the-harness-pattern). Use an existing harness when one includes that file.
4. Add each new `.cpp` file and each new harness `.c` file to `unit_sources` in [`tests/unit/meson.build`](../../tests/unit/meson.build). If you do not, the case does not build, and the suite total does not increase.
5. Use synthetic input only, with mbufs from `ut_pool()`. A case that needs a NIC or a capture belongs to another tier.
6. Call the `ut*_init()` function of the harness. The EAL is global to the process: the first call sets the EAL arguments, and a later call cannot change them.
7. Drain the harness ring and reset the shared state in `TearDown()`. A case must pass alone, in the suite, in any order, and when it runs again.
8. Use `GTEST_SKIP()` when the host does not have a CPU instruction set or a DPDK driver that the case needs.
9. For a known bug that a follow-up will fix, start the case with `UT_KNOWN_BUG("<reason>")`. The case then skips, unless `UT_RUN_KNOWN_BUGS` is set in the environment.
10. Do not wait on the wall clock. If a case with threads must have a budget, add it to [Cases with a time budget](../development/unit_quickstart.md#cases-with-a-time-budget).
11. Run `./format-coding.sh`, then `./build.sh unit`.

A regression case pins one fault, and a positive case next to it pins the valid input. For example, `St20RxHeaderValidationTest.FinalRowContinuationPastFrameDropped` uses a frame of two 40-byte rows with a padded stride of 48 bytes, so 80 bytes. Row 1 has a 12-byte first SRD and a 12-byte continuation, so the second copy starts at byte 96.
The case expects a negative return code and one increment of `stat_pkts_offset_dropped`. Before the continuation bound check, it failed with `rc` equal to `0` and no drop. `PaddedLineContinuationAccepted` checks that the handler still accepts a valid padded continuation.
