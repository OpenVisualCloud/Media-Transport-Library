# Integration Tests

The integration tier tests the public API of MTL on real NIC ports. All its cases are in one
GoogleTest binary, `KahawaiTest`, from `tests/integration_tests/`.
[Integration tests: build and run](../development/integration_quickstart.md) tells how to build and
run them. The other tiers are in the [test overview](README.md).

## What KahawaiTest is

| Kind | Form | MTL instance | Use it when |
| --- | --- | --- | --- |
| Shared case | `TEST(Suite, name)` | The handle of `st_test_ctx()`: one `mtl_init()` for all the cases of a process | The default parameters of the shared context are enough |
| NoCtx case | `TEST_F(NoCtxTest, name)` | The case calls `mtl_init()` and `mtl_uninit()` itself | The case needs `mtl_init()` flags, a PTP clock callback or a port layout that the shared context cannot give: user pacing, simulated packet loss, a fake PTP clock, NIC RX timestamps, queue counts |

The shared context (`test_ctx_init()` in `tests.cpp`) sets `MTL_FLAG_BIND_NUMA`,
`MTL_FLAG_RANDOM_SRC_PORT`, `MTL_FLAG_CNI_TASKLET` and `MTL_FLAG_DEV_AUTO_START_STOP`, the log level
`error`, a PTP time from `CLOCK_REALTIME`, and 16 TX and 16 RX queues on each port. The primary port
gets a random address `197.x.y.1`, unless `--p_sip` gives one. The other ports get addresses in the
same subnet.

## The parts

```mermaid
flowchart LR
    ci["CI job"] --> sh["gtest.sh card"] --> main["KahawaiTest main()"] --> plan["Process planner"]
    plan --> shared["Shared child<br/>one suite, one setup"]
    plan --> own["NoCtx child<br/>one case"]
    shared --> json["GoogleTest JSON<br/>one file per process"]
    own --> json
    json --> report["Nightly report"]
```

| Part | Code | Owns |
| --- | --- | --- |
| CI job | `.github/actions/run-gtest/` | `--pr` for a pull request, all the cases for the nightly, the upload of `gtest-results/<tag>/`, the logs of a failed run on the lab share |
| Hardware script | `.github/scripts/gtest.sh <card>` | The ports: it finds 2 PFs of the card, and makes VFs or binds the PFs to `vfio-pci`. It selects no case. |
| Main | `tests.cpp` | The options, the removed options, the shared context `st_test_ctx()`, the port check of `--nic` |
| Support contract | `harness/cards.hpp` | Each card tag, its PCI IDs and features, `kPrCases`, `kKernelLoCases`, `kFeatureKeys`, `case_setup()` |
| Process planner | `test_runtime.cpp` | The selection with `--nic` and `--pr`, the setup of each case, the child processes, `--list_plan` |
| Child process | `/proc/self/exe` | One `mtl_init()` on the ports of its setup, and one GoogleTest JSON file |
| Nightly report | The `combined-report` job | `combined_nightly_report.html`, from the JSON files of each card tag |

## Process model

DPDK EAL starts once in a process, and `mtl_init()` starts EAL. After `mtl_uninit()`, a second
`mtl_init()` in the same process fails with `dev_eal_init, eal not support re-init`. So each NoCtx
case needs a process of its own. The process planner (`test_runtime.cpp`) gives it one:

1. The parent reads the selection (`--gtest_filter`, `--nic`, `--pr`) and makes a plan, with no
   `mtl_init()`.
2. For each process of the plan, the parent calls `fork()`, then `execv("/proc/self/exe")`. The child
   gets the arguments of the run, plus `--single_process`, `--gtest_filter=<its cases>`,
   `--gtest_output=<its file>` and, with `--nic`, `--port_list=<the ports of its setup>`.
3. The shared cases of one suite and one setup run in one process. A port has 128 RL shapers in a
   process (`MT_MAX_RL_ITEMS`), and the 288 `vf_pair` cases in one process used them all on an E830.
4. Each NoCtx case runs in a process of its own, with a limit of 2100 s. The longest case takes 30
   minutes.
5. The processes run in series, with no wait between them: first the shared processes, setup by
   setup (the given ports, `vf_pair`, `cross_pf_quad`, `pf_pair`, `kernel_lo`), then the NoCtx cases.

A new process resets EAL, not the NIC configuration. For example, the ice PF keeps the VF queue rates
of RL pacing across processes. `NoCtxTest.st20p_tsc_pacing_after_rl_process_full_fps` runs an RL
child first to check this.

| Condition | What happens |
| --- | --- |
| `--nic` | The planner always runs |
| No `--nic`, only shared cases or only one NoCtx case | No planner: the first process runs the cases (the shared cases with one `mtl_init()`) |
| No `--nic`, any other selection | The planner runs, and each child gets the given ports |
| `--single_process` | No planner. KahawaiTest refuses more than one NoCtx case, or shared and NoCtx cases together: `Cannot run mixed or multiple NoCtxTest cases inside --single_process`. |
| A live shared handle | `NoCtxTest::SetUp()` throws `NoCtxTest::SetUp: shared MTL handle is already active` |
| A shared process on a PF port with the DPDK PMD | It runs for at least 10 s before `mtl_uninit()`, to prevent `linkFlapErrDisabled` on the physical switch port |
| SIGINT or SIGTERM | The planner sends the signal to the running child, stops, and exits with 128 + the signal number |
| A NoCtx process runs past 2100 s | The planner sends SIGTERM, and SIGKILL 30 s later |
| `--gtest_fail_fast` | The planner stops the series at the first process that fails |

## The support contract

`harness/cards.hpp` holds the support contract: the features that the CI job of each card must
pass. `KahawaiTest --nic=<tag>`:

- Exits with 2 when a PCI port is not a function of the card.
- Runs each case whose needs the card has.
- Leaves out each other case, and prints the count on stderr:
  `Left out: 2 cases: e810 has no pf_pair; --list_plan names them`.
- Fails a case when the ports or the host do not give its needs. The case does not skip.

### Card tags

| Tag | PF device IDs | Features | Ports |
| --- | --- | --- | --- |
| `e810` | `0x1591 0x1592 0x1593 0x1599 0x159a 0x159b` | `MTL_CI_FEATURES` | VFs |
| `e830` | `0x12d1 0x12d2 0x12d3 0x12d5 0x12d8 0x12da 0x12dc 0x12dd 0x12de` | `MTL_CI_FEATURES` | VFs |
| `e830_pf` | The IDs of `e830` | `pf_pair,launch_time,hdr_split` | The 2 PFs of the card, on `vfio-pci` |
| `e835` | `0x1248 0x1249 0x124a 0x1261 0x1262 0x1263 0x1265 0x1266 0x1267` | `MTL_CI_FEATURES` | VFs |

