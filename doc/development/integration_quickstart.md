# Integration Tests: Build and Run

[Integration tests](../tests/integration.md) tells what `KahawaiTest` tests, how the process planner and the support contract work, and how to add a test.

## Build

`./build.sh` builds `build/tests/KahawaiTest`. A run needs NIC ports (VFs or PFs), hugepages, and root or [these permissions](ci_runner_setup.md#the-account-that-runs-the-tests).

- A build type other than release, for example `./build.sh debug` or `./build.sh debugonly`, defines `MTL_SIMULATE_PACKET_DROPS`. `NoCtxTest.st20p_redundant_latency_drops_even_odd` skips without it.
- `.github/scripts/gtest.sh` runs `.local_install/mtl/bin/KahawaiTest` when `.local_install/` exists, else `build/tests/KahawaiTest`. `KAHAWAI_TEST_BINARY` selects another binary.

## Options

| Option | Function |
| --- | --- |
| `--p_port <bdf\|kernel:lo>` | The primary port (TX, port 0) |
| `--r_port <bdf\|kernel:lo>` | The secondary port (RX, port 1) |
| `--port_list <p0,p1,...>` | A comma-separated list of up to 4 ports |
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

KahawaiTest also takes `--gtest_filter <pattern>` and `--gtest_output <spec>` with a space. It refuses `--gtest_repeat` and `GTEST_REPEAT`: a repeat keeps only the results of its last round, so run KahawaiTest again.

## Environment variables

| Variable | Set by | Function |
| --- | --- | --- |
| `MTL_LCORE_ARGUMENT` | The caller | The CPUs of the DPDK lcores, for example `54-63`. An `isolated_cpus` case fails unless the kernel isolates each of them: see [CPU isolation](#cpu-isolation). |
| `MTL_TEST_IP_RANGE` | The caller | The port addresses: a unicast range `a.b.c.d/len` of 16 addresses or more. The default is `192.168.0.0/25`. |
| `MTL_TEST_MCAST_RANGE` | The caller | The multicast groups: a multicast range `a.b.c.d/len` of 16 addresses or more. The default is `239.1.0.0/25`. |
| `NOCTX_REQUIRE_STRICT` | `KahawaiTest --nic`, when the caller did not set it | `1`: an unsuitable strict topology fails, and does not skip |
| `MTL_TEST_LINK_MBPS` | `KahawaiTest --nic`, when the caller did not set it | The lowest link speed of the PFs of the ports. `MTL_TEST_REQUIRE_LINK_BPS()` reads it. |
| `NOCTX_TEST_DURATION` | The caller | The run length of a NoCtx case in seconds, 1 to 3600. The default is 20. |
| `MTL_TEST_SEED` | The caller | The seed of the random test data. The default is fixed, so each run sends the same data. |
| `GTEST_FILTER` | The caller | As `--gtest_filter`. The planner removes it from each child. |
| `KAHAWAI_TEST_BINARY` | The caller of `gtest.sh` | The binary: see [Build](#build) |
| `MTL_NIC_LABEL` | The caller of `gtest.sh` | The card tag, when the first argument is not a tag |

## Run as CI does: gtest.sh

```bash
sudo -E .github/scripts/gtest.sh e810                                 # the nightly job of a card
sudo -E .github/scripts/gtest.sh e810 --pr                            # the pull request job
sudo -E .github/scripts/gtest.sh e810 --gtest_filter='NoCtxTest.*'    # the NoCtx cases of a card
sudo -E .github/scripts/gtest.sh e830_pf                              # the *_pf_* cases: it binds the 2 PFs to vfio-pci
```

`gtest.sh <tag> [KahawaiTest options]` prepares the hardware of one card, then runs `KahawaiTest --nic=<tag>`. It does these steps:

1. It finds the ice PFs with link up (`script/mtl_nicctl.sh list up`). It skips a card whose `sriov_numvfs` the account cannot write: that card belongs to another account. It keeps each pair of PFs of one card that `KahawaiTest --nic=<tag> --port_list=<a>,<b> --list_plan --gtest_filter=-*` accepts.
2. When the plan of the tag has a `pf_pair` case that runs (`e830_pf`), it removes the VFs of the first pair, binds the two PFs to `vfio-pci`, and passes `<a>,<b>`. It refuses this (exit 3) while `vfio_pci` has `disable_idle_d3=N`: an E830 with both PFs in D3hot loses its PTM time until a reboot (SDBQ-4509).
3. Else it makes 2 new trusted VFs on each PF of the first pair (`create_tvf`, which first removes the old VFs), and passes the VFs as `A0,B0,A1,B1`.
4. It prints `Runner: <uname -a>` and `Card <tag>: PF <a> and PF <b>, ports <ports>`, and runs `KahawaiTest --nic=<tag> --port_list=<ports> "$@"`.
5. It leaves the PFs and the VFs as they are. `task cleanup` runs before and after each CI job. It stops the test processes, and `stabilize-nics.sh` puts each PF on `vfio-pci` back on its kernel driver, removes the VFs of each ice PF, and gives a CORE reset to an ice card with a TX rate limit left, or with a PTM time more than 10 us off (SDBQ-4509). Each job makes the VFs that it needs.

`gtest.sh` calls no `sudo`: run it as root, or as an account with [the permissions of the tests](ci_runner_setup.md#the-account-that-runs-the-tests). `vfio-pci` must be loaded. Each call of `mtl_nicctl.sh` has a limit of 180 s, because a wedged driver blocks it. `task ci:gtest-nightly -- <tag>` runs the same script.

| Exit status | Meaning |
| --- | --- |
| 0 | Each case passed, or failed as a known bug (XFAIL) |
| 1 | A case failed |
| 2 | Usage error, no binary, or no card of the tag with 2 ports up that the account can change. Or KahawaiTest refused an option, a port, an address range or a need. |
| 3 | Host fault: `mtl_nicctl.sh` did not end in 180 s, or `bind_pmd` or `create_tvf` failed. Or, in GitHub Actions, `MTL_TEST_IP_RANGE` or `MTL_TEST_MCAST_RANGE` is not set. |
| 128 + N | A signal N stopped the run |

## Run by hand

```bash
# The shared cases of one suite, on 2 VFs of one PF, in one process
sudo ./build/tests/KahawaiTest --port_list=0000:xx:01.0,0000:xx:01.1 --gtest_filter='St30p.*'
# One NoCtx case in this process, for 60 s. An unsuitable topology fails, and does not skip.
sudo NOCTX_TEST_DURATION=60 NOCTX_REQUIRE_STRICT=1 ./build/tests/KahawaiTest \
  --port_list=0000:xx:xx.x,0000:yy:yy.y --gtest_filter=NoCtxTest.st20p_user_pacing
# The contract of a card on your own ports, on isolated CPUs
sudo MTL_LCORE_ARGUMENT=<CPUs> ./build/tests/KahawaiTest \
  --nic=e810 --port_list=<A0>,<B0>,<A1>,<B1> --gtest_filter='NoCtxTest.st30p_*'
```

Without `--nic`, each case runs on the given ports, and `MTL_TEST_NA()` skips. The strict NoCtx cases skip on an unsuitable topology, unless `NOCTX_REQUIRE_STRICT=1`.
KahawaiTest finds the `NoCtxTest.*` cases in the selection itself. [Process model](../tests/integration.md#process-model) tells which cases share a process.

## The e830_pf phase

The `e830_pf` tag has only `pf_pair` and `launch_time`. So it runs the two `*_pf_tsn_pacing` cases (TSN launch-time pacing), and leaves out the others. The nightly `e830` job runs `gtest.sh e830` (the VF cases), then `gtest.sh e830_pf` on the same runner, also after a failed VF phase.
Each phase has its own report. `gtest.sh` binds the two PFs to `vfio-pci` for this phase, and `task cleanup` binds them to ice after it.

## CPU isolation

A case that needs `isolated_cpus` runs only when each CPU of `MTL_LCORE_ARGUMENT` is in `/sys/devices/system/cpu/isolated` and in `/sys/devices/system/cpu/nohz_full`. The boot parameters `isolcpus=` and `nohz_full=` put it there. Else the case fails and names the CPU: it does not skip, with or without `--nic`, as root or not.
[CPU isolation](../performance/isolation.md) gives the background.

`sudo` drops the variable. Use `sudo -E`, or give it on the command line: `sudo MTL_LCORE_ARGUMENT=<CPUs> ...`.

## Print the plan

```bash
./build/tests/KahawaiTest --nic=e830 --pr --list_plan   # what a pull request run on an e830 does with each case
```

[The plan](../tests/integration.md#the-plan---list_plan) tells what each column means. `gtest.sh` uses `--list_plan` to check that a pair of PFs is the card, and to find out if the tag has `pf_pair` cases.

## Removed options

KahawaiTest refuses each removed mode option with `option --<name> was removed: <replacement>` and exit status 2. The NoCtx cases test these modes:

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

`--auto_start_stop` and `--no_ctx_tests` stay as aliases with no function. KahawaiTest prints `option --<name> is always enabled by default`.

`tests/integration_tests/noctx/run.sh` is removed. It ran each NoCtx case in a process of its own, and waited 20 s between two processes. The planner does the same with no wait.

## Messages of the planner

| Message | Meaning |
| --- | --- |
| `=== KahawaiTest phase <n>: <label> on <setup>[, isolated] ===` | A process starts. The label is the suite, or the NoCtx case. |
| `Left out: <count> cases: <why>; --list_plan names them` | `--nic` or `--pr` left cases out (stderr) |
| `[  FAILED  ] <case>: <tag> must pass <setup>: the ports give no <setup>` | The card must pass the case, but the ports of the run do not give its setup. No process starts. |
| `[  FAILED  ] <case>: <tag> must pass <setup>: CPU <n> of MTL_LCORE_ARGUMENT is not in <list>` | An `isolated_cpus` case, and the kernel does not isolate the CPU. No process starts. |
| `[  FAILED  ] <case>: the process ended with <rc> before it wrote a result; see the log` | The child crashed, or a signal stopped it, before it wrote its JSON file |
| `Phase '<label>' did not end in <900 or 2100> s; stopping it` | A shared suite ran past 900 s, or a NoCtx case past 2100 s |
| `main, --gtest_repeat and GTEST_REPEAT are not supported: run KahawaiTest again` | `--gtest_repeat` or `GTEST_REPEAT` is set. Exit status 2. |
| `<variable>=<value> is not a <kind> range a.b.c.d/len of 16 addresses or more` | `MTL_TEST_IP_RANGE` or `MTL_TEST_MCAST_RANGE` is not valid. `a.b.c.d` must be the first address of the range. Exit status 2. |
| `An earlier run left <PFs> on vfio-pci` | `gtest.sh`: a killed run of a `_pf` tag left the PFs on `vfio-pci`; it binds them to `ice` again first |
| `Phase '<label>' terminated by signal <n>` | A signal ended the child |
| `check_card_ports, port <port> is the device <id>, not an <tag>` | `--nic` names another card than the ports. Exit status 2. |

## The nightly report

Each nightly gtest job uploads `gtest-results/<tag>/` (the JSON files and `gtest.log`) as the artifact `nightly-gtest-report-<tag>`, and the system status as `system-info-<tag>`. The `combined-report` job reads them into `combined_nightly_report.html` ([the nightly report](../tests/README.md#the-nightly-report)):

- The GTest summary, and the results by card tag and suite.
- The GTest support matrix: one row for each case with its needs, one column for each card tag. A case that ran on more than one setup of a tag shows its worst result, in this order: FAIL, XFAIL, XPASS, PASS, SKIP, N/A.
- The profile of a case is the `<setup>` of its filename.

| JSON result | Report |
| --- | --- |
| A failure | FAILED |
| A skip whose `mtl_skip` starts with `n/a:` | N/A |
| Another skip | SKIPPED |
| A failure with `mtl_bug` | XFAILED, with `known bug: <bug>` in its log |
| A pass with `mtl_bug` | XPASSED, with `known bug: <bug>` in its log |

The report expects the tags `e810`, `e830`, `e830_pf` and `e835`. A missing or empty artifact gives a FAILED row, so a gap does not look like a pass. A file that is not valid JSON (a process killed while it wrote) gives one FAILED row, `Unreadable.<file>`; the other files keep their results. A card whose `gtest.log` has KahawaiTest phases but no JSON file was killed, and also gives a FAILED row.

A `--nic` run first deletes the result files of an earlier run in its output directory (`<name>.<n>.<setup>.<ext>`), so the report reads only this run.

A failed, cancelled or timed-out gtest job, also of a pull request, puts its `gtest-results/<tag>/` and `system-info-<tag>/` on the lab share, in the directory of the run beside the build that it tested: `mtl-build-<sha256 of the build>-gtest-logs-<job>-<tag>-<attempt>.tar.gz`.

## Failure signatures

These are the failures of the NoCtx timing cases. [Timing model](../tests/integration.md#timing-model) and the [RL wire oracle](../tests/integration.md#rl-wire-oracle) tell what each case measures.

| Symptom | Likely cause |
| --- | --- |
| The elapsed error jumps by ~2^32 ns (≈4.29 s), or "NIC RX timestamp moved backwards" | The iavf vector RX path dropped a descriptor timestamp and corrupted the 32→64-bit extension. Make sure that the `nb_rx_desc` workaround in `dev_config_port()` is active ([RX Timing Parser](../design.md#616-rx-timing-parser)). |
| `TX_VIDEO_SESSION(...): transmitter mismatch troffset N` next to a late frame | The tasklet stalled over the RL warm-up window, so it sent no pads (`stat_trans_troffset_mismatch`). Look for a busy or shared lcore. |
| `st30p_user_pacing` fails on one late buffer | Kernel housekeeping or preemption of the TSC-paced audio scheduler. Look for IRQs, RCU callbacks and per-CPU work on the isolated CPUs ([CPU isolation](../performance/isolation.md)). |
| `needs isolated CPUs, but <why>` | `MTL_LCORE_ARGUMENT` names no CPUs, or CPUs that the kernel does not isolate. See [CPU isolation](#cpu-isolation). |
| `st30p_redundant_latency*` RX buffers short of TX, and the message shows `stat_slot_get_frame_fail` | Back-pressure: the RX consumer did not return buffers, and the session refused packets. |
| An error of about `T` from one frame to the end | A frame was lost or a slot was skipped, so `idx_rx` no longer matches the TX index. Look at `stat_epoch_drop` and at the RX loss. |
| `frames timed with software RX times` | The RX port gives no NIC RX timestamps, and the parser used software times. MTL drops `MTL_FLAG_ENABLE_HW_TIMESTAMP` with no message when the port does not have the offload. |
| `MTL's PTP time did not follow the RX PHC` | Something (ptp4l, phc2sys) stepped the PHC of the RX PF, or steers it more than 100 ppm off. Or the PHC reads failed or left gaps (E810 reads that miss ±1 µs). Or the follower thread did not get its CPU. |
| `this leg finished more than 4 packets … behind the other` | TX paces the two 2022-7 legs of a session apart (for example, the queue of one leg has the wrong rate), the leg lost packets, or the RX tasklet stalled at the frame tail. The oracle does not time the tail of the lagging leg. |
| `TX sessions per scheduler: … the check needs one scheduler with >= 3 sessions` | The scheduler quota or the lcore count changed. The 8 sessions no longer share TX schedulers, and the VRX check would compare nothing. |

For the TX statistics (`stat_epoch_drop`, `stat_epoch_onward`, `stat_error_user_timestamp`), see the [session statistics](../debugging/stats_guide.md) and [RL pacing](../performance/rl_pacing.md).

## Troubleshooting

| Symptom | Cause and repair |
| --- | --- |
| `dev_eal_init, eal not support re-init` | A second `mtl_init()` in one process. The planner gives each NoCtx case a process of its own, so look for a case that calls `mtl_init()` twice. A case that needs a second `mtl_init()` runs it in a child of `fork()`. |
| `NoCtxTest::SetUp: shared MTL handle is already active` | A NoCtx case ran in a process with a live shared handle. Remove `--single_process`. |
| `Cannot run mixed or multiple NoCtxTest cases inside --single_process` | Remove `--single_process`, so that the planner gives each NoCtx case its own process |
| `MTL_NEEDS has the unknown need <need>` (exit status 2) | A need that is not a key of `kFeatureKeys` in `harness/cards.hpp` |
| After a pass: `EAL: PANIC in eal_intr_thread_main(): Error adding fd N epoll_ctl, Bad file descriptor`, or SIGSEGV in `mt_dev_if_uinit` | The race between the iavf close and the interrupt callback. Make sure that the DPDK build has [patch 0009](../../patches/dpdk/26.07/0009-net-iavf-fix-interrupt-callback-race-on-close.md). |
| `gtest.sh`: `Error: host fault: mtl_nicctl.sh <cmd> did not end` (exit status 3) | A wedged driver. Recover the host, then run again. |
| `gtest.sh`: `Error: <account> has no <tag> with 2 ports up` (exit status 2) | No two ice PFs of one card of the tag have link up, or the account cannot write their `sriov_numvfs` |
