---
description: "Running, debugging, and interpreting MTL integration tests (gtest / KahawaiTest). Covers test binaries, CLI flags, test suites, pacing modes, and failure patterns."
applyTo: "tests/integration_tests/**,.github/scripts/gtest.sh"
---

# MTL Integration Tests (gtest) — Agent Instructions

## Binaries

| Binary | Location | Purpose |
|--------|----------|---------|
| `KahawaiTest` | `build/tests/KahawaiTest` | Main integration tests |

## CLI Flags

```text
--p_port <BDF>          Primary (producer) port (or kernel:lo)
--r_port <BDF>          Receiver port (or kernel:lo)
--port_list <B1,...>    Comma-separated list of up to 4 ports
--p_sip <IP>            Primary station IP (auto-generated if omitted)
--lcores <list>         DPDK lcore list
--dma_dev <p>,<r>       DMA devices (auto-probed when omitted)
--log_level <lvl>       debug | info | notice | warning | error
--afxdp_zc_disable      Disable AF_XDP zero-copy
--dhcp                  Enable DHCP on ports
--spr_tuning <mode>     auto (default: on for Sapphire/Emerald/Granite Rapids, Intel family 19+) | on | off
--single_process        Disable automatic child-process dispatch for NoCtxTest
--list_marks            Print every test case with its api/feature/checks/summary markings
--gtest_filter=<pat>    Filter tests (supports wildcards)
--gtest_list_tests      List tests without running
```

### Removed Legacy CLI Flags (Flag-to-Profile Mapping)

Legacy mode flags are rejected with an error instead of being silently ignored:

| Removed Flag(s) | Replacement |
|-----------------|-------------|
| `--pacing_way`, `--tsc`, `--iova_mode`, `--rss_mode`, `--multi_src_port` | `NoCtxTest.init_mode_pacing_*` and `NoCtxTest.init_mode_iova_pa_*` (`gtest_runner.py --group init_modes`) |
| `--hdr_split` | `NoCtxTest.init_mode_st20_rx_hdr_split` |
| `--ptp` | `NoCtxTest.init_mode_hw_ptp_clock` |
| `--queue_cnt` | `NoCtxTest.tx_queue_cnt_24` and `NoCtxTest.init_*_queues` |
| `--nb_tx_desc`, `--nb_rx_desc`, `--sch_session_quota` | `NoCtxTest.init_mode_rxtx_desc_and_quota` |
| `--mono_pool`, `--tx_mono_pool`, `--rx_mono_pool`, `--tx_no_chain` | `NoCtxTest.init_mode_mono_pool_and_no_chain`, `NoCtxTest.st20p_*mono_pool*` |
| `--rx_separate_lcore`, `--cni_thread`, `--tasklet_thread`, `--allow_across_numa_core` | `NoCtxTest.init_mode_tasklet_cni_and_separate_lcore` |
| `--migrate_enable`, `--migrate_disable` | `NoCtxTest.init_mode_video_migrate_enable_disable` |
| `--rxtx_simd_512` | `NoCtxTest.init_mode_rxtx_simd_512` |
| `--audio_tx_pacing` | `St30_tx.audio_pacing_ways` |
| `--dma_auto` | DMA devices are probed automatically |
| `--level` | All compiled cases run by default; select via `--gtest_filter` or `gtest_runner.py --group` |
| `--auto_start_stop`, `--no_ctx_tests` | Always enabled by default (kept as deprecated aliases) |

## Test Suite Map

| Filter | Coverage | Typical Duration |
|--------|----------|-----------------|
| `St20p*` | ST2110-20 pipeline (video) — most comprehensive | ~3 min |
| `St20_tx*` | ST2110-20 raw TX | ~2 min |
| `St20_rx*` | ST2110-20 raw RX | ~2 min |
| `St22*` | ST2110-22 compressed video | ~1 min |
| `St30*` | ST2110-30 audio | ~1 min |
| `St40*` | ST2110-40 ancillary, incl. the ST2110-41 fast metadata opt-in | ~30s |
| `Misc*` | Miscellaneous / utility | ~30s |
| `Sch*` | Scheduler tests | ~1 min |
| `Dma*` | DMA engine tests (need --dma_dev) | ~1 min |
| `Cvt*` | Color conversion tests | ~30s |

## Pipeline TX Flag Semantics

- `*_TX_FLAG_DROP_WHEN_LATE` requires `*_TX_FLAG_USER_PACING`; use a TAI frame timestamp for deterministic late-frame checks.
- A dropped frame triggers `notify_frame_done` with `ST_FRAME_STATUS_DROPPED` and also triggers `notify_frame_late`; the callbacks are not mutually exclusive.
- Buffer reclamation does not prove callback completion; synchronize callback observations independently.
- `*_TX_FLAG_BLOCK_GET` timeouts apply to each `get_frame` wait and must exceed any deliberately scheduled future timestamp.
- Every frame returned by `get_frame` remains application-owned until it is submitted or released with the matching `put_frame_abort` API.

## Quick Run (MCP tool preferred)