`MTL_CI_FEATURES` is `vf_pair,cross_pf_quad,kernel_lo,isolated_cpus,ports:4,dma,bw_mbps:100000`:
each CI runner has 100 Gb/s links. A card tag runs on one hardware setup: the VFs, or for a `_pf`
tag the PFs of the card. No tag has `iova_va`, `dpdk_pmd`, `gpu` or `avx512`, so `--nic`
leaves out each case that needs one of them.

### Setups

The setup of a case is one of its needs. It gives the ports of the process of the case. Two ports
are on the same card when their PCI addresses differ only in the function number.

| Setup | Ports | The planner finds it when | Default of |
| --- | --- | --- | --- |
| `vf_pair` | 2 VFs of one PF | 4 ports are given and ports 0 and 2 are VFs of one PF (A0, A1). Else ports 0 and 1 are VFs of one PF. | A shared case |
| `cross_pf_quad` | `A0,B0,A1,B1`: 2 VFs of PF A and 2 VFs of PF B, on the same card | Exactly 4 ports are given, in this order | A NoCtx case: it gives NIC RX timestamps |
| `pf_pair` | 2 PFs of one card on `vfio-pci` | Exactly 2 PCI ports are given, both PFs of the same card | No suite: the `*_pf_tsn_pacing` and header split cases name it, and only `e830_pf` has it |
| `kernel_lo` | `kernel:lo,kernel:lo`: the kernel socket data path | Always | No suite: without `--pr`, each `vf_pair` case of `kKernelLoCases` (`St20p*`) runs again on it |
| `isolated_cpus` | The ports of the other setup, in a CPU partition of `isolate.sh` | `MTL_ISOLATE_SH` names `isolate.sh` | No suite: 20 CPU-timed NoCtx cases name it |

### Needs: `MTL_NEEDS`

`MTL_NEEDS(Suite, name, "need,need")` gives the needs of a case that the case cannot check itself.
Each need is a key of `kFeatureKeys`: `vf_pair`, `cross_pf_quad`, `pf_pair`, `kernel_lo`,
`isolated_cpus`, `ports`, `dma`, `iova_va`, `dpdk_pmd`, `bw_mbps`, `hdr_split`, `gpu`,
`avx512`, `launch_time`. `ports:N` and `bw_mbps:N` take a number, and a card with `bw_mbps:100000` has each
`bw_mbps:N` with N ≤ 100000. An unknown need stops the run with
`MTL_NEEDS has the unknown need <need>` and exit status 2. The setup of a case is the first of
`pf_pair`, `cross_pf_quad` and `vf_pair` that its needs name, else the default of its suite.

### Marks: `MTL_MARK`

