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
--p_port <BDF>          Primary (producer) port
--r_port <BDF>          Receiver port
--port_list <BDF>,...   2..8 ports instead of --p_port/--r_port (4 for *redundant* cases)
--log_level <level>     debug | info | notice | warning | error (info logs each port's sip)
--auto_start_stop       Auto start/stop sessions (always use)
--pacing_way <mode>     auto (default, uses RL) | tsc (software fallback)
--dma_dev <p>,<r>       DMA devices for DMA-accelerated tests
--rss_mode <mode>       l3_l4 for RSS tests
--spr_tuning <mode>     auto (default: on for Sapphire/Emerald/Granite Rapids, Intel family 19+) | on | off
--p_sip <IP>            Primary station IP (auto-generated if omitted)
--gtest_filter=<pat>    Filter tests (supports wildcards)
--gtest_list_tests      List tests without running
```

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
run_gtest(gtest_filter="*redundant_stats", session_id=12, log_level="info",
          port_list="0000:c9:01.0,0000:c9:01.1,0000:c9:01.2,0000:c9:01.3")

# Via terminal (supports extra flags like --pacing_way tsc):
sudo ./build/tests/KahawaiTest \
  --p_port 0000:c9:01.0 --r_port 0000:c9:01.1 \
  --auto_start_stop --gtest_filter="St20p*"
```

## CI Script

`.github/scripts/gtest.sh` provides full CI orchestration:
- Auto-discovers VF ports and DMA devices
- Shards `St20_rx*` and `St20_tx*` into 2 parts for parallelism
- Randomizes station IPs
- Retries failed tests (MAX_RETRIES=2, RETRY_DELAY=20s)
- TEST_CASE_TIMEOUT=1800s per test case; NOCTX_CASE_TIMEOUT=4200s for the noctx case (every NoCtx test but the RL cells, in one run) and for noctx_rl (the `st20p_rl_*` cells and the VRX margin case, retried only after an attempt whose every failure is `RL_INVALID`), which the rl_pacing PR job runs with 900s

Key env vars: `TEST_PORT_1..4`, `NIGHTLY=1`

## Noctx Tests

Separate `NoCtxTest.*` suite that needs isolated `mtl_init`/`mtl_uninit`. DPDK
EAL cannot be re-initialised inside a single process, so **each test case must
run in its own KahawaiTest process**. Never pass a filter that matches multiple
NoCtxTest cases to a single `KahawaiTest` invocation — the second case will
fail with `dev_eal_init, eal not support re-init`.

`run.sh` requires 4 ports (PFs or VFs bound to vfio-pci) and runs the cases
serially, 20 s apart (10 s for `run_pf.sh` and the MCP tools):

```bash
TEST_PORT_1=... TEST_PORT_2=... TEST_PORT_3=... TEST_PORT_4=... \
  bash tests/integration_tests/noctx/run.sh
```

`run.sh` enumerates `NoCtxTest.*` via `--gtest_list_tests` and spawns one
process per test. The MCP tool `run_noctx_tests(gtest_filter=...)` does the
same enumeration + one-process-per-test loop; it accepts filters that resolve
to many cases (e.g. `*nonsplit*`, `NoCtxTest.st40i_*`) and reports per-test
pass/fail.

Strict pacing cases SKIP unless TX and RX are on different physical ports with a
reachable PHC and NIC RX timestamps (FAIL with `NOCTX_REQUIRE_STRICT=1`, as in
CI); `st20p_redundant_1080p59_s8_equal_vrx_margin` needs 4 ports, TX on one PF and RX
on the other on both legs (fewer than 4 ports: FAIL); `st30p_user_pacing` FAILs outside an isolated
cpuset partition (`run.sh` creates one via `tests/tools/isolate/isolate.sh`). Per-case oracles and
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
- CI uses MAX_RETRIES=2 with RETRY_DELAY=20s.
- If a test fails consistently across retries, it's a real issue.

## Acceptance Tests (pytest)

For the pytest-based acceptance_tests framework under `tests/acceptance/tests/single/`, see
`.github/instructions/mtl-acceptance-tests.instructions.md`.