```bash
# Via MCP tool — handles port discovery and structured output:
run_gtest(gtest_filter="St20p*")
run_gtest(gtest_filter="St30*")

# Via terminal:
sudo ./build/tests/KahawaiTest \
  --p_port 0000:c9:01.0 --r_port 0000:c9:01.1 \
  --gtest_filter="St20p*"
```

## CI Runner

`.github/scripts/gtest.sh` is a thin wrapper around `tests/integration_tests/runner/gtest_runner.py`:
- Auto-discovers VF/PF ports and ensures sibling PFs for NoCtx cross-PF tests
- Runs serially by default (`--jobs 1`; opt-in parallel `--jobs 2..3`)
- Randomizes station IPs and logs the replayable `MTL_TEST_SEED`
- Retries failed individual cases (`--retries 2`, `RETRY_DELAY=5s`), reporting pass-after-retry as `flaky` with the first-attempt failure preserved
- Writes JUnit XML and structured `results.jsonl` under `gtest-results/`
- `TEST_CASE_TIMEOUT=1800s`, `NOCTX_CASE_TIMEOUT=2100s` (`900s` in the `rl_pacing` PR job), `GTEST_JOB_TIMEOUT=9900s` (165 min)
- Profile groups: `pr_core`, `core_misc`, `init_modes`, `noctx` (`noctx`, `noctx_rl`, `noctx_pf`)

Key env vars: `TEST_PORTS`, `NIGHTLY=1`, `GTEST_GROUP`, `GTEST_CASES`, `GTEST_JOBS`

## Noctx Tests

`NoCtxTest.*` cases own their own `mtl_init`/`mtl_uninit`. `KahawaiTest` detects
`NoCtxTest.*` from `--gtest_filter` automatically and spawns one clean child
process per case when multiple cases are selected.

Run all NoCtx cases through `gtest_runner.py`:

```bash
python3 tests/integration_tests/runner/gtest_runner.py --profile '^noctx$'
python3 tests/integration_tests/runner/gtest_runner.py --profile '^noctx_rl$'
BIND_PVFS=0000:31:00.0,0000:31:00.1 python3 tests/integration_tests/runner/gtest_runner.py --profile '^noctx_pf$'
```

`gtest_runner.py` enumerates `NoCtxTest.*` via `--gtest_list_tests`, wraps strict
timing cases in `tests/tools/isolate/isolate.sh`, and writes JUnit XML plus
`results.jsonl`. The MCP tool `run_noctx_tests(gtest_filter=...)` also runs
matching cases one process per test.

Strict pacing cases SKIP unless TX and RX are on different physical ports with a
reachable PHC and NIC RX timestamps (FAIL with `NOCTX_REQUIRE_STRICT=1`, as in
CI); `st20p_redundant_1080p59_s8_equal_vrx_margin` needs 4 ports, TX on one PF and RX
on the other on both legs (fewer than 4 ports: FAIL); `st30p_user_pacing` FAILs outside an isolated
cpuset partition (`gtest_runner.py` creates one via `tests/tools/isolate/isolate.sh`). Per-case oracles and
tolerances: [tests/integration_tests/noctx/README.md](../../tests/integration_tests/noctx/README.md).

## Interpreting Results

### Normal warnings (not failures)
- `Error: RX_VIDEO_SESSION: unrecovered pkts N` — packet loss under test load, expected in non-dedicated environments
- `Error: DEV: Status: rx_hw_dropped_packets N` — NIC hardware drops, normal at high rates

### Actual failures
- **SEGFAULT in `iavf_tm_node_add`** → In-tree ICE driver. Fix: `ice_driver_rebuild` + re-create VFs.
- **`librte_*.so not found`** → Run `sudo ldconfig` or rebuild DPDK.
- **Permission denied on CMakeCache.txt** → `mtl_clean_rebuild`.
- **Test timeout** → Check if MtlManager is running. Check NUMA locality.

### Pacing modes
- **`auto`** (default): Uses hardware rate limiter (RL) on E810/E830 with the out-of-tree ICE. Best accuracy.
- **`tsc`**: Software TSC-based pacing. Works with the in-tree ICE. Use to isolate pacing bugs.
- If tests pass with `tsc` but fail with `auto` → ICE driver or NIC firmware issue.

## 4-Port / Redundancy Tests

KahawaiTest cases named `*redundant*` need 4 ports and skip gracefully if only 2 ports are provided (NoCtx redundant cases FAIL instead):
```text
TestBody, need 4 ports for redundant test, skipping
```

## Retry Strategy

- Some tests are flaky under ASAN builds — retry once before reporting failure.
- CI uses `MAX_RETRIES=2` with `RETRY_DELAY=5s` per failed case (and `RL_INVALID`-only retry on `noctx_rl`).
- If a test fails consistently across retries, it's a real issue.

## Acceptance Tests (pytest)

For the pytest-based acceptance_tests framework under `tests/acceptance/tests/single/`, see
`.github/instructions/mtl-acceptance-tests.instructions.md`.
