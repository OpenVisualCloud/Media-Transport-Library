# Fuzz Tests

The fuzz tier sends random input to the parsers of the library and finds the inputs that make them crash, leak or hang. `tests/fuzz/` holds the libFuzzer targets. Each target is one C file that gives each input to one function of `lib/src/`. A target needs no NIC, no hugepages and no root.

The other tiers are in the [test overview](README.md). The Sphinx page of the targets is [tests/doc/fuzz/index.rst](../../tests/doc/fuzz/index.rst).

## The targets

`tests/fuzz/meson.build` lists the targets in `fuzz_targets`. The file comment at the top of each source tells which function it fuzzes and with which session setup.

| Target | Source | Function | Setup | Input |
| --- | --- | --- | --- | --- |
| `st20_rx_frame_fuzz` | `st20/st20_rx_frame_fuzz.c` | `rv_handle_st20_pkt()`, the RX path of an ST 2110-20 session | `ST20_TYPE_FRAME_LEVEL`, 640x480, YUV 4:2:2 8-bit, BPM, 59.94 fps | One packet, from the Ethernet header. It ignores an input shorter than `struct st20_rfc4175_rtp_hdr` (20 bytes) or larger than the 2048-byte data room of one mbuf |
| `st22_rx_frame_fuzz` | `st22/st22_rx_frame_fuzz.c` | `rv_handle_st22_pkt()`, the RX path of an ST 2110-22 session | `ST20_TYPE_FRAME_LEVEL`, a 1920x1080 codestream, frame buffers of 1 MiB | One packet, from the Ethernet header. It ignores an input shorter than `struct st22_rfc9134_video_hdr` (58 bytes) or larger than 2048 bytes |
| `st30_rx_frame_fuzz` | `st30/st30_rx_frame_fuzz.c` | `rx_audio_session_handle_frame_pkt()`, the RX path of an ST 2110-30 session | `ST30_TYPE_FRAME_LEVEL`, PCM16, 2 channels, 48 kHz, 1 ms | One packet, from the Ethernet header, of 54 bytes (`struct st_rfc3550_audio_hdr`) or more. It uses only the first 2048 bytes. The payload length sets the packet size and the frame size of the session |
| `st40_rx_rtp_fuzz` | `st40/st40_rx_rtp_fuzz.c` | `rx_ancillary_session_handle_pkt()`, the RX path of an ST 2110-40 session | `ST40_TYPE_RTP_LEVEL`. The notify callback empties the RTP ring after each packet | One packet, from the Ethernet header. It ignores an input shorter than `struct st_rfc8331_anc_hdr` (62 bytes), and uses only the first 2048 bytes |
| `st40_ancillary_helpers_fuzz` | `st40/st40_ancillary_helpers_fuzz.c` | The public ST 2110-40 helpers `st40_set_udw()`, `st40_get_udw()`, `st40_calc_checksum()`, `st40_add_parity_bits()` and `st40_check_parity_bits()` | No EAL | The first 512 bytes go to a scratch buffer. The input also gives the word index, the word value and the word count |
| `mt_rtcp_tx_parse_fuzz` | `rtcp/mt_rtcp_tx_parse_fuzz.c` | `mt_rtcp_tx_parse_rtcp_packet()`, the NACK parser of the TX side | No EAL. The retransmit ring is empty, so the parser touches no mempool | The input goes to a fixed 2048-byte buffer, and the parser gets the length of the input. A NACK walk past the received data overflows this buffer, and ASan reports it |

The four RX targets start the EAL once for each process, with `--no-huge --no-shconf -c1 -n1 --no-pci --vdev=net_null0`. Before each input, they reset the session to the same state. Because of `-c1`, each of them runs on CPU 0, so two targets that run at the same time share one CPU. Run them one after the other.

### Logs

The RX targets set the MTL and the DPDK log level to `DEBUG`, and send each log line to `stderr`. The log shows the `MTL:` lines for the payload type and SSRC mismatches, the redundant packets and the enqueue failures. `mt_rtcp_tx_parse_fuzz` sets the MTL log level to `CRIT`. `st40_ancillary_helpers_fuzz` writes no log.

