# Integration Tests

The integration tier tests the public API of MTL on real NIC ports. All its cases are in one
GoogleTest binary, `KahawaiTest`, from `tests/integration_tests/`. `./build.sh` builds it as
`build/tests/KahawaiTest`. A run needs NIC ports (VFs or PFs), hugepages and root.

The other tiers are in the [test overview](README.md).

- [What KahawaiTest is](#what-kahawaitest-is)
- [Architecture](#architecture)
- [One EAL per process](#one-eal-per-process)
- [The support contract](#the-support-contract)
- [How to run](#how-to-run)
- [How to write a test](#how-to-write-a-test)
- [Results and reports](#results-and-reports)
- [NoCtx cases](#noctx-cases)

## What KahawaiTest is

`KahawaiTest` has two kinds of cases:

| Kind | Form | MTL instance | Use it when |
| --- | --- | --- | --- |
| Shared case | `TEST(Suite, name)` | The handle of `st_test_ctx()`. One `mtl_init()` for all the cases of a process. | The default parameters of the shared context are enough for the case. |
| NoCtx case | `TEST_F(NoCtxTest, name)` | The case calls `mtl_init()` and `mtl_uninit()` itself. | The case needs `mtl_init()` flags, a PTP clock callback or a port layout that the shared context cannot give it: user pacing, simulated packet loss, a fake PTP clock, NIC RX timestamps, queue counts. |

The shared context (`test_ctx_init()` in `tests.cpp`) sets `MTL_FLAG_BIND_NUMA`,
`MTL_FLAG_RANDOM_SRC_PORT`, `MTL_FLAG_CNI_TASKLET` and `MTL_FLAG_DEV_AUTO_START_STOP`, the log level
`error`, a PTP time from `CLOCK_REALTIME`, and 16 TX and 16 RX queues on each port. The primary port
gets a random address `197.x.y.1`, unless `--p_sip` gives one. The other ports get addresses in the
same subnet.

The files of `tests/integration_tests/`:

| Path | What it holds |
| --- | --- |
| `tests.cpp` | `main()`: the options, the removed flags, the shared context `st_test_ctx()` |
| `test_runtime.cpp` | The process planner: the selection with `--nic` and `--pr`, the setups, the child processes, `--list_plan` |
| `test_harness.hpp` | `MTL_TEST_NA()`, `MTL_TEST_REQUIRE_*`, `wait_until()`, `wait_for_all()`, `measure_rate_window()`, `measure_pipeline_window()`. It includes the `harness/` headers. |
| `harness/cards.hpp` | The support contract: each card tag, its PCI IDs and features, `kPrCases`, `kKernelLoCases`, `kFeatureKeys`, `case_setup()` |
| `harness/test_marks.hpp` | `MTL_MARK()`, `MTL_NEEDS()`, `MTL_KNOWN_BUG()`, and `TestMarkListener`, which writes them into the JSON result |
| `harness/lifecycle.hpp` | Common session checks: `verify_create_free()`, `verify_create_free_max()`, `verify_invalid_ports()`, `verify_get_framebuffer()`, `verify_rtp_pkt_size()` and others |
| `harness/memory.hpp` | RAII memory: `ScopedHpBuf`, `PageAlignedBuf`, `ScopedDmaMap`, `ScopedDmaMem`, `ScopedExtFrames`, `ScopedUdma`, `udma_submit_and_wait()` |
| `harness/sessions.hpp` | RAII sessions and threads: `ScopedMtlStart`, `ScopedHandle`, `make_context()`, `ScopedWorker`, `ScopedPluginFaults`, `ScopedLcore`, `ScopedSch`, `ScopedTasklet`. Port fill helpers, `expect_redundant_port_stats()`. |
| `harness/mock_plugin.hpp` | `MockPluginPool`: the mock ST 20 converter, ST 22 encoder and ST 22 decoder plugins, with fault injection |
| `harness/pcapng.hpp` | `verify_pcapng_file()`: checks the structure of a PCAPNG capture |
| `*_test.cpp` | The shared suites: `St20p`, `St22_tx`, `St22_rx`, `St22p`, `St30_tx`, `St30_rx`, `St30p`, `St40_tx`, `St40_rx`, `St40p`, `Dma`, `Cvt`, `Sch`, `Main`, `Misc`, `TxUserTimestampSync` |
| `st20/` | The raw ST 20 suites `St20_tx` and `St20_rx`, one file for each topic |
| `noctx/core/` | The `NoCtxTest` fixture, the fake PTP clock and the `FrameTestStrategy` base |
| `noctx/handlers/` | Make the TX and RX pipeline sessions and run the frame threads |
| `noctx/strategies/` | The hooks of each frame: `txTestFrameModifier()` stamps a TX frame, `rxTestFrameModifier()` is the RX oracle and reports through `EXPECT_*` |
| `noctx/testcases/` | The `TEST_F(NoCtxTest, ...)` cases. Each file gives the config, the plan and the oracles of its cases. |

## Architecture

```mermaid
flowchart TD
    ci["CI job: the run-gtest action<br/>pull request: --pr, nightly: all cases"]
    sh[".github/scripts/gtest.sh card<br/>hardware only: PFs, VFs, vfio-pci"]
    main["KahawaiTest main, tests.cpp<br/>--nic contract, --pr, --gtest_filter"]
    plan["Process planner, test_runtime.cpp<br/>fork + execv of /proc/self/exe"]
    shared["Shared child<br/>one suite and setup, one mtl_init()"]
    own["NoCtx child<br/>one case, its own mtl_init(), 2100 s<br/>isolate.sh for isolated_cpus"]
    lib["libmtl, DPDK EAL, NIC"]
    json["GoogleTest JSON<br/>gtest.n.setup.json"]
    report["Nightly report<br/>combined_nightly_report.html"]
    ci --> sh --> main --> plan
    plan --> shared
    plan --> own
    shared --> lib
    own --> lib
    shared --> json
    own --> json
    json --> report
```

1. A CI job runs `.github/scripts/gtest.sh <card>`. The script prepares the hardware only. It
   selects no case.
2. `KahawaiTest --nic=<card>` checks that the ports are functions of the card, and selects the cases
   that the card must pass.
3. The process planner gives each case its setup, and runs the cases in child processes.
4. Each child calls `mtl_init()` on the ports of its setup, and writes one GoogleTest JSON file.
5. The nightly report reads the JSON files of each card tag.

## One EAL per process

DPDK EAL starts once in a process. `mtl_init()` starts EAL. After `mtl_uninit()`, the same process
cannot start EAL again: a second `mtl_init()` fails with `dev_eal_init, eal not support re-init`.
Each NoCtx case calls `mtl_init()`, so each NoCtx case needs a process of its own.

The process planner (`tests/integration_tests/test_runtime.cpp`) solves this:

1. The parent process reads the selection (`--gtest_filter`, `--nic`, `--pr`) and makes a plan. It
   does not call `mtl_init()`.
2. For each process of the plan, the parent starts itself again: `fork()`, then
   `execv("/proc/self/exe")`. The child gets the arguments of the run, and `--single_process`,
   `--gtest_filter=<the cases of the process>`, `--gtest_output=<the file of the process>`, and,
   with `--nic`, `--port_list=<the ports of the setup>`.
3. The shared cases of each suite and setup run in one process, with one `mtl_init()`. A port has
   128 RL shapers in a process (`MT_MAX_RL_ITEMS`), and the 288 `vf_pair` cases in one process used
   them all on an E830. So each suite gets a process of its own.
4. Each NoCtx case runs in a process of its own, with a limit of 2100 s. The longest case takes 30
   minutes.
5. The processes run in series: first the shared processes, setup by setup (the given ports,
   `vf_pair`, `cross_pf_quad`, `pf_pair`, `kernel_lo`), then the NoCtx cases. The planner does not
   wait between two processes.

More rules of the planner:

- With `--nic`, the planner always runs. Without `--nic`, a run of shared cases only runs all of
  them in the first process, with one `mtl_init()`. A run of one NoCtx case only runs it in the
  first process. Any other selection goes to the planner, and each child gets the given ports.
- `NoCtxTest::SetUp()` refuses to run while the shared handle is live. It throws
  `NoCtxTest::SetUp: shared MTL handle is already active`.
- `--single_process` stops the planner. KahawaiTest then refuses more than one NoCtx case, or shared
  and NoCtx cases together: `Cannot run mixed or multiple NoCtxTest cases inside --single_process`.
- A new process resets EAL, not the NIC configuration. For example, the ice PF keeps the VF queue
  rates of RL pacing across processes. `NoCtxTest.st20p_tsc_pacing_after_rl_process_full_fps` runs
  an RL child first to check this.
- A shared process on a PF port with the DPDK PMD runs for at least 10 s before `mtl_uninit()`. This
  prevents `linkFlapErrDisabled` on the port of the physical switch.
- The planner sends SIGINT and SIGTERM to the running child. Then it stops, and exits with 128 + the
  signal number.
- When a NoCtx process runs past 2100 s, the planner sends SIGTERM, and SIGKILL 30 s later.
- `--gtest_fail_fast` stops the series at the first process that fails.

Before the planner, `tests/integration_tests/noctx/run.sh` ran each NoCtx case in a process of its
own and waited 20 s between two processes. The planner replaced it, and does not wait.

## The support contract

`tests/integration_tests/harness/cards.hpp` holds the support contract: the features that the CI job
of each card must pass. `KahawaiTest --nic=<tag>`:

- Exits with 2 when a PCI port is not a function of the card.
- Runs each case whose needs the card has.
- Leaves out each other case. It prints the count on stderr, for example
  `Left out: 2 cases: e810 has no pf_pair; --list_plan names them`.
- Fails a case when the ports or the host do not give its needs. The case does not skip.

### Card tags

| Tag | PF device IDs | Features | Ports |
| --- | --- | --- | --- |
| `e810` | `0x1591 0x1592 0x1593 0x1599 0x159a 0x159b` | `MTL_CI_FEATURES` | VFs |
| `e830` | `0x12d1 0x12d2 0x12d3 0x12d5 0x12d8 0x12da 0x12dc 0x12dd 0x12de` | `MTL_CI_FEATURES` | VFs |
| `e830_pf` | The IDs of `e830` | `pf_pair,launch_time` | The 2 PFs of the card, on `vfio-pci` |
| `e835` | `0x1248 0x1249 0x124a 0x1261 0x1262 0x1263 0x1265 0x1266 0x1267` | `MTL_CI_FEATURES` | VFs |

`MTL_CI_FEATURES` is `vf_pair,cross_pf_quad,kernel_lo,isolated_cpus,ports:4,dma,bw_mbps:100000`.
Each CI runner has 100 Gb/s links. A card tag runs on one hardware setup: the VFs, or for a `_pf`
tag the PFs of the card. No tag has `iova_va`, `dpdk_pmd`, `hdr_split` or `avx512`, so `--nic`
leaves out a case whose `MTL_NEEDS()` names one of them.

### Setups

The setup of a case is one of its needs. It gives the ports of the process of the case.

| Setup | Ports | The planner finds it when | Default of |
| --- | --- | --- | --- |
| `vf_pair` | 2 VFs of one PF | 4 ports are given and ports 0 and 2 are VFs of one PF (A0, A1). Else ports 0 and 1 are VFs of one PF. | A shared case |
| `cross_pf_quad` | `A0,B0,A1,B1`: 2 VFs of PF A and 2 VFs of PF B, on the same card | Exactly 4 ports are given, in this order | A NoCtx case: it gives NIC RX timestamps |
| `pf_pair` | 2 PFs of one card on `vfio-pci` | Exactly 2 PCI ports are given, both PFs of the same card | No suite: the `*_pf_tsn_pacing` cases name it, and only `e830_pf` has it |
| `kernel_lo` | `kernel:lo,kernel:lo`: the kernel socket data path | Always | No suite: without `--pr`, each `vf_pair` case of `kKernelLoCases` (`St20p*`) runs again on it |
| `isolated_cpus` | The ports of the other setup, in a CPU partition of `isolate.sh` | `MTL_ISOLATE_SH` names `isolate.sh` | No suite: 16 CPU-timed NoCtx cases name it |

Two ports are on the same card when their PCI addresses differ only in the function number.

### Needs: `MTL_NEEDS`

`MTL_NEEDS(Suite, name, "need,need")` gives the needs of a case that the case cannot check itself.
Each need is a key of `kFeatureKeys`: `vf_pair`, `cross_pf_quad`, `pf_pair`, `kernel_lo`,
`isolated_cpus`, `ports`, `dma`, `iova_va`, `dpdk_pmd`, `bw_mbps`, `hdr_split`, `avx512`,
`launch_time`. `ports:N` and `bw_mbps:N` take a number. A card that has `bw_mbps:100000` has each
`bw_mbps:N` with N ≤ 100000. An unknown need stops the run with
`MTL_NEEDS has the unknown need <need>` and exit status 2.

The setup of a case is the first of `pf_pair`, `cross_pf_quad` and `vf_pair` that its needs name.
Else it is the default of its suite. With `--nic`, a case runs only when the card has each of its
needs.

### Marks: `MTL_MARK`

`MTL_MARK(Suite, name, api, feature, checks, summary)` describes a case:

| Field | Example (`St30p.redundant_stats`) |
| --- | --- |
| `api` | `"st30p_tx,st30p_rx"` |
| `feature` | `"ST30P_BASE,REDUNDANT"` |
| `checks` | `"stats,wire_counters"` |
| `summary` | `"Loop back a redundant 4-port st30p PCM24 48k 2ch session and verify balanced P/R port stats with zero corrupted frames."` |

`TestMarkListener` writes the fields into the JSON result of the case as `mtl_api`, `mtl_feature`,
`mtl_checks`, `mtl_summary` and `mtl_needs`. `--list_plan` and the nightly report read them.

### Known bugs: `MTL_KNOWN_BUG`

`MTL_KNOWN_BUG(Suite, name, "<bug id>: <why>")` marks a case that a known bug of MTL makes fail. The
case still runs:

- A failure is XFAIL. The log prints `[  XFAIL   ] Suite.name: known bug <bug>`, and the failure
  does not fail the run.
- A pass is XPASS. The log prints `[  XPASS   ] Suite.name: known bug <bug>`.
- The JSON result has the property `mtl_bug`. `--list_plan` adds `, known bug <bug>` to the case.

Remove the mark with the fix.

### Not applicable: `MTL_TEST_NA` and `MTL_TEST_REQUIRE_*`

A case that the host cannot run calls `MTL_TEST_NA(cap, detail)`. Without `--nic`, the case skips
with the text `n/a: needs <cap>: <detail>`, for example `n/a: needs ports:4: 2 given`. The JSON
result has the text in the property `mtl_skip`, and the nightly report shows N/A. With `--nic`, the
case fails instead when the card has `cap`: `<card> has <cap>: <detail>`.

| Guard | Need | Not applicable when |
| --- | --- | --- |
| `MTL_TEST_REQUIRE_PORTS(ctx, n)` | `ports:n` | The run has fewer than n ports |
| `MTL_TEST_REQUIRE_DMA(ctx)` | `dma` | No DMA device is available |
| `MTL_TEST_REQUIRE_IOVA_VA(ctx)` | `iova_va` | EAL uses IOVA PA |
| `MTL_TEST_REQUIRE_DPDK_PMD(ctx, port)` | `dpdk_pmd` | The port does not use the DPDK user PMD |
| `MTL_TEST_REQUIRE_LINK_BPS(tx_bps)` | `bw_mbps:N` | The TX sessions need more than the `MTL_TEST_LINK_MBPS` link |
| `MTL_TEST_NA(cap, detail)` | `cap` | The case decides |

### Pull request cases: `--pr`

`--pr` keeps a case only when all of these are true:

- It matches `kPrCases`: `St20_rx*:St20_tx*:St20p*:St22*:St3*:St4*:NoCtxTest.tx_queue_cnt_24`.
- Its setup is `vf_pair`.
- It does not need `isolated_cpus`.

So `--pr` leaves out the special setups `cross_pf_quad`, `pf_pair`, `kernel_lo` and `isolated_cpus`.
Of the NoCtx cases, only `tx_queue_cnt_24` runs, on `vf_pair`. The reason of a case that `--pr`
leaves out is `not a pull request case`. The nightly runs all the cases.

### The plan: `--list_plan`

`--list_plan` prints one tab-separated line for each case of the selection, and does no hardware
setup. The columns are: the case, its setup, what this run does with it and why, its needs, `api`,
`feature`, `checks`, `summary`. A `kKernelLoCases` case has a second line with the setup
`kernel_lo`.

| What | Meaning |
| --- | --- |
| `run` | The case runs |
| `run in an isolated CPU partition` | The case runs under `isolate.sh` |
| `run on the given ports` | There is no `--nic`, so the case runs on the given ports |
| `left out: <why>` | `--nic` or `--pr` left the case out, for example `e810 has no pf_pair` |
| `fail: <why>` | With `--nic` and ports: the case fails with no process, for example `the ports give no cross_pf_quad` or `MTL_ISOLATE_SH is not set` |

A known bug adds `, known bug <bug>`. `.github/scripts/gtest.sh` uses `--list_plan` to check that a
pair of PFs is the card, and to find out if the tag has `pf_pair` cases.

### Removed options

KahawaiTest refuses the removed mode options with `option --<name> was removed: <replacement>` and
exit status 2. The NoCtx cases test these modes:

| Removed option | Replacement |
| --- | --- |
| `--pacing_way`, `--tsc`, `--iova_mode`, `--rss_mode`, `--multi_src_port` | `NoCtxTest.init_mode_pacing_*` and `NoCtxTest.init_mode_iova_pa_*` |
| `--hdr_split` | `NoCtxTest.init_mode_st20_rx_hdr_split` |
| `--ptp` | `NoCtxTest.init_mode_hw_ptp_clock` |
| `--queue_cnt` | `NoCtxTest.tx_queue_cnt_24` and `NoCtxTest.init_*_queues` |
| `--mono_pool`, `--tx_mono_pool`, `--rx_mono_pool`, `--tx_no_chain`, `--rx_separate_lcore` | `NoCtxTest.init_mode_mono_pool_no_chain_sep_lcore` and `NoCtxTest.st20p_*mono_pool*` |
| `--cni_thread`, `--tasklet_thread`, `--nb_tx_desc` | `NoCtxTest.init_mode_cni_tasklet_thread_desc` |
| `--migrate_enable`, `--migrate_disable`, `--sch_session_quota`, `--allow_across_numa_core` | `NoCtxTest.init_mode_migrate_quota_across_numa` |
| `--rxtx_simd_512` | `NoCtxTest.init_mode_rxtx_simd_512` |
| `--audio_tx_pacing` | `St30_tx.audio_pacing_ways` |
| `--dma_auto` | None: KahawaiTest probes the DMA devices. `--dma_dev` gives explicit BDFs. |
| `--level` | None: all compiled cases run. `--gtest_filter`, `--nic` or `--pr` select them. |
| `--mcast_only` | `--gtest_filter=NoCtxTest.init_mode_*` |

`--auto_start_stop` and `--no_ctx_tests` stay as aliases with no function. KahawaiTest prints
`option --<name> is always enabled by default`.

## How to run

### Options

| Option | Function |
| --- | --- |
| `--p_port <bdf\|kernel:lo>` | The primary port (TX, port 0) |
| `--r_port <bdf\|kernel:lo>` | The secondary port (RX, port 1) |
| `--port_list <p0,p1,...>` | A comma-separated list of up to 4 ports |
| `--p_sip <ip>` | The IPv4 address of the primary port |
| `--dma_dev <bdf,...>` | Explicit DMA devices. Without it, a shared process with `Dma`, `Cvt` or `St20_rx` cases, a DPDK port and no IOVA PA probes them (`MTL_FLAG_DMA_AUTO`). |
| `--lcores <list>` | An explicit lcore list |
| `--log_level <level>` | `debug`, `info`, `notice`, `warning` or `error` |
| `--dhcp` | DHCP for the port addresses |
| `--afxdp_zc_disable` | No AF_XDP zero copy |
| `--spr_tuning <auto\|on\|off>` | The Sapphire, Emerald and Granite Rapids tuning |
| `--nb_rx_desc <n>` | The RX descriptor ring size of each queue |
| `--nic <tag>` | The CI job of a card tag: check the ports, run the cases that the card must pass, each on its setup |
| `--pr` | Only the cases of a pull request |
| `--list_plan` | Print the plan, with no hardware setup |
| `--single_process` | No child processes. The planner adds it to each child. |
| `--gtest_filter=<pattern>` | Narrow the selection. `--nic` and `--pr` select from the cases that it matches. |
| `--gtest_output=json:<dir>/gtest.json` | One JSON file for each process |
| `--help` | The options of GoogleTest and KahawaiTest |

KahawaiTest also takes `--gtest_filter <pattern>` and `--gtest_output <spec>` with a space.

### Environment variables

| Variable | Set by | Function |
| --- | --- | --- |
| `MTL_ISOLATE_SH` | `gtest.sh` | The path of `tests/tools/isolate/isolate.sh`. Without it, an `isolated_cpus` case fails with `--nic`. |
| `MTL_ISOLATE`, `MTL_ISOLATE_PORTS`, `MTL_ISOLATE_MEM_PORTS` | `KahawaiTest --nic`, when the caller did not set them | `require`, the A ports (ports 0 and 2), the B ports (ports 1 and 3) of an `isolated_cpus` child |
| `MTL_CPU_ISOLATION` | `isolate.sh`, for the command | `exclusive` or `none`. The RL cases read it. |
| `NOCTX_REQUIRE_STRICT` | `KahawaiTest --nic`, when the caller did not set it | `1`: an unsuitable strict topology fails, and does not skip |
| `MTL_TEST_LINK_MBPS` | `KahawaiTest --nic`, when the caller did not set it | The lowest link speed of the PFs of the ports. `MTL_TEST_REQUIRE_LINK_BPS()` reads it. |
| `NOCTX_TEST_DURATION` | The caller | The run length of a NoCtx case in seconds, 1 to 3600. The default is 20. |
| `MTL_TEST_SEED` | The caller | The seed of the random payload data. Each run prints `KahawaiTest PRNG seed: 0x... (replay with MTL_TEST_SEED=0x...)`. |
| `GTEST_FILTER` | The caller | As `--gtest_filter`. The planner removes it from each child. |
| `KAHAWAI_TEST_BINARY` | The caller of `gtest.sh` | The binary. The default is `.local_install/mtl/bin/KahawaiTest` when `.local_install/` exists, else `build/tests/KahawaiTest`. |
| `MTL_NIC_LABEL` | The caller of `gtest.sh` | The card tag, when the first argument is not a tag |

### Run as CI does: `gtest.sh`

```bash
sudo -E .github/scripts/gtest.sh e810                                 # the nightly job of a card
sudo -E .github/scripts/gtest.sh e810 --pr                            # the pull request job
sudo -E .github/scripts/gtest.sh e810 --gtest_filter='NoCtxTest.*'    # the NoCtx cases of a card
sudo -E .github/scripts/gtest.sh e830_pf                              # the *_pf_* cases: it binds the 2 PFs to vfio-pci
```

`gtest.sh <tag> [KahawaiTest options]` prepares the hardware of one card, then runs
`KahawaiTest --nic=<tag>`. It does these steps:

1. It exports `MTL_ISOLATE_SH`.
2. It finds the ice PFs with link up (`script/mtl_nicctl.sh list up`). It keeps each pair of PFs of
   one card that `KahawaiTest --nic=<tag> --port_list=<a>,<b> --list_plan --gtest_filter=-*`
   accepts.
3. When the plan of the tag has a `pf_pair` case that runs (`e830_pf`), it removes the VFs of the
   first pair, binds the two PFs to `vfio-pci`, and passes `<a>,<b>`.
4. Else it takes the first pair whose PFs have 2 `vfio-pci` VFs each, runs `vf_rss_lut` on both PFs,
   and passes the VFs as `A0,B0,A1,B1`. When no pair has the VFs, it makes 2 trusted VFs on each PF
   of the first pair (`create_tvf`).
5. It prints `Runner: <uname -a>` and `Card <tag>: PF <a> and PF <b>, ports <ports>`, and runs
   `KahawaiTest --nic=<tag> --port_list=<ports> "$@"`.
6. At exit, it removes the VFs that it made and binds the PFs that it bound to ice again. The next
   VF run makes VFs again.

Each call of `mtl_nicctl.sh` has a limit of 180 s, because a wedged driver blocks it.

| Exit status | Meaning |
| --- | --- |
| 0 | Each case passed, or failed as a known bug (XFAIL) |
| 1 | A case failed |
| 2 | Usage error, no binary, or no card of the tag with 2 ports up. Or KahawaiTest refused an option, a port or a need. |
| 3 | Host fault: `mtl_nicctl.sh` did not end in 180 s, or `bind_pmd` or `create_tvf` failed |
| 128 + N | A signal N stopped the run |

`task ci:gtest-nightly -- <tag>` runs the same script.

### Run by hand

```bash
# The shared cases of one suite, on 2 VFs of one PF, in one process
sudo ./build/tests/KahawaiTest --port_list=0000:xx:01.0,0000:xx:01.1 --gtest_filter='St30p.*'
# One NoCtx case, in this process
sudo ./build/tests/KahawaiTest \
  --port_list=0000:xx:xx.x,0000:yy:yy.y --gtest_filter=NoCtxTest.st20p_user_pacing
# The contract of a card on your own ports, with CPU isolation
sudo MTL_ISOLATE_SH="${PWD}/tests/tools/isolate/isolate.sh" ./build/tests/KahawaiTest \
  --nic=e810 --port_list=<A0>,<B0>,<A1>,<B1> --gtest_filter='NoCtxTest.st30p_*'
# What a run does with each case, with no hardware setup
./build/tests/KahawaiTest --nic=e830 --pr --list_plan
```

Without `--nic`, each case runs on the given ports, and `MTL_TEST_NA()` skips. The strict NoCtx
cases skip on an unsuitable topology, unless `NOCTX_REQUIRE_STRICT=1`. No case runs under
`isolate.sh`, so run an `isolated_cpus` case with `--nic` and `MTL_ISOLATE_SH`, as in the third
example.

### The e830_pf phase

The `e830_pf` tag has only `pf_pair` and `launch_time`, so it runs the two `*_pf_tsn_pacing` cases
(TSN launch-time pacing) and leaves out the others. The nightly `e830` job runs `gtest.sh e830` (the
VF cases), then `gtest.sh e830_pf` on the same runner, also after a failed VF phase. Each phase has
its own report. `gtest.sh` binds the two PFs to `vfio-pci` for this phase, and binds them to ice at
the end.

### CPU isolation

`KahawaiTest --nic` runs each case that needs `isolated_cpus` as
`$MTL_ISOLATE_SH -- KahawaiTest ...`, with `MTL_ISOLATE=require`. `MTL_ISOLATE_PORTS` gets the A
ports (TX), and `MTL_ISOLATE_MEM_PORTS` gets the B ports (RX, timed by their NIC). When
`MTL_ISOLATE_SH` is not set, the case fails with no process. When `isolate.sh` cannot make the
partition, it exits with an error, and the planner fails the case. The tool, its requirements and
its limits: [CPU isolation (isolate.sh)](README.md#cpu-isolation-isolatesh). The background: [CPU
isolation](../performance/isolation.md).

## How to write a test

The `mtl-write-test` skill (`.github/skills/mtl-write-test/SKILL.md`) helps you select the tier. Put
a shared case in the `*_test.cpp` file of its suite, or in `st20/` for a raw ST 20 case. Put a NoCtx
case in `noctx/testcases/`. Add a new file to `sources` of `tests/integration_tests/meson.build`,
`st20_sources` of `st20/meson.build`, or `noctx_sources` of `noctx/meson.build`.

### A shared case

`St30p.redundant_stats` in `st30p_test.cpp`. It needs 4 ports, so it names the setup
`cross_pf_quad`:

```cpp
/* Regression test for issue #1305: redundant TX/RX port stats (requires 4 ports). */
MTL_MARK(St30p, redundant_stats, "st30p_tx,st30p_rx", "ST30P_BASE,REDUNDANT",
         "stats,wire_counters",
         "Loop back a redundant 4-port st30p PCM24 48k 2ch session and verify balanced "
         "P/R port stats with zero corrupted frames.");
MTL_NEEDS(St30p, redundant_stats, "cross_pf_quad");
TEST(St30p, redundant_stats) {
  auto ctx = st_test_ctx();
  MTL_TEST_REQUIRE_PORTS(ctx, 4);

  St30pLoopback lb(ctx);
  ASSERT_NO_FATAL_FAILURE(lb.create(ctx, ST30P_TEST_UDP_PORT + 100, "st30p_redundant",
                                    /*redundant=*/true));

  EXPECT_GE(lb.mtl.start(), 0);
  EXPECT_TRUE(mtl_test::wait_until(
      [&]() {
        struct st30_rx_user_stats stats;
        return st30p_rx_get_session_stats(lb.rx.get(), &stats) >= 0 &&
               stats.common.port[MTL_SESSION_PORT_P].bytes > 0 &&
               stats.common.port[MTL_SESSION_PORT_R].bytes > 0;
      },
      kSt30pPhaseTimeoutMs))
      << "Both redundant RX legs must receive traffic";

  const int base_rx = mtl_test::rx_frames(lb.rx_ctx.get());
  EXPECT_TRUE(mtl_test::wait_until(
      [&]() {
        return mtl_test::rx_frames(lb.rx_ctx.get()) - base_rx >= kSt30pPhaseTargetFrames;
      },
      kSt30pPhaseTimeoutMs));
  lb.stop_all();

  struct st30_tx_user_stats tx_stats;
  struct st30_rx_user_stats rx_stats;
  EXPECT_GE(st30p_tx_get_session_stats(lb.tx.get(), &tx_stats), 0);
  EXPECT_GE(st30p_rx_get_session_stats(lb.rx.get(), &rx_stats), 0);

  mtl_test::expect_redundant_port_stats(tx_stats, rx_stats, /*check_tx_packets=*/true);
  EXPECT_GT(mtl_test::rx_frames(lb.rx_ctx.get()), 0);
  EXPECT_EQ(rx_stats.common.stat_frames_corrupted, 0u);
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

`NoCtxTest::SetUp()` copies the shared parameters and sets `MTL_FLAG_RANDOM_SRC_PORT`, the log level
`info` (unless `--log_level` gives one), and 16 TX and 16 RX queues on each port.
`initDefaultContext()` calls `mtl_init()` with the fake PTP clock and without
`MTL_FLAG_DEV_AUTO_START_STOP`. `initStrictPacingContext()` also checks the strict topology and adds
the NIC RX timestamp flags ([Requirements and SKIP/FAIL policy](#requirements-and-skipfail-policy)).
`sleepUntilFailure()` waits for the run length, and stops at the first failure.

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
- A NoCtx case that needs a second `mtl_init()` runs it in a child of `fork()`, as
  `st20p_tsc_pacing_after_rl_process_full_fps` does.
- When a known bug of MTL makes the case fail, add `MTL_KNOWN_BUG()`, and remove it with the fix.

## Results and reports

### The JSON files

With `--gtest_output=json:<dir>/gtest.json`, the planner gives each child the file
`<dir>/gtest.<n>.<setup>.json`. `<n>` is the number of the process, from 1. `<setup>` is the setup
of the process, or `given` without `--nic`. When the first process runs all the cases, the file is
the one that you give.

Each case has the GoogleTest fields and these properties:

| Property | Written when | Value |
| --- | --- | --- |
| `mtl_api`, `mtl_feature`, `mtl_checks`, `mtl_summary` | The case has `MTL_MARK()` | The fields of the mark |
| `mtl_needs` | The case has `MTL_MARK()` | The `MTL_NEEDS()` text, or empty |
| `mtl_bug` | The case has `MTL_KNOWN_BUG()` | The bug text |
| `mtl_skip` | The case skips | The skip message, for example `n/a: needs ports:4: 2 given`. The GoogleTest JSON has no skip message. |

When a child ends before it writes its file, the planner writes a file that fails each case of the
child. It does the same for a case whose setup the ports do not give.

### Messages of the planner

| Message | Meaning |
| --- | --- |
| `=== KahawaiTest phase <n>: <label> on <setup>[, isolated] ===` | A process starts. The label is the suite, or the NoCtx case. |
| `Left out: <count> cases: <why>; --list_plan names them` | `--nic` or `--pr` left cases out (stderr) |
| `[  FAILED  ] <case>: <tag> must pass <setup>: the ports give no <setup>` | The card must pass the case, but the ports of the run do not give its setup. No process starts. |
| `[  FAILED  ] <case>: <tag> must pass <setup>: MTL_ISOLATE_SH is not set` | An `isolated_cpus` case, and no `MTL_ISOLATE_SH` |
| `[  FAILED  ] <case>: the process ended with <rc> before it wrote a result; see the log` | The child crashed, or a signal stopped it, before it wrote its JSON file |
| `Phase '<label>' did not end in 2100 s; stopping it` | A NoCtx process ran past its limit |
| `Phase '<label>' terminated by signal <n>` | A signal ended the child |
| `check_card_ports, port <port> is the device <id>, not an <tag>` | `--nic` names another card than the ports. Exit status 2. |

### The nightly report

Each nightly gtest job uploads `gtest-results/<tag>/` (the JSON files and `gtest.log`) as the
artifact `nightly-gtest-report-<tag>`, and the system status as `system-info-<tag>`. The
`combined-report` job reads them into `combined_nightly_report.html` ([the nightly
report](README.md#the-nightly-report)):

- The GTest summary, and the results by card tag and suite.
- The GTest support matrix: one row for each case with its needs, one column for each card tag. A
  case that ran on more than one setup of a tag shows its worst result, in this order: FAIL, XFAIL,
  XPASS, PASS, SKIP, N/A.
- The profile of a case is the `<setup>` of its filename.

| JSON result | Report |
| --- | --- |
| A failure | FAILED |
| A skip whose `mtl_skip` starts with `n/a:` | N/A |
| Another skip | SKIPPED |
| A failure with `mtl_bug` | XFAILED, with `known bug: <bug>` in its log |
| A pass with `mtl_bug` | XPASSED, with `known bug: <bug>` in its log |

The report expects the tags `e810`, `e830`, `e830_pf` and `e835`. A missing or empty artifact gives
a FAILED row, so a gap does not look like a pass.

## NoCtx cases

`NoCtxTest.*` is the part of `KahawaiTest` where each case owns its own `mtl_init()` and
`mtl_uninit()`. The [code layout](#what-kahawaitest-is) is in `noctx/core/`, `noctx/handlers/`,
`noctx/strategies/` and `noctx/testcases/`.

Library background: `.github/copilot-docs/mtl-knowledge-base.md` §5 (pacing, epochs, RL warm-up), §7
(the iavf RX timestamp workaround) and §8 (testing), and [RL pacing](../performance/rl_pacing.md).

### Run the NoCtx cases

KahawaiTest finds the `NoCtxTest.*` cases in the selection itself. It needs no `--no_ctx_tests`
flag, and accepts that flag as an alias with no function. Without `--nic`, a run of one NoCtx case
only does not call the shared `mtl_init()`, and runs the case in the first process. Each other run
gives each NoCtx case a process of its own ([One EAL per process](#one-eal-per-process)).

```bash
sudo -E .github/scripts/gtest.sh e810 --gtest_filter='NoCtxTest.*'   # as CI
sudo ./build/tests/KahawaiTest \
  --port_list=0000:xx:xx.x,0000:yy:yy.y --gtest_filter=NoCtxTest.st20p_user_pacing
sudo -E .github/scripts/gtest.sh e830_pf   # the *_pf_* cases: it binds the 2 PFs to vfio-pci
```

**Card runs.** `KahawaiTest --nic=<tag>` runs the NoCtx cases that the card must pass, each in a new
process with a limit of 2100 s, in series. A NoCtx case runs on `cross_pf_quad` (`A0,B0,A1,B1`),
unless its `MTL_NEEDS()` names another setup. `--pr` leaves out the special setups, so of the NoCtx
cases only `tx_queue_cnt_24` runs, on `vf_pair`. The nightly runs them all. `--list_plan` shows what
a run does with each case.

**Needs and n/a.** `MTL_NEEDS()` gives the needs that a case cannot check itself:
`pf_pair,launch_time` for the `*_pf_*` cases, and `isolated_cpus` for the 16 CPU-timed cases.
`--nic` leaves out a case when the card does not have its needs. Only the `e830_pf` tag has
`pf_pair`: the nightly `e830` job runs it after the VF cases, on the 2 PFs of the card. A case that
skips with `MTL_TEST_NA()` (`n/a: needs <cap>: <detail>`) fails instead with `--nic` when the card
has `cap`.

### Requirements and SKIP/FAIL policy

A single-port session sends on `TEST_PORT_1` and receives on `TEST_PORT_2`. The redundant tests map
sessions to ports by index. `TEST_PORT_1` to `TEST_PORT_4` are the ports of `--port_list`, in order.

| Tests | Requirement | If missing |
| --- | --- | --- |
| Strict: `st20p_default_timestamps*`, `st20p_user_pacing`, `st20p_user_pacing_offset_jitter`, `st20p_exact_user_pacing`, `st20p_user_pacing_interlaced`, `st30p_user_pacing`, the next row | TX and RX on **different physical ports**. An RX port **PHC** that reads to ±1 µs. A NIC RX timestamp on frame 0. | SKIP (topology), FAIL with `NOCTX_REQUIRE_STRICT=1`. Software RX time after frame 0: FAIL. |
| `st20p_redundant_1080p59_s8_equal_vrx_margin` | 4 ports. The strict topology on `TEST_PORT_1` -> `_2` (leg P) and `_3` -> `_4` (leg R). The RX ports on one PHC. NIC RX timestamps ([oracle](#equal-vrx-margin-oracle)). Links of ≥ 50 Gb/s (below the table). | Fewer than 4 ports: FAIL. Topology: as the strict row. A software RX time: FAIL. |
| `st20p_rl_*` | As the strict row. A TX link that carries the load (the staged cell sizes its load to the link). An exclusive CPU partition. | Topology: as the strict row. No partition, a slow link, a software RX time, lost packets or a late TX app: FAIL `RL_INVALID`. The scheduler of the staged cell keeps up with its whole ramp: SKIP. |
| `st30p_user_pacing` | An exclusive CPU partition: the `cpuset.cpus.partition` of its own cgroup reads `isolated`. The case checks it after the strict topology, which can SKIP or FAIL the case first. | FAIL, never SKIP |
| `st20p_redundant_latency_drops_even_odd`, `st30p_redundant_latency*` | 4 ports | SKIP, FAIL with `NOCTX_REQUIRE_STRICT=1` |
| `st20p_redundant_latency_drops_even_odd` | A `MTL_SIMULATE_PACKET_DROPS` build: a build type other than release, for example `./build.sh debug` or `debugonly` | SKIP |
| `*_pf_*` (TSN launch-time pacing) | The E830 PF ports (`gtest.sh e830_pf`). `MTL_NEEDS` `pf_pair,launch_time`. | Each tag except `e830_pf` leaves them out. On other PFs: FAIL. |

The VRX margin case needs links of ≥ 50 Gb/s (`MTL_NEEDS` `bw_mbps:50000`), for example 100 GbE E810
or E830. The TX PF link carries 16 streams, ~42.5 Gb/s, so a 25 GbE pair fails.

`strictPacingTopologyError()` finds the PF of both BDFs through the sysfs link `physfn`. The RX PF
must stay bound to its kernel driver, so that `ETHTOOL_GET_TS_INFO` finds its `/dev/ptpN`. A VF uses
the PHC of its PF. A `vfio-pci` PF as RX always skips, or fails with `NOCTX_REQUIRE_STRICT=1`. The
NIC switches the traffic between the VFs of one PF inside the card, and that traffic gets no RX
timestamp. So on a host with two cabled ports, interleave the VFs: `TEST_PORT_1=<PF0 VF0>`,
`TEST_PORT_2=<PF1 VF0>`, `TEST_PORT_3=<PF0 VF1>`, `TEST_PORT_4=<PF1 VF1>`. This is the
`cross_pf_quad` setup.

**CI.** `.github/scripts/gtest.sh` gives two PFs of the card 2 VFs each when they have none. It
passes the VFs interleaved as above, for example `15:01.0,15:11.0,15:01.1,15:11.1` on an E830 with
the PFs `15:00.0` and `15:00.1`. `KahawaiTest --nic` sets `NOCTX_REQUIRE_STRICT=1`, so there the
strict tests fail instead of a skip. It also sets `MTL_ISOLATE=require`, so the isolated cases also
fail without an exclusive CPU partition. The nightly runs the `st20p_rl_*` cells and the VRX margin
case on each card. A pull request that changes the RL pacing paths runs them on an E810 runner.

**Policy.** A SKIP means that the host cannot measure wire timing. It never means that pacing
passed. The message gives the reason. The staged RL cell has one more SKIP, when its scheduler keeps
up with the whole ramp (90 % of the TX link, at most 60 sessions). Then there is no overload to
judge, but its received sessions must still stay quiet. In that run, no wire check shows that an
overloaded scheduler is loud. The unit tests `rl_vrx_detect_test.cpp` and `rl_vrx_faults_test.cpp`
cover the detector.

No NoCtx test skips because of CPU isolation. `st30p_user_pacing`, `st20p_rl_*` and the VRX margin
case fail without an exclusive partition. The other strict tests run at each isolation level, and
can fail their timing checks.

`initStrictPacingContext()` adds `MTL_FLAG_ENABLE_HW_TIMESTAMP` to the default context, because NIC
RX timestamps are the pacing oracle. It also clears `MTL_FLAG_CNI_TASKLET` and sets
`MTL_FLAG_RX_SEPARATE_VIDEO_LCORE`. The TX tasklet launches each frame in software, so the CNI and
RX video tasklets stay off its scheduler. `KahawaiTest --nic` runs each `isolated_cpus` case in
[tests/tools/isolate/isolate.sh](README.md#cpu-isolation-isolatesh) with `MTL_ISOLATE=require`. The
partition gets CPUs on the NUMA nodes of the A (TX) ports. For RX, `initStrictPacingContext()` sets
`MTL_FLAG_ALLOW_ACROSS_NUMA_CORE`.

### Timing model

`T` is the frame period. For interlaced video it is the field period, and `fps` is the field rate.
`TR_offset` is TR<sub>OFFSET</sub> of ST 2110-21:2022 §6.2 (p6): the time from the epoch of a frame
to T<sub>VD</sub>, when the first packet of the frame leaves the Virtual Receiver Buffer
(TPR<sub>0</sub>). `trs` is T<sub>RS</sub> of the same clause, the packet spacing. `VRX` is the
number of packets sent ahead of `TR_offset`: the narrow VRX minus 4 for RL, minus `bulk − 1` for
TSC. The tests read the live values with `st20p_tx_get_pacing_params()`, and do not hardcode them.
At 1080p25 BPM with RL: 4115 packets, `trs` ≈ 9.33 µs, `TR_offset` ≈ 1.529 ms, `VRX` = 4.

- **Epoch grid.** The fake PTP clock is `CLOCK_MONOTONIC_RAW − start`, so TAI starts near 0. `T` is
  exactly `den/mul` s (`den` is 1001 for the x/1.001 rates, `st20pFrameRate()`). Epoch `k` starts at
  `⌊k·1e9·den/mul⌋` ns, as the library calculates it (`st20pEpochTaiNs()`).
- **Launch target.** ST20 packet 0 of epoch `k` aims at `k·T + TR_offset − VRX·trs`, snapped to the
  nearest 90 kHz tick (`st20pRoundedLaunchNs()`, as `tv_pacing_sync()` does). A later packet aims at
  `+i·trs`. The snap moves the launch by −5.56 to +5.56 µs, by format: −2.67 µs at 1080p25, −1.34 µs
  at 1080p50, +4.63 µs at 1080p60, and a value that changes frame by frame at 59.94. The RTP
  timestamp is that tick, so packet 0 aims at the instant that its RTP timestamp names. Exact user
  pacing aims at `t_user` itself, and stamps the tick nearest to it.
- **RL warm-up.** With the hardware rate limiter, the transmitter queues pad packets (knowledge base
  §5, Warm-Up Padding) that the shaper finishes at the target. Packet 0 queues behind them and
  launches there, within one 8-byte cut after the target. A frame that is late in its epoch goes out
  late in that epoch. A target that is already more than two `trs` late when the warm-up starts gets
  no pads (`stat_trans_troffset_mismatch`).
- **Pacing modes.**
  - Default: the current epoch. ST40: the epoch itself. ST30: the next point of the packet-time
    grid.
  - `USER_PACING`: the **nearest epoch** to `t_user` (a tie goes to the later epoch), plus
    `TR_offset − VRX·trs` for ST20. The library still uses a request in the past, and counts it in
    `stat_error_user_timestamp`. It does the same with a request more than 1 s ahead, except for
    ST20 and ST22: there, a start more than 1 s ahead falls back to default pacing, and the library
    counts it. ST30 sends packet 0 of each buffer at `t_user`.
  - `EXACT_USER_PACING` (ST20, ST40): packet 0 at `t_user` itself. An invalid request falls back to
    default pacing and counts `stat_error_user_timestamp`. A request is invalid when it is zero,
    `MEDIA_CLK`, in the past or more than 1 s ahead, or, for ST20, nearer than the warm-up.
- **RTP clocks.** RTP is `st10_tai_to_media_clk()` of the launch target of packet 0 (in exact mode,
  of the request itself): 90 kHz for ST20 and ST40, the sample rate (48 kHz) for ST30. Steps: 3600
  for each 1080p25 frame, 1800 for each 1080i50 field, 1500 at 60p, 1501 and 1502 in turn at 59.94p,
  480 for each 10 ms audio buffer. The tests always compare RTP by integer equality. ST20p compares
  the RTP of each frame with the tick of its expected launch, which pins the steps.
- **PHC → `CLOCK_MONOTONIC_RAW`.** `receive_timestamp` is the NIC timestamp of the packet that
  opened the RX slot, in the PHC domain. `RxPhcClock` reads the PHC once when the test makes the
  oracle, before the stream, and once for each frame. It maps `receive_timestamp` to
  `CLOCK_MONOTONIC_RAW` along the line through the two reads, so the PHC rate cancels. It assumes
  that the rate is steady between the reads. It does not cover a PHC that something steps or steers
  during the run. E830 reads `CLOCK_MONOTONIC_RAW` exactly (`PTP_SYS_OFFSET_PRECISE`). E810 has no
  cross-timestamp, so `RxPhcClock` reads it with `PTP_SYS_OFFSET_EXTENDED`, to ±u ≤ 1 µs for each
  read. The mapped time is then known to the weighted ±u of the reads. Each check below must hold at
  both ends of ±u, and a PHC that the test cannot read to ±1 µs fails. Each run prints the PHC rate
  (`NoCtx RX PHC: rate …`).
- **Strict ST20p: launch 0/+10 µs, RTP instant 0/+10 µs, elapsed from frame 0 ±10 µs.** The oracle
  checks packet 0 of each frame `n` three times, each at both ends of ±u.
  - Launch: its RX time, mapped on to the fake PTP clock, against the launch target:
    `0 ≤ rx(n) − expected_tx(n) ≤ +10 µs`. It cannot arrive early, and 10 µs covers the path latency
    and the launch jitter.
  - RTP: the same bounds against the instant that its RTP timestamp names. In the snapped modes,
    that instant is the launch target. In exact mode the RTP is the tick nearest to `t_user`, so the
    bounds are wider by half a tick (`kNoCtxRtpHalfTickNs`, 5.56 µs) on each side.
  - Elapsed: `|(rx(n) − rx(0)) − (expected_tx(n) − expected_tx(0))| ≤ 10 µs` for `n ≥ 1`. The clock
    origin, the path delay, the PHY latency and the offset of the timestamp point cancel, but drift
    does not. `expected_tx` holds the frame-to-frame change of the snap at the x/1.001 rates. 10 µs
    is just above one `trs` at 1080p25.

  Each run prints the three error series (`NoCtx pacing: …`).
- **Measured.** E830 VF, RL pre-arm: against the snapped target, packet 0 arrives +1.4 to +6.1 µs
  late at 1080p25/50/60/59.94, 720p59.94 and 2160p59.94, and never early. The elapsed error is about
  −2.6 to +1.4 µs.
- **PHC-following PTP clock.** The RX timing parser of the library puts the epochs of `vrx_min` on
  the raw NIC timestamps. So a test that uses the parser as its oracle needs the PTP time of MTL on
  the RX PHC. `PhcFollowingClock` makes it `PHC + K`: `now()` is `CLOCK_MONOTONIC_RAW + offset`. It
  reads the offset as in **PHC → `CLOCK_MONOTONIC_RAW`** above: once before `mtl_init()`, then every
  10 ms from a thread that it starts before `mtl_init()`. So the thread keeps the CPU affinity of
  the process, not that of the EAL main lcore. On a saturated host, it can share a CPU with a
  scheduler lcore that busy-polls. Each read sets the slope of the offset, so that the offset gets
  to the new reading 10 ms later, at most 100 ppm. Each update can move `now()` by about 10–20 ns,
  in either direction. `now()` costs one vDSO clock read, as `FakePtpClockNow` does. But a seqlock
  makes it spin while the follower is in an update, so a follower that the kernel preempts there
  stalls each caller, the TX tasklets too. Each run prints `NoCtx PHC follower: …`.
- **NIC RX timestamp proof.** With the PHC in the PTP domain of MTL, the software fallback of the
  parser (the PTP time at processing) would look the same. So K is a whole number of frames: 60 at
  59.94p (1.001 s). The TX epochs keep their phase on the PHC, and so do `vrx_min`, `fpt`, `cinst`
  and `ipt`. Only the RTP-based `rtp_offset` and `latency` shift. So the parser reports each frame
  as not compliant, and the test does not read that verdict. With NIC timestamps, the PTP now −
  `receive_timestamp` of a frame is K plus its delivery latency, and the `rtp_offset` of each leg
  shifts by K·90 kHz = 90090 ticks. Without NIC timestamps, neither is true.
- **Partial 2022-7 legs.** The timing parser stops the parse of a frame when the frame is complete.
  So the leg whose last packet arrives second misses its tail, and `vrx_min` over fewer packets can
  only be higher. A separate check bounds that tail. The oracle does not time lateness in the last 4
  or fewer packets of a leg.
- **ST30p user pacing: 0/+40 µs.** The oracle maps the RX time on to the fake PTP clock, and
  compares it directly with `t_user`: `0 ≤ rx − t_user ≤ 40 µs` (80 µs for buffer 0), at both ends
  of ±u. TSC pacing never sends a packet before its time. The path delay and the conversion error
  count against the 40 µs.

### Test catalogue

The default run length is 20 s (`NOCTX_TEST_DURATION`), and a case stops at the first failure. ST20p
is 1080p25 YUV 4:2:2 10-bit BPM, 3 buffers. ST30p is PCM16 48 kHz stereo, 1 ms packets, 10 ms
buffers. ST40p is 60p. Each strict ST20p frame must also be `COMPLETE`, with the BPM packet count
(`ceil(frame_bytes / 1260)`) and `timestamp == rtp_timestamp`. The user-paced tests request
`t_user(n) = start + n·T`, with `start` 800 ms ahead, rounded up to `T`.

| Test | Proves | Oracle | Tolerance |
| --- | --- | --- | --- |
| `st20p_default_timestamps` | Default epoch pacing: one frame in each epoch, no skipped slot, no drift | Frame `n` on epoch `k0 + n`. TX and RTP at the tick of `k·T + TR_offset − VRX·trs`. | 0/+10 µs launch and RTP instant, ±10 µs elapsed |
| `st20p_default_timestamps_1080p59_94`, `_1080p60` | The same at rates whose 90 kHz snap differs from that of 1080p25: 59.94 changes it frame by frame, 60 moves the launch later | As above, with the RTP steps 1501/1502 and 1500 | As above |
| `st20p_default_timestamps_480p59_94`, `_576p50`, `_720p25`, `_720p50` | The same at low RL rates: an SD warm-up of 8 pads, and shaper credit timeslots of 2–4 µs | As above | As above |
| `st20p_default_timestamps_720p59_94`, `_2160p59_94` | The same where the library keeps a pre-arm plan: 720p59.94 is the 720p rate past the timeslot gate (~1.7 µs), 2160p59.94 is the fastest rate here (~0.2 µs) | As above | As above |
| `st20p_user_pacing` | An on-epoch request snaps to the packet-0 slot of that epoch | TX at the tick of `round(t_user/T)·T + TR_offset − VRX·trs`. `RTP == tick(TX)`. TX count == RX count. | 0/+10 µs launch and RTP instant, ±10 µs elapsed |
| `st20p_user_pacing_offset_jitter` | Requests in ±T/2 snap to the epoch | As above, with the `t_user` offsets `{0, .3, .1, −.49, .37, −.14, 0, .44}·T` | 0/+10 µs launch and RTP instant, ±10 µs elapsed |
| `st20p_exact_user_pacing` | Exact pacing launches packet 0 at the request, with no snap | TX at `t_user` (offsets −100 µs to +320 µs). `RTP == tick(t_user)`. | 0/+10 µs launch, −5.56/+15.56 µs RTP instant, ±10 µs elapsed |
| `st20p_user_pacing_interlaced` | The user-pacing contract for each field, 1080i50 | As `st20p_user_pacing` with `T` = 20 ms and step 1800. A field whose nearest slot is off the ST 2110-21 frame grid (first field even, second field odd) goes one slot later. `second_field` alternates from a first field. | 0/+10 µs launch and RTP instant, ±10 µs elapsed |
| `st30p_user_pacing` | User-paced audio gets the stamp and the send time of the request | `t_user(n) = 600 ms + n·10 ms` from PTP zero. `RTP == tick48k(t_user)`, step 480. TX count == RX count. | 0/+40 µs (+80 µs for buffer 0) |
| `st20p_redundant_1080p59_s8_equal_vrx_margin` | RL pacing does not depend on the TX scheduler that a session lands on. It does not prove the first-packet latency: the rx_timing acceptance suite and the unit model cover that. | Equal VRX margins, see [below](#equal-vrx-margin-oracle) | 1 packet |
| `st30p_default_timestamps` | Default audio starts on the packet-time grid | The frame 0 RTP, as TAI, is a multiple of 1 ms, and less than one buffer before its (software) RX time. Step 480. | Exact |
| `st30p_redundant_latency`, `st30p_redundant_latency2` | The ST 2022-7 audio merge, with R 10 ms behind, and with P stopped after 10 s | `_latency`: the packets on each port == TX ± 10 %. `_latency2`: the packets on port 1 (R) == TX ± 10 %, port 0 > 0, the accepted packets == TX ± 1 %. Both: loss ≤ 0.1 %, RX buffers == TX ± 1 % (100 RX buffers). | Counts |
| `st40p_user_pacing`, `st40p_user_pacing_59fps`, `st40p_user_pacing_offset_jitter` | ST40 user pacing snaps to the nearest epoch, at 60p and at 59.94p (steps 1501/1502) | TX at `round(t_user/T)·T`. `RTP == tick90k(TX)`. The step from the planned grid. | Software RX time in [0, +1 ms] |
| `st40p_exact_user_pacing` | Exact ST40 pacing sends at the request | TX at `t_user`. `RTP == tick(t_user)`. No step check. | Software RX time in [0, +1 ms] |
| `st20_tx_tasklet_sleep_idle_peer` | With `MTL_FLAG_TASKLET_SLEEP`, an idle TX video session after a busy one on one scheduler does not let it sleep while the busy one has packets to build | Scheduler iterations (the idle session's `get_next_frame` counts them) per user-paced frame 100 ms ahead: in the first 10 ms (TX ring prefill) and from 20 to 60 ms (nothing to do) | ≥ 64, ≤ 200 |
| Other NoCtx tests | ST20 2022-7 even/odd loss recovery, epoch recovery after a PTP step, TSN packet spread and epoch recovery (`_pf_`), ST20p TX multithread stability (default 1800 s), ST20p RX and TX mono pool at full rate with one session for each scheduler, ST40 interlace, split and auto-detect, 32–128 and asymmetric queue init | Stats, counts, frame content | See each file |

#### RL wire oracle

`st20p_rl_staged_overload_is_loud` and the VRX margin case run one load through `runRlMix()`
(`st20p_vrx_margin_tests.cpp`): ST20p video TX, with the PTP time of MTL on the RX PHC
(`PhcFollowingClock`), and `dump_period_s` = 1. Each received leg is an `RlWireCheck`. It starts 20
s after the first frame of the leg, and runs until the runner closes the window, 30 s after the last
staged create.

The TX scheduler with the most sessions is the **loaded** scheduler. The received sessions on the
other schedulers, on the same ports and NIC, are the **control** (≥ 2 sessions). Each other
scheduler holds at most half the sessions of the loaded scheduler.

The oracle judges what the library controls. How late a packet is in the middle of a frame also
depends on the NIC and DMA path of the host, which both groups share. So the oracle judges it
against the control, not against 0, and as **d**: `vrx_min` less the unrounded VRX of packet 0,
(`TR_offset` + Trs − `fpt`) / Trs. A constant delay of the packets of a session or of a frame, such
as the queue arbitration order, moves both terms and cancels. The parser truncates the VRX of each
packet toward zero, so a packet up to one slot late reads 0.

The VRX margin case is the compliant load, and it must raise no RL line:

- Packet 0, judged from its NIC time, has `fpt` ≤ `TR_offset` and is on the epoch of its RTP. It is
  never before its launch target by more than the largest lag of the PHC follower. The staged cell
  does not apply this last rule: each create commits the RL hierarchy of the VF, which can release
  the queues that already stream up to ~0.7 µs early. No frame between the first and the last frame
  of the window is missing.
- **B1, for each port, on d**: the loaded frames are not worse than the low tail of the control. The
  oracle takes each distinct value t among the lowest d of the control and its 1 % and 5 %
  quantiles. At each t, it runs a one-sided Fisher exact test of the control frames with d ≤ t
  against the loaded frames with d ≤ t − 1. So a loaded group less than a slot later, or a ±1 of the
  truncation, never counts. Few thresholds keep the Bonferroni alpha high enough for a sparse tail.
  A t shows the loaded frames worse when p < 10<sup>-3</sup> / the number of tests of the cell
  (Bonferroni), and their share is ≥ 0.1 % and twice the share of the control. The test looks only
  at the tail: above the tail, a loaded scheduler that is later by a fraction of a slot, still well
  in VRX, would be significant over ~10 k frames.
- **B1, for each port, on the margin of packet 0**, (`TR_offset` − `fpt`) / Trs. A frame that is
  late as a whole moves this margin, but keeps its d. The oracle runs the same tail test, where t −
  1 gives one Trs of tolerance, and adds its tests to the Bonferroni count. It assumes that the
  arbitration lag of the NIC between its first and its last queue stays under one Trs. The headroom
  of that lag is (1 − link fill) × Trs.
- Each B1 check fails only when it also fails with each loaded session left out in turn. B1 accepts
  a defect of one loaded session alone as a gap. The equal margin check of each session against the
  best session covers that gap. The oracle prints the frames with `vrx_min` < 1 and < 0, and does
  not judge them.
- **C1, for each port**: the stretch of the median frame is ≤ 2 Trs, so the shaper is not slower
  than trained. The stretch is the time from the first to the last packet of a frame, less (packets
  − 1) × Trs (`ipt_avg` × `pkts_cnt` from the parser). A late NIC path delays packet 0 and the last
  packet by the same time. The pad rule alone leaves up to about one pad of stretch in each frame,
  by its phase. A platform delay of the last packets of a few frames does not move the median. A
  shaper 0.05 % slower than trained adds 2 Trs.
- `RlLogTap` (`mtl_set_log_printer`) counts the `frames may break VRX` lines (for each session,
  named `rl_tx_<i>`) and the `frames fall behind` lines (for each scheduler). A compliant cell
  allows none of them in a stats period that started in the window. The window must hold a parsed
  dump for each second, except 2.
- The window is `RL_INVALID`, and the case fails, when one of these is true: `MTL_CPU_ISOLATION` is
  not `exclusive`, the PHC follower is not healthy, a frame has a software time, RX lost packets or
  buffers, the TX app had no frame ready (`stat_user_busy`), the TX link is slower than the load or
  unknown (both legs count on one PF), or a failed TX session create cut the ramp short. The failed
  create also gives its own failure, with no tag. The oracle does not also hold a leg that lost
  packets to each frame of the window, so a loss alone fails on `RL_INVALID` lines only. The VRX
  margin case fails these conditions as hard checks, without the `RL_INVALID` tag.

Each case prints one `RL_TREND {json}` line. It holds the host, the worst `vrx_min`, the sessions on
each scheduler, and for each port: the frames of each group, the minimum, p1 and median, the frames
below 1 and below 0, the quantiles of d and of the margin of packet 0 with the B1 verdicts (with
each loaded session in, and the best result with one left out), and the median and largest stretch.
The staged case adds its library-worse periods. In a staged run that fell behind, the largest number
of sessions on one scheduler is the capacity at which it fell behind. The staged case copies each
payload (`MTL_FLAG_TX_NO_CHAIN`), so its core overloads before the TX link does, or the case skips.

The staged case first makes sessions 0 and 1 (received). It holds the place of each later session on
their scheduler, so that its 2 control sessions go to another scheduler, which stays light.

A stats period is **library-worse** for a received session on the loaded scheduler when one of these
is true:

- The d of its frames in the period are worse than those of the control in the same period, or the
  margins of its packet 0 are worse. The oracle uses the B1 tail test, with the Bonferroni count
  over each period, session, value and port.
- A frame has packet 0 past `TR_offset`, or is on another epoch.

Each session is its own loaded group there, so the oracle leaves no session out. For the loaded
scheduler, only a `frames fall behind` line with its `lead` part counts, to stop the staging or to
carry a period. The round part is a loop average over 2 s, and is not tied to the period.

A few silent bad frames in a period do not make the period library-worse. So the oracle pools the
frames of each session over its periods with neither line, against the frames of the control in the
same periods. The B1 tail test must not reject this pool on d or on the margin of packet 0.

Before the first library-worse period, a `frames may break VRX` line in a period without
`frames fall behind` is a false alarm when the wire shows that the frames of that session are good.
The frames are good when no frame has d more than one slot below the lowest d of the control in the
period, no frame has a margin of packet 0 more than one Trs below the lowest of the control, and no
frame has `vrx_min` < 0. The control legs must miss no frame. At most 10 % of the periods of the
received sessions can lack control frames.

A ramp can make each session with no sign of overload in the window: each received frame is there,
none is negative, packet 0 is never late and never on another epoch, and the loaded scheduler prints
no `frames fall behind` line. Such a ramp needs no library-worse period. It must raise no false
alarm over the whole window, and the case skips.

`st20p_rl_staged_overload_is_loud`:

- **Load**: 2 received and 2 control 1080p59.94 sessions. Then one more session each second on the
  loaded scheduler, until it prints `frames fall behind` with a lead (≤ 90 % of the TX link). Then
  30 s more.
- **Expect**: ≥ 1 library-worse period, else `RL_INVALID`. Each such period has both lines. ≥ 1
  quiet period before it, and no false alarm. The silent pool is not worse. The control is quiet and
  complete. No overload: SKIP.

#### Equal VRX margin oracle

`st20p_redundant_1080p59_s8_equal_vrx_margin` runs 8 ST 2022-7 1080p59.94 sessions. It makes all the
TX sessions first, so one TX scheduler holds ≥ 3 sessions and ≥ 2 schedulers are in use. Else the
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
packets, and the sessions on the busy TX scheduler failed the margin check. Without them, leg R also
finished more than 4 packets behind on 1799 of 1799 frames, because the redundant leg looked up the
wrong trained rate.

On shared CPUs (E830 VF TX and RX), the margin check passed 18 of 18 runs, with a spread of
0.17–0.40 packets. But a shared CPU can underflow each session of one TX scheduler at the same time
(up to 8 of 1799 frames seen). The case also runs the RL wire oracle on both legs, so it needs an
exclusive partition.

### Failure signatures

| Symptom | Likely cause |
| --- | --- |
| The elapsed error jumps by ~2^32 ns (≈4.29 s), or "NIC RX timestamp moved backwards" | The iavf vector RX path dropped a descriptor timestamp and corrupted the 32→64-bit extension. Make sure that the `nb_rx_desc` workaround in `dev_config_port()` is active (knowledge base §7). |
| `TX_VIDEO_SESSION(...): transmitter mismatch troffset N` next to a late frame | The tasklet stalled over the RL warm-up window, so it sent no pads (`stat_trans_troffset_mismatch`). Look for a busy or shared lcore. |
| `st30p_user_pacing` fails on one late buffer | Kernel housekeeping or preemption of the TSC-paced audio scheduler. Make sure that the case ran in an exclusive partition. Also look at the work that needs boot parameters, in the [CPU isolation limits](README.md#limits). |
| `st30p_user_pacing ... needs an exclusive CPU partition` | The case did not run under `tests/tools/isolate/isolate.sh` with an exclusive partition. Use `KahawaiTest --nic`. See the `WARNING` of the wrapper. |
| `st30p_redundant_latency*` RX buffers short of TX, and the message shows `stat_slot_get_frame_fail` | Back-pressure: the RX consumer did not return buffers, and the session refused packets. |
| An error of about `T` from one frame to the end | A frame was lost or a slot was skipped, so `idx_rx` no longer matches the TX index. Look at `stat_epoch_drop` and at the RX loss. |
| `frames timed with software RX times` | The RX port gives no NIC RX timestamps, and the parser used software times. MTL drops `MTL_FLAG_ENABLE_HW_TIMESTAMP` with no message when the port does not have the offload. |
| `MTL's PTP time did not follow the RX PHC` | Something (ptp4l, phc2sys) stepped the PHC of the RX PF, or steers it more than 100 ppm off. Or the PHC reads failed or left gaps (E810 reads that miss ±1 µs). Or the follower thread did not get its CPU. |
| `this leg finished more than 4 packets … behind the other` | TX paces the two 2022-7 legs of a session apart (for example, the queue of one leg has the wrong rate), the leg lost packets, or the RX tasklet stalled at the frame tail. The oracle does not time the tail of the lagging leg. |
| `TX sessions per scheduler: … the check needs one scheduler with >= 3 sessions` | The scheduler quota or the lcore count changed. The 8 sessions no longer share TX schedulers, and the VRX check would compare nothing. |
| `dev_eal_init, eal not support re-init` | A second `mtl_init()` in one process. The planner gives each NoCtx case a process of its own, so look for a case that calls `mtl_init()` twice. A case that needs a second `mtl_init()` runs it in a child of `fork()`. |
| `NoCtxTest::SetUp: shared MTL handle is already active` | A NoCtx case ran in a process with a live shared handle. Remove `--single_process`. |
| After a pass: `EAL: PANIC in eal_intr_thread_main(): Error adding fd N epoll_ctl, Bad file descriptor`, or SIGSEGV in `mt_dev_if_uinit` | The race between the iavf close and the interrupt callback. Make sure that the DPDK build has [patch 0009](../../patches/dpdk/26.07/0009-net-iavf-fix-interrupt-callback-race-on-close.md). |

For the TX statistics (`stat_epoch_drop`, `stat_epoch_onward`, `stat_error_user_timestamp`), see the
[session statistics](../debugging/stats_guide.md) and knowledge base §5.
