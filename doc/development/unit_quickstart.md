# Unit Tests: Build and Run

[Unit tests](../tests/unit.md) tells what the unit tier tests, how the harnesses work, and how to add a test.

## UnitTest

From the repository root:

```bash
./build.sh unit
```

This configures `build_unit/` with `-Denable_unit_tests=true`, builds it and runs `build_unit/tests/unit/UnitTest`. It is a release build with no AddressSanitizer. The suite runs in about one minute on a Xeon server, at the time of writing.

- When `MTL_INSTALL_PREFIX` is set, `build.sh` finds the DPDK that `script/mtl_build_dpdk.sh` installed beside the prefix. You do not have to set `PKG_CONFIG_PATH`.
- `MTL_BUILD_AND_INSTALL=1 MTL_BUILD_AND_INSTALL_UNIT_TESTS=1 script/mtl_install.sh` also runs `./build.sh unit`, and installs nothing.

To configure, build and run by hand:

```bash
meson setup build_unit -Denable_unit_tests=true   # one time
ninja -C build_unit
./build_unit/tests/unit/UnitTest                  # an enable_asan build: see AddressSanitizer
```

## Select cases

```bash
# one suite
./build_unit/tests/unit/UnitTest --gtest_filter='St40RxRedundancyTest.*'
# one case
./build_unit/tests/unit/UnitTest --gtest_filter='St20RxErrPacketsTest.WrongPtCountedAsErr'
# the err_packets cases of all media types
./build_unit/tests/unit/UnitTest --gtest_filter='*ErrPackets*'
# list the cases and run none
./build_unit/tests/unit/UnitTest --gtest_list_tests
# run the UT_KNOWN_BUG cases, to see that they still fail
UT_RUN_KNOWN_BUGS=1 ./build_unit/tests/unit/UnitTest
# write the result as JSON, as CI does
GTEST_OUTPUT=json:unit-results/ ./build_unit/tests/unit/UnitTest
```

## FfmpegPluginUnitTest

```bash
script/mtl_build_ffmpeg_plugin.sh unit
```

This removes and builds `script/build/ffmpeg_plugin_unit/` from `ecosystem/ffmpeg_plugin/tests`, and runs `FfmpegPluginUnitTest`. It needs a C and a C++ compiler, meson, ninja and GoogleTest. It does not need MTL or FFmpeg installed: `ecosystem/ffmpeg_plugin/tests/mtl/meson.build` copies the MTL headers of the checkout, and `mtl_common_harness.c` gives the stubs.

## AddressSanitizer

The first two commands make a debug build with `-Denable_asan=true`. When they run `UnitTest`, they preload the ASan runtime, so the instrumented `libmtl.so` does not fault on an interposition at init. The third command does the preload by hand:

```bash
./build.sh debug unit
MTL_BUILD_ENABLE_ASAN=true ./build.sh unit
LD_PRELOAD=$(cc -print-file-name=libasan.so) ./build_unit/tests/unit/UnitTest
```