### Symbol preemption

Five of the six targets `#include` a production `.c` file, so that its `static` functions become visible. Such a target defines the same non-static symbols as `libmtl`. It needs no linker flag, because `libmtl` is a shared library and a definition in the executable preempts it. Preemption is global, so a call from inside `libmtl` also goes to the copy of the target.

This is true only while the build sets no `-fvisibility=hidden`, `-Bsymbolic` or `-fno-semantic-interposition`. These flags bind the call inside the library, and the target then loses the coverage with no error. Each target links one source file only, so two targets cannot collide.

## Build

The targets need:

- Clang with libFuzzer (`-fsanitize=fuzzer`). gcc has no libFuzzer, so `tests/fuzz/meson.build` stops the configure step with gcc. Clang 14 of Ubuntu 22.04 builds the targets. Clang 18 of Ubuntu 24.04 does not, because it rejects atomic operations in `lib/`.
- DPDK, installed as for the library build. After an install into `/usr/local`, run `sudo ldconfig`. Without it, EAL cannot load the DPDK drivers, and the targets stop at init.
- Linux.

The meson option `enable_fuzzing` (default `false`) adds `tests/fuzz/` to the build. To build the targets as CI does, with AddressSanitizer and UndefinedBehaviorSanitizer, run this from the repository root:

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

`FUZZ_BUILD_DIR` (default `build_fuzz`) changes the build directory. When the directory exists, `fuzz.sh` adds `--reconfigure`.

- With clang, use `-Db_sanitize=address`, not `-Denable_asan=true`. `lib/meson.build` looks for the gcc `libasan`, and clang does not supply it.
- By default, UBSan continues after a report. `-fno-sanitize-recover=all` makes each UBSan report a crash, so libFuzzer records the input.
- `b_sanitize` applies to the whole meson project, so the sanitizers also check `libmtl`.

`CC=clang CXX=clang++ ./build.sh release enable_fuzzing`, or `MTL_BUILD_ENABLE_FUZZING=true` with `build.sh`, also adds the targets to `build/`, with no sanitizer. `MTL_BUILD_AND_INSTALL=1 MTL_BUILD_AND_INSTALL_FUZZ=1 script/mtl_install.sh` runs this build with clang.

## Run

### All the targets

```bash
FUZZ_TIME=60 task ci:fuzz -- run
```

`fuzz.sh run` runs each `build_fuzz/tests/fuzz/*_fuzz` target, one after the other, with these options:

| Option | Value |
| --- | --- |
| `-max_total_time` | `FUZZ_TIME` seconds (default `600`) |
| `-timeout` | 60 seconds for one input |
| `-artifact_prefix` | `fuzz-report/<target>/` |
| corpus | `fuzz-corpus/<target>/` |

The output of each target goes to `fuzz-report/<target>.log`. When a target fails, `fuzz.sh` prints `::error::<target> failed` and the last 50 lines of the log, and continues with the next target. It exits with `1` when a target failed.

### One target

Give the target a writable corpus directory:

```bash
mkdir -p fuzz-corpus/st30_rx_frame_fuzz
./build_fuzz/tests/fuzz/st30_rx_frame_fuzz -max_total_time=60 fuzz-corpus/st30_rx_frame_fuzz
```

When a target finds a fault, it writes the input to a `crash-`, `leak-` or `timeout-` file. To run the target again on that input only, give the file as the argument:

```bash
./build_fuzz/tests/fuzz/st30_rx_frame_fuzz crash-<sha1>
```

### The corpus

The tree has no seed corpus. Each target starts from the inputs in its corpus directory, and libFuzzer adds each input that reaches new code. On a development host, keep `fuzz-corpus/` from one run to the next.

In CI, the Actions cache keeps `fuzz-corpus/`. Each run restores the newest entry with the key prefix `fuzz-corpus-`. Only a passed run on `main` saves the corpus, with the key `fuzz-corpus-<run id>`. A pull request reads the corpus of `main`, but does not save its own. So its entries do not push the corpus of `main` out of the 10 GB cache of the repository.