`MTL_MARK(Suite, name, api, feature, checks, summary)` describes a case
([example](#a-shared-case)). `TestMarkListener` writes the fields into the JSON result as
`mtl_api`, `mtl_feature`, `mtl_checks` and `mtl_summary`, and the needs as `mtl_needs`.
`--list_plan` and the nightly report read them.

### Known bugs: `MTL_KNOWN_BUG`

`MTL_KNOWN_BUG(Suite, name, "<bug id>: <why>")` marks a case that a known bug of MTL makes fail. The
case still runs. A failure is XFAIL and does not fail the run: `[  XFAIL   ] Suite.name: known bug
<bug>`. A pass is XPASS: `[  XPASS   ] Suite.name: known bug <bug>`. The JSON result has the
property `mtl_bug`, and `--list_plan` adds `, known bug <bug>` to the case. Remove the mark with the
fix.

### Not applicable: `MTL_TEST_NA` and `MTL_TEST_REQUIRE_*`

A case that the host cannot run calls `MTL_TEST_NA(cap, detail)`. Without `--nic`, the case skips
with `n/a: needs <cap>: <detail>`, for example `n/a: needs ports:4: 2 given`. The JSON result keeps
the text in `mtl_skip`, and the nightly report shows N/A. With `--nic`, the case fails instead when
the card has `cap`: `<card> has <cap>: <detail>`.

| Guard | Need | Not applicable when |
| --- | --- | --- |
| `MTL_TEST_REQUIRE_PORTS(ctx, n)` | `ports:n` | The run has fewer than n ports |
| `MTL_TEST_REQUIRE_DMA(ctx)` | `dma` | No DMA device is available |
| `MTL_TEST_REQUIRE_IOVA_VA(ctx)` | `iova_va` | EAL uses IOVA PA |
| `MTL_TEST_REQUIRE_DPDK_PMD(ctx, port)` | `dpdk_pmd` | The port does not use the DPDK user PMD |
| `MTL_TEST_REQUIRE_LINK_BPS(tx_bps)` | `bw_mbps:N` | The TX sessions need more than the `MTL_TEST_LINK_MBPS` link |
| `MTL_TEST_NA(cap, detail)` | `cap` | The case decides |

### Pull request cases: `--pr`

`--pr` keeps a case only when it matches `kPrCases`
(`St20_rx*:St20_tx*:St20p*:St22*:St3*:St4*:NoCtxTest.tx_queue_cnt_24`), its setup is `vf_pair`, and
it does not need `isolated_cpus`. So `--pr` leaves out `cross_pf_quad`, `pf_pair`, `kernel_lo` and
`isolated_cpus`. Of the NoCtx cases, only `tx_queue_cnt_24` runs, on `vf_pair`. The reason of each
other case is `not a pull request case`. The nightly runs all the cases.

### The plan: `--list_plan`

`--list_plan` prints one tab-separated line for each case of the selection, and does no hardware
setup. The columns are: the case, its setup, what the run does with it and why, its needs, `api`,
`feature`, `checks`, `summary`. A `kKernelLoCases` case has a second line with the setup
`kernel_lo`. A known bug adds `, known bug <bug>` to the third column.

| Third column | Meaning |
| --- | --- |
| `run` | The case runs |
| `run in an isolated CPU partition` | The case runs under `isolate.sh` |
| `run on the given ports` | There is no `--nic`, so the case runs on the given ports |
| `left out: <why>` | `--nic` or `--pr` left the case out, for example `e810 has no pf_pair` |
| `fail: <why>` | With `--nic` and ports: the case fails with no process, for example `the ports give no cross_pf_quad` or `MTL_ISOLATE_SH is not set` |

## Class structure

| Path | What it holds |
| --- | --- |
| `*_test.cpp` | The shared suites: `St20p`, `St22_tx`, `St22_rx`, `St22p`, `St30_tx`, `St30_rx`, `St30p`, `St40_tx`, `St40_rx`, `St40p`, `Dma`, `Cvt`, `Sch`, `Main`, `Misc`, `TxUserTimestampSync` |
| `st20/` | The raw ST 20 suites `St20_tx` and `St20_rx`, one file for each topic |
| `test_harness.hpp` | `MTL_TEST_NA()`, `MTL_TEST_REQUIRE_*`, `wait_until()`, `wait_for_all()`, `measure_rate_window()`, `measure_pipeline_window()`. It includes the `harness/` headers. |
| `harness/test_marks.hpp` | `MTL_MARK()`, `MTL_NEEDS()`, `MTL_KNOWN_BUG()`, `TestMarkListener` |
| `harness/lifecycle.hpp` | Common session checks: `verify_create_free()`, `verify_create_free_max()`, `verify_invalid_ports()`, `verify_get_framebuffer()`, `verify_rtp_pkt_size()` and others |
| `harness/memory.hpp` | RAII memory: `ScopedHpBuf`, `PageAlignedBuf`, `ScopedDmaMap`, `ScopedDmaMem`, `ScopedExtFrames`, `ScopedUdma`, `udma_submit_and_wait()` |
| `harness/sessions.hpp` | RAII sessions and threads: `ScopedMtlStart`, `ScopedHandle`, `make_context()`, `ScopedWorker`, `ScopedPluginFaults`, `ScopedLcore`, `ScopedSch`, `ScopedTasklet`. Port fill helpers, `expect_redundant_port_stats()`. |
| `harness/mock_plugin.hpp` | `MockPluginPool`: the mock ST 20 converter, ST 22 encoder and ST 22 decoder plugins, with fault injection |
| `harness/pcapng.hpp` | `verify_pcapng_file()`: checks the structure of a PCAPNG capture |
| `noctx/core/` | The `NoCtxTest` fixture, the fake PTP clock and the `FrameTestStrategy` base |
| `noctx/handlers/` | A handler makes the TX and RX pipeline sessions of a case and runs the frame threads |
| `noctx/strategies/` | The hooks of each frame: `txTestFrameModifier()` stamps a TX frame, `rxTestFrameModifier()` is the RX oracle and reports through `EXPECT_*` |
| `noctx/testcases/` | The `TEST_F(NoCtxTest, ...)` cases. Each file gives the config, the plan and the oracles of its cases. |

`NoCtxTest::SetUp()` copies the shared parameters and sets `MTL_FLAG_RANDOM_SRC_PORT`, the log level
`info` (unless `--log_level` gives one), and 16 TX and 16 RX queues on each port. A case can change
`ctx->para` before it calls `initDefaultContext()`, which calls `mtl_init()` with the fake PTP clock
and without `MTL_FLAG_DEV_AUTO_START_STOP`. `initStrictPacingContext()` also checks the strict
topology and adds the NIC RX timestamp flags
([Requirements and SKIP/FAIL policy](#requirements-and-skipfail-policy)). A case gets its handler
and strategy as one bundle, for example from `createSt30pHandlerBundle()`. `sleepUntilFailure()`
waits for the run length, and stops at the first failure.

## How to write a test

Select the tier with [Which tier for a new test](README.md#which-tier-for-a-new-test). Put a shared
case in the `*_test.cpp` file of its suite, or in `st20/` for a raw ST 20 case. Put a NoCtx case in
`noctx/testcases/`. Add a new file to `sources` of `tests/integration_tests/meson.build`,
`st20_sources` of `st20/meson.build`, or `noctx_sources` of `noctx/meson.build`.

### A shared case

`Dma.map` in `dma_test.cpp`. A case that needs another setup also names it, for example
`MTL_NEEDS(St30p, redundant_stats, "cross_pf_quad");`.

```cpp
MTL_MARK(Dma, map, "mtl_dma", "DMA_MAP", "lifecycle,api_contract",
         "Map and unmap 64-page and 512-page aligned user buffers with mtl_dma_map and "
         "mtl_dma_unmap");
TEST(Dma, map) {
  auto* ctx = st_test_ctx();
  MTL_TEST_REQUIRE_IOVA_VA(ctx);
  mtl_handle st = ctx->handle;
  const size_t pg_sz = mtl_page_size(st);
  for (size_t pages : {64u, 512u}) {
    const size_t size = pages * pg_sz;
    mtl_test::PageAlignedBuf buf(size, pg_sz);
    ASSERT_TRUE(buf);
    test_dma_map_expect(st, buf.data(), size, true);
  }
}
```

### A NoCtx case

`NoCtxTest.st30p_default_timestamps` in `noctx/testcases/st30p_user_pacing_tests.cpp`. The comment
above the case gives its config, plan, oracle and skip rules:

```cpp
/* st30p_default_timestamps
 * Config:    initDefaultContext() (FakePtpClockNow, INFO log, DEV_AUTO_START_STOP off,
 *            explicit mtl_start()); one session TX TEST_PORT_1 -> RX TEST_PORT_2,
 *            PCM16 48 kHz stereo, 1 ms packets, 10 ms buffers (B), 3 buffers
 *            (fillSt30pOps()); default pacing.
 * Plan:      none.
 * Expect:    on every buffer, St30pDefaultPacingOracle
 *            1. buffer 0 RTP, as TAI, on the 1 ms grid, not after its software RX
 *               time and less than B before it     expectFirstFrameOnPacketGrid()
 *            2. RTP step 480                       rxTestFrameModifier()
 *            Every TX and RX buffer also passes the St30pHandler thread checks.
 * Skip/Fail: none.
 */
MTL_MARK(NoCtxTest, st30p_default_timestamps, "st30p_tx,st30p_rx", "DEFAULT_PACING",
         "timing,pacing,compliance_oracle",
         "Runs 48 kHz stereo ST30p default pacing and verifies buffer 0 aligns to the 1 "
         "ms grid with exact 480-sample RTP timestamp steps.");
TEST_F(NoCtxTest, st30p_default_timestamps) {
  initDefaultContext();
  if (HasFatalFailure()) return;

  auto bundle = createSt30pHandlerBundle(
      /*createTx=*/true, /*createRx=*/true,
      [](St30pHandler* handler) { return new St30pDefaultPacingOracle(handler); });
  auto* handler = bundle.handler;
  auto* strategy = static_cast<St30pDefaultPacingOracle*>(bundle.strategy);

  handler->startSession();
  ASSERT_EQ(mtl_start(ctx->handle), 0);
  sleepUntilFailure();
  handler->stopSession();

  ASSERT_GT(strategy->idx_rx, 0u)
      << "st30p_default_timestamps did not receive any frames";
}
```

### Rules

- Put `MTL_MARK()` on each case.
- Put `MTL_NEEDS()` on a case when its setup is not the default of its suite, or when it needs a
  feature that it cannot check itself.
- Wait for an event with `mtl_test::wait_until()`, `wait_for_all()` or `measure_rate_window()`, not
  with `sleep()`.
- Free each resource with a `Scoped*` RAII helper of `harness/`, so that a failed assertion does not
  leak it.
- When the host cannot run the case, use `MTL_TEST_REQUIRE_*` or `MTL_TEST_NA()`. Do not return in
  silence.
- In a NoCtx case, return after `initDefaultContext()` on `HasFatalFailure()`, and after
  `initStrictPacingContext()` on `IsSkipped() || HasFatalFailure()`.
- When a NoCtx case needs a second `mtl_init()`, run it in a child of `fork()`, as
  `st20p_tsc_pacing_after_rl_process_full_fps` does.
- When a known bug of MTL makes the case fail, add `MTL_KNOWN_BUG()`. Remove it with the fix.

## Results

With `--gtest_output=json:<dir>/gtest.json`, each child writes `<dir>/gtest.<n>.<setup>.json`. `<n>`
is the number of the process, from 1. `<setup>` is the setup of the process, or `given` without
`--nic`. When the first process runs all the cases, the file is the one that you give. When a child
ends before it writes its file, the planner writes a file that fails each case of the child. It does
the same for a case whose setup the ports do not give. Each case has the GoogleTest fields and these
properties:

| Property | Written when | Value |
| --- | --- | --- |
| `mtl_api`, `mtl_feature`, `mtl_checks`, `mtl_summary` | The case has `MTL_MARK()` | The fields of the mark |
| `mtl_needs` | The case has `MTL_MARK()` | The `MTL_NEEDS()` text, or empty |
| `mtl_bug` | The case has `MTL_KNOWN_BUG()` | The bug text |
| `mtl_skip` | The case skips | The skip message, for example `n/a: needs ports:4: 2 given`. The GoogleTest JSON has no skip message. |

[The nightly report](../development/integration_quickstart.md#the-nightly-report) tells how the
report shows each result.

## NoCtx design

Library background: [RL pacing](../performance/rl_pacing.md) (the epochs, the RL warm-up and the
pads), and the iavf RX timestamp workaround of [RX Timing Parser](../design.md#616-rx-timing-parser).

### Requirements and SKIP/FAIL policy

A single-port session sends on `TEST_PORT_1` and receives on `TEST_PORT_2`. A redundant case maps
its sessions to the ports by index. `TEST_PORT_1` to `TEST_PORT_4` are the ports of `--port_list`.

| Cases | Requirement | If missing |
| --- | --- | --- |
| Strict: `st20p_default_timestamps*`, `st20p_user_pacing`, `st20p_user_pacing_offset_jitter`, `st20p_exact_user_pacing`, `st20p_user_pacing_interlaced`, `st30p_user_pacing`, the next row | TX and RX on **different physical ports**. An RX port **PHC** that reads to ±1 µs. A NIC RX timestamp on frame 0. | SKIP, FAIL with `NOCTX_REQUIRE_STRICT=1`. A software RX time after frame 0: FAIL. |
| `st20p_redundant_1080p59_s8_equal_vrx_margin` | 4 ports. The strict topology on `TEST_PORT_1` -> `_2` (leg P) and `_3` -> `_4` (leg R). The RX ports on one PHC. NIC RX timestamps ([oracle](#equal-vrx-margin-oracle)). Links of ≥ 50 Gb/s (`bw_mbps:50000`): the TX PF link carries 16 streams, ~42.5 Gb/s. | Fewer than 4 ports: FAIL. Topology: as the strict row. A software RX time: FAIL. |
| `st20p_rl_*` | As the strict row. A TX link that carries the load (the staged cell sizes its load to the link). An exclusive CPU partition. | Topology: as the strict row. Else FAIL `RL_INVALID` ([RL wire oracle](#rl-wire-oracle)). The staged cell keeps up with its whole ramp: SKIP. |
| `st30p_user_pacing` | An exclusive CPU partition: the `cpuset.cpus.partition` of its own cgroup reads `isolated`. The case checks it after the strict topology, which can SKIP or FAIL the case first. | FAIL, never SKIP |
| `st20p_redundant_latency_drops_even_odd`, `st30p_redundant_latency*` | 4 ports | SKIP, FAIL with `NOCTX_REQUIRE_STRICT=1` |
| `st20p_redundant_latency_drops_even_odd` | A `MTL_SIMULATE_PACKET_DROPS` build: a build type other than release, for example `./build.sh debug` or `debugonly` | SKIP |
| `*_pf_*` (TSN launch-time pacing) | The E830 PF ports (`gtest.sh e830_pf`). `MTL_NEEDS` `pf_pair,launch_time`. | Each tag except `e830_pf` leaves them out. On other PFs: FAIL. |

`strictPacingTopologyError()` finds the PF of both BDFs through the sysfs link `physfn`. A VF uses
the PHC of its PF. The RX PF must stay on its kernel driver, so that `ETHTOOL_GET_TS_INFO` finds its
`/dev/ptpN`. So a `vfio-pci` PF as RX always skips, or fails with `NOCTX_REQUIRE_STRICT=1`. The
traffic between the VFs of one PF stays inside the card, and gets no RX timestamp. So interleave the
VFs of two cabled ports, `<PF0 VF0>,<PF1 VF0>,<PF0 VF1>,<PF1 VF1>`: the `cross_pf_quad` setup.
`gtest.sh` passes the VFs so, for example `15:01.0,15:11.0,15:01.1,15:11.1` for the E830 PFs
`15:00.0` and `15:00.1`.

A SKIP means that the host cannot measure wire timing. It never means that pacing passed, and its
message gives the reason. `KahawaiTest --nic` sets `NOCTX_REQUIRE_STRICT=1`, so in CI a strict case
fails and does not skip. No NoCtx case skips because of CPU isolation: an `isolated_cpus` case runs
with `MTL_ISOLATE=require` and fails without an exclusive partition. The other strict cases run at
each isolation level, and can fail their timing checks. The nightly runs the `st20p_rl_*` cells and
the VRX margin case on each card. A pull request that changes the RL pacing paths runs them on an
E810 runner (the `run-noctx-rl` job).

`initStrictPacingContext()` adds `MTL_FLAG_ENABLE_HW_TIMESTAMP`, because NIC RX timestamps are the
pacing oracle. It clears `MTL_FLAG_CNI_TASKLET` and sets `MTL_FLAG_RX_SEPARATE_VIDEO_LCORE`: the TX
tasklet launches each frame in software, so the CNI and RX video tasklets stay off its scheduler.
The partition of [isolate.sh](../development/test_tools.md#cpu-isolation-isolatesh) gets CPUs on
the NUMA nodes of the A (TX) ports. For RX, `initStrictPacingContext()` sets
`MTL_FLAG_ALLOW_ACROSS_NUMA_CORE`.

### Timing model

`T` is the frame period, or the field period for interlaced video (then `fps` is the field rate).
`TR_offset` is TR<sub>OFFSET</sub> of ST 2110-21:2022 §6.2 (p6): the time from the epoch of a frame
to T<sub>VD</sub>, when its first packet leaves the Virtual Receiver Buffer (TPR<sub>0</sub>).
`trs` is T<sub>RS</sub> of the same clause, the packet spacing. `VRX` is the number of packets sent
ahead of `TR_offset`: the narrow VRX minus 4 for RL, minus `bulk − 1` for TSC. The tests read the
live values with `st20p_tx_get_pacing_params()`, and do not hardcode them. At 1080p25 BPM with RL:
4115 packets, `trs` ≈ 9.33 µs, `TR_offset` ≈ 1.529 ms, `VRX` = 4.

- **Epoch grid.** The fake PTP clock is `CLOCK_MONOTONIC_RAW − start`, so TAI starts near 0. `T` is
  exactly `den/mul` s (`st20pFrameRate()`, `den` is 1001 at the x/1.001 rates). Epoch `k` starts at
  `⌊k·1e9·den/mul⌋` ns, as the library calculates it (`st20pEpochTaiNs()`).
- **Launch target.** ST20 packet 0 of epoch `k` aims at `k·T + TR_offset − VRX·trs`, snapped to the
  nearest 90 kHz tick (`st20pRoundedLaunchNs()`, as `tv_pacing_sync()` does), and packet `i` at
  `+i·trs`. The snap is −5.56 to +5.56 µs: −2.67 µs at 1080p25, −1.34 µs at 1080p50, +4.63 µs at
  1080p60, and a new value for each frame at 59.94. The RTP timestamp is that tick, so packet 0 aims
  at the instant that its RTP timestamp names. Exact user pacing aims at `t_user` itself, and stamps
  the tick nearest to it.
- **RL warm-up.** The transmitter queues pad packets ([the pre-arm](../performance/rl_pacing.md#4-the-pre-arm))
  that the hardware rate limiter finishes at the target. Packet 0 queues behind them and launches there,
  within one 8-byte cut after the target. A frame that is late in its epoch goes out late in that
  epoch. A target that is more than two `trs` late when the warm-up starts gets no pads
  (`stat_trans_troffset_mismatch`).
- **Pacing modes.** Default: the current epoch (ST30: the next point of the packet-time grid). ST40
  sends at the 90 kHz tick of its epoch, in default pacing and with `USER_PACING`, and at the epoch
  itself only with `USER_TIMESTAMP`.
  - `USER_PACING`: the **nearest epoch** to `t_user` (a tie goes to the later epoch), plus
    `TR_offset − VRX·trs` for ST20. A request in the past or more than 1 s ahead still applies, and
    counts in `stat_error_user_timestamp`. For ST20 and ST22, a start more than 1 s ahead falls back
    to default pacing, and counts. ST30 sends packet 0 of each buffer at `t_user`.
  - `EXACT_USER_PACING` (ST20, ST40): packet 0 at `t_user` itself. An invalid request (zero,
    `MEDIA_CLK`, in the past, more than 1 s ahead, or for ST20 nearer than the warm-up) falls back to
    default pacing, and counts in `stat_error_user_timestamp`.
- **RTP clocks.** RTP is `st10_tai_to_media_clk()` of the launch target of packet 0 (in exact mode,
  of the request), at 90 kHz for ST20 and ST40 and 48 kHz for ST30. Steps: 3600 for each 1080p25
  frame, 1800 for each 1080i50 field, 1500 at 60p, 1501 and 1502 in turn at 59.94p, 480 for each
  10 ms audio buffer. The tests compare RTP by integer equality only. ST20p compares the RTP of each
  frame with the tick of its expected launch, which pins the steps.
- **PHC → `CLOCK_MONOTONIC_RAW`.** `receive_timestamp` is the NIC timestamp, in the PHC domain, of
  the packet that opened the RX slot. `RxPhcClock` reads the PHC when the test makes the oracle
  (before the stream), and once for each frame. It maps `receive_timestamp` to
  `CLOCK_MONOTONIC_RAW` along the line through the two reads, so the PHC rate cancels. This assumes
  a steady rate between the reads, and does not cover a PHC that something steps or steers in the
  run. E830 reads `CLOCK_MONOTONIC_RAW` exactly (`PTP_SYS_OFFSET_PRECISE`). E810 has no
  cross-timestamp: `PTP_SYS_OFFSET_EXTENDED` reads it to ±u ≤ 1 µs, and the mapped time has the
  weighted ±u of the reads. Each check below must hold at both ends of ±u. A PHC that the test
  cannot read to ±1 µs fails. Each run prints `NoCtx RX PHC: rate …`.
- **Strict ST20p: launch 0/+10 µs, RTP instant 0/+10 µs, elapsed from frame 0 ±10 µs.** The oracle
  checks packet 0 of each frame `n` three times, at both ends of ±u, and prints the three error
  series (`NoCtx pacing: …`):
  - Launch: the RX time, mapped to the fake PTP clock, against the launch target:
    `0 ≤ rx(n) − expected_tx(n) ≤ +10 µs`. 10 µs covers the path latency and the launch jitter.
  - RTP: the same bounds against the instant that the RTP timestamp names, which is the launch
    target in the snapped modes. In exact mode the RTP is the tick nearest to `t_user`, so the bounds
    are wider by half a tick (`kNoCtxRtpHalfTickNs`, 5.56 µs) on each side.
  - Elapsed: `|(rx(n) − rx(0)) − (expected_tx(n) − expected_tx(0))| ≤ 10 µs` for `n ≥ 1`. The clock
    origin, the path delay, the PHY latency and the offset of the timestamp point cancel, but drift
    does not. `expected_tx` holds the frame-to-frame change of the snap at the x/1.001 rates. 10 µs
    is just above one `trs` at 1080p25.
- **Measured** (E830 VF, RL pre-arm): packet 0 arrives +1.4 to +6.1 µs after the snapped target at
  1080p25/50/60/59.94, 720p59.94 and 2160p59.94, and never early. The elapsed error is about −2.6
  to +1.4 µs.
- **PHC-following PTP clock.** The RX timing parser of the library puts the epochs of `vrx_min` on
  the raw NIC timestamps, so a test that uses the parser as its oracle needs the PTP time of MTL on
  the RX PHC. `PhcFollowingClock` makes it `PHC + K`: `now()` is `CLOCK_MONOTONIC_RAW + offset`. It
  reads the offset as `RxPhcClock` does, once before `mtl_init()` and then every 10 ms, from a
  thread that it starts before `mtl_init()`. So the thread has the CPU affinity of the process, not
  that of the EAL main lcore. On a saturated host, it can share a CPU with a busy-polling scheduler
  lcore. Each read sets the slope of the offset so that the offset gets to the new reading 10 ms
  later, at most 100 ppm. Each update can move `now()` by about 10–20 ns, in either direction.
  `now()` costs one vDSO clock read, as `FakePtpClockNow` does, but a seqlock makes it spin during
  an update. So a follower that the kernel preempts there stalls each caller, the TX tasklets too.
  Each run prints `NoCtx PHC follower: …`.
- **NIC RX timestamp proof.** With the PHC in the PTP domain of MTL, the software fallback of the
  parser (the PTP time at processing) would look the same. So K is a whole number of frames: 60 at
  59.94p (1.001 s). The TX epochs keep their phase on the PHC, and so do `vrx_min`, `fpt`, `cinst`
  and `ipt`. Only the RTP-based `rtp_offset` and `latency` shift, so the parser reports each frame as
  not compliant, and the test does not read that verdict. With NIC timestamps, the PTP now −
  `receive_timestamp` of a frame is K plus its delivery latency, and the `rtp_offset` of each leg
  shifts by K·90 kHz = 90090 ticks. Without NIC timestamps, neither is true.
- **Partial 2022-7 legs.** The timing parser stops the parse of a frame when the frame is complete.
  So the leg whose last packet arrives second misses its tail, and its `vrx_min` over fewer packets
  can only be higher. A separate check bounds that tail. The oracle does not time lateness in the
  last 4 or fewer packets of a leg.
- **ST30p user pacing: 0/+40 µs.** The RX time, mapped to the fake PTP clock, against `t_user`:
  `0 ≤ rx − t_user ≤ 40 µs` (80 µs for buffer 0), at both ends of ±u. TSC pacing never sends a
  packet before its time. The path delay and the conversion error count against the 40 µs.

### Test catalogue

The default run length is 20 s (`NOCTX_TEST_DURATION`), and a case stops at the first failure. ST20p
is 1080p25 YUV 4:2:2 10-bit BPM, 3 buffers. ST30p is PCM16 48 kHz stereo, 1 ms packets, 10 ms
buffers. ST40p is 60p. Each strict ST20p frame must also be `COMPLETE`, with the BPM packet count
(`ceil(frame_bytes / 1260)`) and `timestamp == rtp_timestamp`. The user-paced cases request
`t_user(n) = start + n·T`, with `start` 800 ms ahead, rounded up to `T`. "Strict" in the table is
0/+10 µs launch and RTP instant, ±10 µs elapsed.

| Test | Proves | Oracle | Tolerance |
| --- | --- | --- | --- |
| `st20p_default_timestamps` | Default epoch pacing: one frame in each epoch, no skipped slot, no drift | Frame `n` on epoch `k0 + n`. TX and RTP at the tick of `k·T + TR_offset − VRX·trs`. | Strict |
| `st20p_default_timestamps_1080p59_94`, `_1080p60` | The same at rates whose 90 kHz snap differs from that of 1080p25: 59.94 changes it frame by frame, 60 moves the launch later | As above, with the RTP steps 1501/1502 and 1500 | Strict |
| `st20p_default_timestamps_480p59_94`, `_576p50`, `_720p25`, `_720p50` | The same at low RL rates: an SD warm-up of 8 pads, and shaper credit timeslots of 2–4 µs | As above | Strict |
| `st20p_default_timestamps_720p59_94`, `_2160p59_94` | The same where the library keeps a pre-arm plan: 720p59.94 is the 720p rate past the timeslot gate (~1.7 µs), 2160p59.94 is the fastest rate here (~0.2 µs) | As above | Strict |
| `st20p_user_pacing` | An on-epoch request snaps to the packet-0 slot of that epoch | TX at the tick of `round(t_user/T)·T + TR_offset − VRX·trs`. `RTP == tick(TX)`. TX count == RX count. | Strict |
| `st20p_user_pacing_offset_jitter` | Requests in ±T/2 snap to the epoch | As above, with the `t_user` offsets `{0, .3, .1, −.49, .37, −.14, 0, .44}·T` | Strict |
| `st20p_exact_user_pacing` | Exact pacing launches packet 0 at the request, with no snap | TX at `t_user` (offsets −100 µs to +320 µs). `RTP == tick(t_user)`. | 0/+10 µs launch, −5.56/+15.56 µs RTP instant, ±10 µs elapsed |
| `st20p_user_pacing_interlaced` | The user-pacing contract for each field, 1080i50 | As `st20p_user_pacing` with `T` = 20 ms and step 1800. A field whose nearest slot is off the ST 2110-21 frame grid (first field even, second field odd) goes one slot later. `second_field` alternates from a first field. | Strict |
| `st30p_user_pacing` | User-paced audio gets the stamp and the send time of the request | `t_user(n) = 600 ms + n·10 ms` from PTP zero. `RTP == tick48k(t_user)`, step 480. TX count == RX count. | 0/+40 µs (+80 µs for buffer 0) |
| `st20p_redundant_1080p59_s8_equal_vrx_margin` | RL pacing does not depend on the TX scheduler that a session lands on. It does not prove the first-packet latency: the rx_timing acceptance suite and the unit model cover that. | Equal VRX margins, see [below](#equal-vrx-margin-oracle) | 1 packet |
| `st30p_default_timestamps` | Default audio starts on the packet-time grid | The frame 0 RTP, as TAI, is a multiple of 1 ms, and less than one buffer before its (software) RX time. Step 480. | Exact |
| `st30p_redundant_latency`, `st30p_redundant_latency2` | The ST 2022-7 audio merge, with R 10 ms behind, and with P stopped after 10 s | `_latency`: the packets on each port == TX ± 10 %. `_latency2`: the packets on port 1 (R) == TX ± 10 %, port 0 > 0, the accepted packets == TX ± 1 %. Both: loss ≤ 0.1 %, RX buffers == TX ± 1 % (100 RX buffers). | Counts |
| `st40p_user_pacing`, `st40p_user_pacing_59fps`, `st40p_user_pacing_offset_jitter` | ST40 user pacing snaps to the nearest epoch, at 60p and at 59.94p (steps 1501/1502) | TX at the tick of `round(t_user/T)·T`. `RTP == tick90k(TX)`. The step from the planned grid. | Software RX time in [0, +1 ms] |
| `st40p_fmd_user_pacing` | The same for fast metadata at 59.94p, with requests up to 0.49 T before an epoch | As `st40p_user_pacing`, offsets `{0, −.1, −.3, −.49, −.25}·T` | Software RX time in [0, +1 ms] |
| `st40p_fmd_default_timestamps` | Default pacing of fast metadata: one frame in each epoch. ST 2110-41:2024 §5.3 leaves the RTP clock to the data item: the ANC grid and 1 ms are the choice of MTL. | The epoch of the RTP instant is the epoch of the frame before + 1. `RTP == tick90k(epoch)`. TX count == RX count. | Software RX time in [0, +1 ms] after the RTP instant |
| `st40p_fmd_epoch_onward_after_ptp_step` | Fast metadata takes the new epochs after the PTP clock steps back 3 s | `stat_epoch_onward` grows, then holds. In the second after that, each frame is 0/+1 ms after its RTP instant. The RX frame rate holds: RX frames == runtime × 59.94 ± 10 %. | No RX gap above 500 ms (ST 2110-41:2024 §5.1) |
| `st20p_st30p_st40p_fmd_leave_together` | With `USER_PACING` and one TAI for each beat, video, audio, ANC, and fast metadata leave together | 720p50, 10 ms audio buffers, ANC and fast metadata at 50p. Each RX frame: `RTP == tick(beat)` (audio at 48 kHz), one frame for each beat, in order. | Software RX time − beat in [0, +1 ms] (ANC, fast metadata, audio), [0, TR_offset + 1 ms] (video) |
| `st40p_exact_user_pacing` | Exact ST40 pacing sends at the request | TX at `t_user`. `RTP == tick(t_user)`. No step check. | Software RX time in [0, +1 ms] |
| `st20_tx_tasklet_sleep_idle_peer` | With `MTL_FLAG_TASKLET_SLEEP`, an idle TX video session after a busy one on one scheduler does not let it sleep while the busy one has packets to build | Scheduler iterations (the idle session's `get_next_frame` counts them) per user-paced frame 100 ms ahead: in the first 10 ms (TX ring prefill) and from 20 to 60 ms (nothing to do) | ≥ 64, ≤ 200 |
| Other NoCtx tests | ST20 2022-7 even/odd loss recovery, epoch recovery after a PTP step, TSN packet spread and epoch recovery (`_pf_`), ST20p TX multithread stability (default 1800 s), ST20p RX and TX mono pool at full rate with one session for each scheduler, ST40 interlace, split and auto-detect, 32–128 and asymmetric queue init | Stats, counts, frame content | See each file |

#### RL wire oracle

`st20p_rl_staged_overload_is_loud` and the VRX margin case run one load through `runRlMix()`
(`st20p_vrx_margin_tests.cpp`): ST20p video TX, the PTP time of MTL on the RX PHC
(`PhcFollowingClock`), and `dump_period_s` = 1. Each received leg is an `RlWireCheck`, from 20 s
after the first frame of the leg until the runner closes the window, 30 s after the last staged
create. The **loaded** scheduler is the TX scheduler with the most sessions. The **control** is the
received sessions on the other schedulers, on the same ports and NIC (≥ 2 sessions). Each other
scheduler holds at most half the sessions of the loaded scheduler.

The lateness of a packet in the middle of a frame also depends on the NIC and DMA path of the host,
which both groups share. So the oracle judges what the library controls: the loaded group against
the control, not against 0, as **d**: `vrx_min` less the unrounded VRX of packet 0,
(`TR_offset` + Trs − `fpt`) / Trs. A constant delay of the packets of a session or of a frame, such
as the queue arbitration order, moves both terms and cancels. The parser truncates the VRX of each
packet toward zero, so a packet up to one slot late reads 0.

The VRX margin case is the compliant load. It must raise no RL line, and pass each check:

- **Packet 0**, judged from its NIC time: `fpt` ≤ `TR_offset`, on the epoch of its RTP, and never
  before its launch target by more than the largest lag of the PHC follower. The staged cell skips
  the last rule: each create commits the RL hierarchy of the VF, which can release the queues that
  already stream up to ~0.7 µs early. No frame of the window is missing.
- **B1 on d, for each port**: the loaded frames are not worse than the low tail of the control. At
  each distinct t among the lowest d of the control and its 1 % and 5 % quantiles, a one-sided
  Fisher exact test compares the control frames with d ≤ t against the loaded frames with
  d ≤ t − 1. So a loaded group less than a slot later, or a ±1 of the truncation, never counts. A t
  shows the loaded frames worse when p < 10<sup>-3</sup> / the number of tests of the cell
  (Bonferroni), and their share is ≥ 0.1 % and twice the share of the control. Few thresholds keep
  the alpha high enough for a sparse tail. Only the tail counts: over ~10 k frames, a loaded
  scheduler that is later by a fraction of a slot, still well in VRX, would be significant.
- **B1 on the margin of packet 0, for each port**, (`TR_offset` − `fpt`) / Trs. A frame that is late
  as a whole moves this margin, but keeps its d. The same tail test applies (t − 1 gives one Trs of
  tolerance), and its tests add to the Bonferroni count. It assumes that the arbitration lag of the
  NIC between its first and its last queue stays under one Trs. The headroom of that lag is
  (1 − link fill) × Trs.
- **Leave one out**: each B1 check fails only when it also fails with each loaded session left out
  in turn. So B1 accepts a defect of one loaded session alone. The equal margin check of each
  session against the best session covers that gap. The oracle prints the frames with `vrx_min` < 1
  and < 0, and does not judge them.
- **C1, for each port**: the stretch of the median frame is ≤ 2 Trs, so the shaper is not slower
  than trained. The stretch is the time from the first to the last packet of a frame, less
  (packets − 1) × Trs (`ipt_avg` × `pkts_cnt` from the parser). A late NIC path delays packet 0 and
  the last packet by the same time. The pad rule alone leaves up to about one pad of stretch in each
  frame, by its phase. A platform delay of the last packets of a few frames does not move the
  median. A shaper 0.05 % slower than trained adds 2 Trs.
- **Log lines**: `RlLogTap` (`mtl_set_log_printer`) counts the `frames may break VRX` lines (for each
  session, named `rl_tx_<i>`) and the `frames fall behind` lines (for each scheduler). A compliant
  cell allows none of them in a stats period that started in the window. The window must hold a
  parsed dump for each second, except 2.
- **`RL_INVALID`**: the window is invalid, and the case fails, when `MTL_CPU_ISOLATION` is not
  `exclusive`, the PHC follower is not healthy, a frame has a software time, RX lost packets or
  buffers, the TX app had no frame ready (`stat_user_busy`), the TX link is slower than the load or
  unknown (both legs count on one PF), or a failed TX session create cut the ramp short. The failed
  create also fails on its own, with no tag. The oracle does not also hold a leg that lost packets
  to each frame of the window, so a loss alone fails on `RL_INVALID` lines only. The VRX margin case
  fails these conditions as hard checks, with no tag.

Each case prints one `RL_TREND {json}` line: the host, the worst `vrx_min`, the sessions on each
scheduler, and for each port the frames of each group, the minimum, p1 and median, the frames below
1 and below 0, the quantiles of d and of the margin of packet 0 with the B1 verdicts (all loaded
sessions in, and the best result with one left out), and the median and largest stretch. The staged
case adds its library-worse periods. In a staged run that fell behind, the largest number of
sessions on one scheduler is the capacity at which it fell behind.

`st20p_rl_staged_overload_is_loud` copies each payload (`MTL_FLAG_TX_NO_CHAIN`), so its core
overloads before the TX link does. Each session is 1080p59.94. It makes 2 received sessions first,
and holds the place of each later session on their scheduler, so that its 2 control sessions go to
another scheduler, which stays light. Then it adds one session each second on the loaded scheduler,
until that scheduler prints `frames fall behind` with a lead. The ramp stops at the number of
sessions that 90 % of the TX link carries, at most 60. Then the case runs 30 s more.

A stats period is **library-worse** for a received session on the loaded scheduler when a frame has
packet 0 past `TR_offset` or on another epoch, or when the B1 tail test shows its d, or the margins
of its packet 0, worse than those of the control in the same period. The Bonferroni count there is
over each period, session, value and port. Each session is its own loaded group, so the oracle
leaves no session out. Only a `frames fall behind` line with its `lead` part counts, to stop the
staging or to carry a period. The round part is a loop average over 2 s, and is not tied to the
period. The staged case expects:

1. ≥ 1 library-worse period, else `RL_INVALID`. Each such period has the `frames may break VRX` line
   of its session and the `frames fall behind` line of the loaded scheduler.
2. ≥ 1 quiet period, with neither line, before the first library-worse period, and no false alarm
   before it. A false alarm is a `frames may break VRX` line in a period without
   `frames fall behind`, when the wire shows good frames for that session: no d more than one slot
   below the lowest d of the control in the period, no margin of packet 0 more than one Trs below the
   lowest of the control, and no `vrx_min` < 0.
3. A few silent bad frames do not make a period library-worse. So for each received session, the
   B1 tail test must not reject its frames pooled over its periods with neither line, against the
   control frames of the same periods, on d or on the margin of packet 0.
4. The control is quiet and complete: no line of its sessions or its scheduler in the window, and
   no missed frame. At most 10 % of the periods of the received sessions lack control frames.

**SKIP**: a ramp can make each session with no sign of overload in the window. Each received frame
is there, none is negative, packet 0 is never late and never on another epoch, and the loaded
scheduler prints no `frames fall behind` line. Such a ramp needs no library-worse period, but must
raise no false alarm over the whole window, and then skips. In that run, no wire check shows that an
overloaded scheduler is loud. The unit tests `rl_vrx_detect_test.cpp` and `rl_vrx_faults_test.cpp`
cover the detector.

#### Equal VRX margin oracle

`st20p_redundant_1080p59_s8_equal_vrx_margin` runs 8 ST 2022-7 1080p59.94 sessions. It makes all the
TX sessions first, so one TX scheduler holds ≥ 3 sessions and ≥ 2 schedulers are in use, else the
case fails. The other schedulers hold the ≥ 2 control sessions. The case ignores the start-up
underflows of the first 20 s after the first frame of each session. Then it measures for 30 s with
NIC times (see [Timing model](#timing-model)), and checks:

- For each port, the mean `vrx_min` of each session, without its lowest 1 %, is ≥ the same mean of
  the best session − 1 packet.
- Each session has each frame of the window on each port, NIC timed or off the K shift.
- At most 1 % of those frames have a leg that finishes more than 4 packets behind the other leg.
- No frame has its `rtp_offset` unshifted by K (a software RX time). At most 1 % + 61 frames of each
  leg have it off the K shift by ≥ T/2. The 61 frames are about 1 s, because the case does not
  handle the RTP wrap, which comes every ~13.25 h.
- The PHC follower has no read that lags by more than 5 µs, no gap of more than 100 ms between two
  reads, and a read in ≥ 90 % of the 10 ms slots.

The 1-packet tolerance comes from measurements. With the RL pre-arm plan and the rate fix of the
redundant leg, the spread of the trimmed mean `vrx_min` (best minus worst) for each port was
0.15–0.26 packets over 3 runs (E830 VF TX and RX, and E810 RX). Without them, it was 1.14–1.29
packets, and the sessions on the busy TX scheduler failed the margin check. Leg R also finished more
than 4 packets behind on 1799 of 1799 frames, because the redundant leg looked up the wrong trained
rate. On shared CPUs (E830 VF TX and RX), the margin check passed 18 of 18 runs, with a spread of
0.17–0.40 packets. But a shared CPU can underflow each session of one TX scheduler at the same time
(up to 8 of 1799 frames seen). The case also runs the RL wire oracle on both legs, so it needs an
exclusive partition.