ASan checks `libmtl.so` only, not the `UnitTest` objects: [AddressSanitizer coverage](../tests/unit.md#addresssanitizer-coverage) tells why. To list the shadowed symbols and the symbols that come from `libmtl.so`:

```sh
cd build_unit
nm --defined-only tests/unit/UnitTest.p/*.o | grep -oP '^\S+ [A-Z] \K\S+' | sort -u > own
nm -D --defined-only lib/libmtl.so | grep -oP '^\S+ [A-Z] \K\S+' | sort -u > dso
nm -u tests/unit/UnitTest.p/*.o | grep -oP '^ +U \K\S+' | sort -u > undef
comm -12 own dso                     # shadowed: no instrumentation
comm -12 undef dso | comm -23 - own  # resolved from libmtl.so: instrumented
```

## ThreadSanitizer

`StFramePoolTest` tests the locks and atomics that all the pipelines share. Its two stress cases take less than 2 s in the normal suite. ThreadSanitizer also finds a wrong memory order in them, which a pass on x86 does not show:

```bash
meson setup build_tsan -Denable_unit_tests=true -Db_sanitize=thread -Db_lundef=false \
  -Dc_args='-Wno-tsan -Wno-stringop-truncation'
ninja -C build_tsan tests/unit/UnitTest
setarch -R ./build_tsan/tests/unit/UnitTest --gtest_filter='StFramePoolTest.*'
```

`setarch -R` turns address randomization off. Without it, some kernels stop the program with `unexpected memory mapping`.

## Cases with a time budget

These cases start threads and have a wall-clock budget. On a busy host, a case can overrun its budget and fail. A failure that also occurs on an idle host is a defect.

<details>
<summary>The suites and cases with a budget</summary>

- All the cases of these suites: `StFramePoolTest`, `St20PipelineRxConcurrency`, `St20PipelineTxConcurrency`, `St20PipelineConcurrency`, `St20PipelineConcurrencyStress`, `St22PipelineConcurrency`,
  `St22PipelineConcurrencyStress`, `St30PipelineConcurrency`, `St40PipelineConcurrency`, `St20PipelineTxBlocking`, `WaitSites/St20PipelineRxBlocking`, `St20PipelineRxBlockingConvert`,
  `PipelineTxWakeBlock`, `Calls/St20TxSessionStatsCallTest`, `MtSchQuiescentTest`, `Ends/MtSchQuiescentPassTest`, each `St20RxSessionLock*` suite and each `*RxVideoCallbackTest` suite.
- In `St22PipelineRxBlocking`, `St22PipelineTxBlocking`, `St22PipelineTxEncodeBlocking`, `St30PipelineRxBlocking`, `St30PipelineTxBlocking`, `St40PipelineRxBlocking` and `St40PipelineTxBlocking`: the 3 `*WakePostedBeforeWaitIsNotLost` cases, the 5 `*FrameReadyWakesABlockedGet` cases, the 2 `*FirstFrameEndsANotReadyWait` cases and the 8 `*DestroyEndsEveryBlockedGet` cases.
- `St22PipelineRxBlocking.WakeBlockEndsTheBlockedGetDespiteAFastPathGet`, `St30PipelineRxBlocking.WakeBlockForABlockedGetIsNotSpentByAnotherFastPathGet`, `St40PipelineRxBlocking.FastPathGetDoesNotStealTheWakeOfABlockedGet`, `St20TxSessionLockTimeoutTest.GetTimeoutGivesUpOnAPassThatNeverEnds` and `St20TxSessionStatsTest.GetDoesNotWaitForAReset`.

</details>

## CI

Each job runs `.github/actions/unit-tests`: `script/mtl_install.sh` builds DPDK into the workspace, then `./build.sh unit` and `script/mtl_build_ffmpeg_plugin.sh unit` write `UnitTest.json` and `FfmpegPluginUnitTest.json` to `unit-results/`.

| Job | Workflow | Runs on | When |
| --- | --- | --- | --- |
| `unit-tests` | `cicd-pr-check.yml` | GitHub-hosted `ubuntu-22.04` | A pull request or a push to `main` or `maint-*` that changes a path of the `unit_tests` filter of `.github/path_filters.yml`, and each manual run. `ci-result` fails when this job does not pass |
| `unit-tests` | `nightly.yml` | GitHub-hosted `ubuntu-22.04` | Each nightly run with the input `unit` (default `true`). The artifact `nightly-unit-report`, also of a failed run, goes into [the nightly report](../tests/README.md#the-nightly-report) |
| `unit-tests-simd` | `nightly.yml` | A self-hosted Xeon runner | Each nightly run with the input `unit`. It runs `--gtest_filter='Cvt.*'` again, and fails when the output has no `CPU SIMD level: avx512_vbmi` line |

## Troubleshooting

| Symptom | Cause | Fix |
| --- | --- | --- |
| `ASan runtime does not come first in initial library list` | An `enable_asan` build started without the ASan runtime preloaded | Preload it, as [AddressSanitizer](#addresssanitizer) shows |
| `libasan: failed to find runtime library` | The wrong major version of libasan, for example `.so.5` and not `.so.6` | Use the path that `cc -print-file-name=libasan.so` gives |
| Linker: multiple definition of `<symbol>` | Two harnesses `#include` a production `.c` file that defines that symbol | Rename the symbol in one of them with `#define` and `#undef` around the `#include`, as `pipeline/st22p_harness.c` does |
| A case passes alone and fails in the suite | A harness ring or session state was not drained | Add the cleanup to `TearDown()` of the fixture |
| A new case passes, but the suite total did not increase | The `.cpp` file is not in `unit_sources` | Add it to [`tests/unit/meson.build`](../../tests/unit/meson.build) |
| `DpdkIavfPatch`: `librte_net_iavf.so... lacks patch <N>` | `UnitTest` loads a DPDK built without the MTL patches of `patches/dpdk/<version>/` | Build DPDK with `script/mtl_build_dpdk.sh`. Remove the other DPDK from `PKG_CONFIG_PATH` and the `ld.so` path |
