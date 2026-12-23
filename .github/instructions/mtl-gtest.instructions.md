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
--nb_rx_desc <n>        RX descriptor ring size of each queue (St20_rx.no_dma_frame_sessions_per_sch needs it)
--nic <card>            Run the CI job of a card tag (e810, e830, e830_pf, e835): check the ports, run the cases that it must pass
--pr                    Only the cases of a pull request (kPrCases in harness/cards.hpp), without the special setups
--list_plan             Print one tab-separated line per case: case, setup, what this run does, needs, api, feature, checks, summary
--gtest_filter=<pat>    Filter tests (supports wildcards)
--gtest_list_tests      List tests without running
```

### Removed Legacy CLI Flags (Flag-to-Case Mapping)

Legacy mode flags are rejected with an error instead of being silently ignored:

| Removed Flag(s) | Replacement |
|-----------------|-------------|
| `--pacing_way`, `--tsc`, `--iova_mode`, `--rss_mode`, `--multi_src_port` | `NoCtxTest.init_mode_pacing_*` and `NoCtxTest.init_mode_iova_pa_*` |
| `--hdr_split` | `NoCtxTest.init_mode_st20_rx_hdr_split` |
| `--ptp` | `NoCtxTest.init_mode_hw_ptp_clock` |
| `--queue_cnt` | `NoCtxTest.tx_queue_cnt_24` and `NoCtxTest.init_*_queues` |
| `--mono_pool`, `--tx_mono_pool`, `--rx_mono_pool`, `--tx_no_chain`, `--rx_separate_lcore` | `NoCtxTest.init_mode_mono_pool_no_chain_sep_lcore`, `NoCtxTest.st20p_*mono_pool*` |
| `--cni_thread`, `--tasklet_thread`, `--nb_tx_desc` | `NoCtxTest.init_mode_cni_tasklet_thread_desc` |
| `--migrate_enable`, `--migrate_disable`, `--sch_session_quota`, `--allow_across_numa_core` | `NoCtxTest.init_mode_migrate_quota_across_numa` |
| `--rxtx_simd_512` | `NoCtxTest.init_mode_rxtx_simd_512` |
| `--audio_tx_pacing` | `St30_tx.audio_pacing_ways` |
| `--dma_auto` | DMA devices are probed automatically |
| `--level` | All compiled cases run by default; select via `--gtest_filter`, `--nic` or `--pr` |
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

## Markings, Needs and N/A

`MTL_MARK(Suite, Name, api, feature, checks, summary)` gives each case its
markings. `MTL_NEEDS(Suite, Name, "a,b")` gives its needs, from
`tests/integration_tests/harness/cards.hpp`. One need is its setup:
- `vf_pair`: 2 VFs of one PF, the default of a shared case
- `cross_pf_quad`: `A0,B0,A1,B1`, 2 VFs of PF A and 2 of PF B, the default of a NoCtxTest case
- `pf_pair`: 2 PFs of one card on vfio-pci (the `*_pf_tsn_pacing` and the header split cases, tag `e830_pf`)
- `kernel_lo`: the kernel socket loopback

`isolated_cpus` runs the case in a CPU partition of `isolate.sh`. The other needs
are what a run can lack: `dma`, `bw_mbps:N`, `ports:N`, `iova_va`, `dpdk_pmd`,
`hdr_split`, `gpu`, `avx512`, `launch_time`. Each case records `mtl_api`,
`mtl_feature`, `mtl_checks`, `mtl_summary` and `mtl_needs` in the GoogleTest
JSON. A case that the host cannot run skips with `MTL_TEST_NA(cap, detail)`, with
the text `n/a: needs <cap>: <detail>` in the `mtl_skip` property, for example
`n/a: needs ports:4: 2 given`. With `--nic`, it fails when the card has `cap`.

`MTL_KNOWN_BUG(Suite, Name, "<bug id>: <why>")` marks a case that a known MTL
bug makes fail. It still runs: a failure is XFAIL (the log prints `[  XFAIL   ]`
with the bug, the JSON has `mtl_bug`) and does not fail the run; a pass is
XPASS. Remove the mark with the fix.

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

`.github/scripts/gtest.sh <card> [KahawaiTest options]` prepares the hardware only:
- It finds two ice PFs of one card with link up, and asks `KahawaiTest --nic=<card> --list_plan` that they are that card
- For a tag whose cases need `pf_pair` (`e830_pf`), it removes the VFs of the two PFs, binds the PFs to vfio-pci, passes them, and binds them to ice at the end
- Else it gives each PF 2 trusted VFs (`mtl_nicctl.sh create_tvf`) when the PF has none, and removes them at the end. On PFs that have VFs, it runs `vf_rss_lut`
- It exports `MTL_ISOLATE_SH` and runs `KahawaiTest --nic=<card> --port_list=A0,B0,A1,B1 "$@"`
- Exit status: that of KahawaiTest, 2 when the host has no such card, 3 on a host fault (`mtl_nicctl.sh` did not end in 180 s)

`KahawaiTest --nic=<card>` runs the support contract of `harness/cards.hpp`: each card, its PCI IDs, and the features that its CI job must pass:
- It exits with 2 when a port is not a function of the card
- It leaves out each case whose needs the card does not have (`Left out: 2 cases: e810 has no pf_pair` on stderr)
- It runs the shared cases of each suite and setup in one process (a port has 128 RL shapers in a process), then each NoCtxTest case in a new process (2100 s limit), in series, each on the ports of its setup. A new process resets EAL, not the NIC configuration
- A case whose setup the ports do not give fails with no process (`e810 must pass cross_pf_quad: the ports give no cross_pf_quad`)
- It runs each `isolated_cpus` case under `$MTL_ISOLATE_SH --` with `MTL_ISOLATE=require`, `MTL_ISOLATE_PORTS` = the A ports and `MTL_ISOLATE_MEM_PORTS` = the B ports
- Without `--pr`, each St20p `vf_pair` case runs again on `kernel:lo` (`kKernelLoCases`)
- It sets `NOCTX_REQUIRE_STRICT=1`, and `MTL_TEST_LINK_MBPS` from the PF link speed, when they are not set
- `--gtest_output=json:<dir>/gtest.json` gives one file per process: `gtest.<n>.<setup>.json`

`--gtest_filter` (or `GTEST_FILTER`) narrows the selection.
- The PR job runs `gtest.sh <nic> --pr`: `--pr` leaves out the special setups (`cross_pf_quad`, `pf_pair`, `kernel_lo`, `isolated_cpus`). The `rl_pacing` PR job gives `--gtest_filter` the two `RL_WIRE` cases
- The nightly runs each case: one job per card, and the e830 job runs `e830_pf` after the VF cases, on the same runner. Each tag uploads `gtest-results/<tag>/` (the JSON files and `gtest.log`)
- CI does not retry a case.

Without `--nic`, KahawaiTest runs all selected cases on the given ports, and `MTL_TEST_NA` skips.

## Noctx Tests

`NoCtxTest.*` cases own their own `mtl_init`/`mtl_uninit`. `KahawaiTest` detects
`NoCtxTest.*` from `--gtest_filter` automatically and spawns one clean child
process per case when multiple cases are selected.

Run the NoCtx cases of a card, or the two `pf_pair` cases on the E830 PFs:

```bash
sudo -E .github/scripts/gtest.sh e810 --gtest_filter='NoCtxTest.*'
sudo -E .github/scripts/gtest.sh e830_pf
```

The MCP tool `run_noctx_tests(gtest_filter=...)` also runs matching cases one process per test.

Strict pacing cases SKIP unless TX and RX are on different physical ports with a
reachable PHC and NIC RX timestamps (FAIL with `NOCTX_REQUIRE_STRICT=1`, as in
CI); `st20p_redundant_1080p59_s8_equal_vrx_margin` needs 4 ports, TX on one PF and RX
on the other on both legs (fewer than 4 ports: FAIL); `st30p_user_pacing` FAILs outside an isolated
cpuset partition (`KahawaiTest --nic` runs it under `tests/tools/isolate/isolate.sh`). Per-case oracles and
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

KahawaiTest cases named `*redundant*` need 4 ports. With 2 ports they skip as `n/a` (NoCtx redundant cases, and each case with `--nic`, FAIL instead):
```text
n/a: needs ports:4: 2 given
```

## Retry Strategy

- Some tests are flaky under ASAN builds — retry once by hand before reporting failure.
- CI does not retry: each case runs once.
- If a test fails consistently across retries, it is a real issue.

## Acceptance Tests (pytest)

For the pytest-based acceptance_tests framework under `tests/acceptance/tests/single/`, see
`.github/instructions/mtl-acceptance-tests.instructions.md`.