### Pytest

`tests/acceptance/fuzzing/test_fuzzing.py` runs each target of `tests/fuzz/meson.build` as one pytest case, for `MTL_FUZZ_TEST_RUNS` inputs (default 500000), from an empty corpus. It skips a target that is not built. `MTL_FUZZ_BUILD_DIR` (default `build`) selects the build directory. Run it from the repository root, in the Python environment of the acceptance tests:

```bash
MTL_FUZZ_BUILD_DIR=build_fuzz pytest tests/acceptance/fuzzing/test_fuzzing.py
```

The libFuzzer and MTL output goes to `tests/acceptance/logs/latest/pytest.log`. No CI job runs this case.

## CI

The composite action `.github/actions/fuzz-tests` runs on a GitHub-hosted `ubuntu-22.04` VM. It runs these steps:

1. `script/mtl_install.sh` with `SETUP_BUILD_AND_INSTALL_DPDK=1`: the dependencies and DPDK.
2. `sudo ldconfig`.
3. Restore `fuzz-corpus/` from the Actions cache.
4. `task ci:fuzz -- build`.
5. `task ci:fuzz -- run`, with `FUZZ_TIME` from the input `fuzz_time` of the action.
6. Save `fuzz-corpus/`, only on `main` and only when the run passed.
7. Upload `fuzz-report/` as the artifact `fuzz-report`, also when a target failed.

| Workflow | Job | When | Time for each target | Job timeout |
| --- | --- | --- | --- | --- |
| `.github/workflows/cicd-pr-check.yml` | `fuzz-tests` | A pull request to `main` or `maint-*` that changes a path of the `fuzz_tests` filter of `.github/path_filters.yml`, and each manual run. A push does not run it | 60 s | 30 min |
| `.github/workflows/nightly.yml` | `fuzz-tests` | Each nightly run with the input `fuzz` (default `true`) | 600 s | 120 min |
| `.github/workflows/base_build.yml` | `ubuntu-debug` | A change of the `base_build` filter | No run: it only builds the targets with clang (`MTL_BUILD_AND_INSTALL_FUZZ=1`), with no sanitizer | 60 min |

The `fuzz_tests` filter has `lib/`, `include/`, `tests/fuzz/`, the root meson files, `VERSION`, `Taskfile.yml`, `fuzz.sh`, the DPDK inputs and the workflow files. Each target includes a production `.c` file and links `libmtl`, so each file of `lib/` can change a target.

The `ci-result` job of `cicd-pr-check.yml` always runs, also when the filter skips the fuzz job. It is the branch protection check, and it fails when a requested `fuzz-tests` job does not pass.

The `fuzz-report` artifact holds one `<target>.log` with the libFuzzer output, and one `<target>/` directory with the inputs that caused a fault. To find the cause, download the input and run the target on it, as [One target](#one-target) shows.

## Add a target

1. Write `tests/fuzz/<area>/<name>_fuzz.c` with the entry point `int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)`. The name must end with `_fuzz`, because `fuzz.sh` runs only `tests/fuzz/*_fuzz`.
2. Start the file with a comment that tells which function the target fuzzes, with which session setup, and which inputs it ignores.
3. To call a `static` function, put `#undef MTL_HAS_USDT` and then `#include` the production `.c` file.
4. If the function needs DPDK, start the EAL and make the mbuf pool and the rings once, on the first input. Use the EAL arguments of the other RX targets.
5. Reset the session state before each input, so that each input starts from the same state.
6. Ignore an input that is too short for the header, and limit the input to the size of the buffer.
7. Free each mbuf and each allocation before the function returns. libFuzzer reports a leak as a fault.
8. Add `['<name>_fuzz', '<area>/<name>_fuzz.c']` to `fuzz_targets` in `tests/fuzz/meson.build`. Keep this form: `test_fuzzing.py` reads the list with a regular expression.
9. Build the targets and run the new one for 60 s, as [Build](#build) and [Run](#run) show.

The `fuzz_tests` filter already has `lib/`, `include/` and `tests/fuzz/`, so a pull request that adds a target runs the fuzz job.
