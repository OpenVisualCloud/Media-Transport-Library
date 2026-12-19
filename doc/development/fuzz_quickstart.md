# Fuzz Tests: Build and Run

[Fuzz tests](../tests/fuzz.md) tells what each target fuzzes, how the targets work, and how to add a target.

## Requirements

- Clang with libFuzzer (`-fsanitize=fuzzer`). gcc has no libFuzzer, so `tests/fuzz/meson.build` stops the configure step with gcc. Clang 14 of Ubuntu 22.04 builds the targets. Clang 18 of Ubuntu 24.04 does not, because it rejects atomic operations in `lib/`.
- DPDK, installed as for the library build. After an install into `/usr/local`, run `sudo ldconfig`. Without it, EAL cannot load the DPDK drivers, and the targets stop at init.
- Linux.

## Build

To build the targets as CI does, with AddressSanitizer and UndefinedBehaviorSanitizer, run this from the repository root:

```bash
task ci:fuzz -- build
```

The task runs `.github/scripts/ci/fuzz/fuzz.sh build`, which runs these commands:

```bash
CC=clang CXX=clang++ meson setup build_fuzz . \
  -Denable_fuzzing=true -Db_sanitize=address,undefined -Db_lundef=false \
  -Dc_args=-fno-sanitize-recover=all
ninja -C build_fuzz
```

- `FUZZ_BUILD_DIR` (default `build_fuzz`) changes the build directory. When the directory exists, `fuzz.sh` adds `--reconfigure`.
- With clang, use `-Db_sanitize=address`, not `-Denable_asan=true`. `lib/meson.build` looks for the gcc `libasan`, and clang does not supply it.
- `-fno-sanitize-recover=all` makes each UBSan report a crash, so libFuzzer records the input. `b_sanitize` applies to the whole meson project, so the sanitizers also check `libmtl`.

With no sanitizer, `CC=clang CXX=clang++ ./build.sh release enable_fuzzing` adds the targets to `build/`. `MTL_BUILD_ENABLE_FUZZING=true` with `build.sh` does the same. `MTL_BUILD_AND_INSTALL=1 MTL_BUILD_AND_INSTALL_FUZZ=1 script/mtl_install.sh` runs this build with clang.

## Run all targets

```bash
FUZZ_TIME=60 task ci:fuzz -- run
```

`fuzz.sh run` first runs `build_fuzz/tests/fuzz/st41_fmd_seeds`, which writes the ST 2110-41 seeds into `fuzz-corpus/st40_rx_rtp_fuzz/`.
Then it runs each `build_fuzz/tests/fuzz/*_fuzz` target, one after the other. Each target gets `-max_total_time=<FUZZ_TIME>` (default `600` seconds), `-timeout=60` (for one input), `-artifact_prefix=fuzz-report/<target>/` and the corpus `fuzz-corpus/<target>/`. Do not run two RX targets at the same time: they share CPU 0.

When a target fails, `fuzz.sh` prints `::error::<target> failed` and the last 50 lines of its log, and continues with the next target. It exits with `1` when a target failed.

## Run one target

1. Make a writable corpus directory: `mkdir -p fuzz-corpus/st30_rx_frame_fuzz`.
2. Run the target: `./build_fuzz/tests/fuzz/st30_rx_frame_fuzz -max_total_time=60 fuzz-corpus/st30_rx_frame_fuzz`.
3. If the target writes a `crash-`, `leak-` or `timeout-` file, run it on that input only: `./build_fuzz/tests/fuzz/st30_rx_frame_fuzz crash-<sha1>`.

## The corpus

Keep `fuzz-corpus/` from one run to the next. Each run starts from it and adds each input that reaches new code. [The corpus](../tests/fuzz.md#the-corpus) tells how CI keeps it.

## Logs

- `fuzz.sh run` writes the output of each target to `fuzz-report/<target>.log`, and each input that caused a fault to `fuzz-report/<target>/`.
- An RX target writes the MTL and DPDK logs at the level `DEBUG` to `stderr`. They show the `MTL:` lines for the payload type and SSRC mismatches, the redundant packets and the enqueue failures.
- `mt_rtcp_tx_parse_fuzz` sets the MTL log level to `CRIT`. `st40_ancillary_helpers_fuzz` writes no log.

## Pytest

`tests/acceptance/fuzzing/test_fuzzing.py` runs each target of `tests/fuzz/meson.build` as one pytest case, for `MTL_FUZZ_TEST_RUNS` inputs (default 500000), from an empty corpus. It skips a target that is not built. `MTL_FUZZ_BUILD_DIR` (default `build`) selects the build directory. Run it from the repository root, in the Python environment of the acceptance tests:

```bash
MTL_FUZZ_BUILD_DIR=build_fuzz pytest tests/acceptance/fuzzing/test_fuzzing.py
```

The output goes to `tests/acceptance/logs/latest/pytest.log`. No CI job runs this case.

## CI

`.github/actions/fuzz-tests` runs on a GitHub-hosted `ubuntu-22.04` VM. It installs DPDK, runs `sudo ldconfig` and restores the corpus. Then it runs `task ci:fuzz -- build` and `task ci:fuzz -- run`, with `FUZZ_TIME` from its input `fuzz_time`. It saves the corpus only after a passed run on `main`. It uploads `fuzz-report/` as the artifact `fuzz-report`, also when a target failed.

| Workflow | Job | When | Time for each target | Job timeout |
| --- | --- | --- | --- | --- |
| `cicd-pr-check.yml` | `fuzz-tests` | A pull request to `main` or `maint-*` that changes a path of the `fuzz_tests` filter of `.github/path_filters.yml`, and each manual run. A push does not run it | 60 s | 30 min |
| `nightly.yml` | `fuzz-tests` | Each nightly run with the input `fuzz` (default `true`) | 600 s | 120 min |
| `base_build.yml` | `ubuntu-debug` | A change of the `base_build` filter | No run: it builds the targets with clang and no sanitizer (`MTL_BUILD_AND_INSTALL_FUZZ=1`) | 60 min |

`ci-result` of `cicd-pr-check.yml` always runs, also when the filter skips the fuzz job. It is the branch protection check, and it fails when a requested `fuzz-tests` job does not pass. To find the cause of a fault, download the `fuzz-report` artifact and run the target on the input, as [Run one target](#run-one-target) shows.
