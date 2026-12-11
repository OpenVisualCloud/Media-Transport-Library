# CPU isolation wrapper

`isolate.sh [--] <command...>` runs one command at nice −20 inside a cgroup v2
cpuset partition that exists only while the command runs. The integration runner
(`tests/integration_tests/runner/gtest_runner.py`) uses it for the strict NoCtx
cases in `NOCTX_ISO`,
and acceptance tests sensitive to CPU stalls for RxTxApp (`cpu_isolation="require"`).
Background on static and dynamic CPU isolation: [doc/performance/isolation.md](../../../doc/performance/isolation.md).

## Environment

| Variable | Set by | Values |
|---|---|---|
| `MTL_ISOLATE` | caller | `off` (default) runs the command as is; `try`; `require` |
| `MTL_ISOLATE_PORTS` | caller | Comma-separated PCI BDFs, the MTL primary port (port P) first |
| `MTL_ISOLATE_MEM_PORTS` | caller | Comma-separated PCI BDFs whose NUMA nodes join `cpuset.mems` only, no CPUs: RX ports timed by their NIC on another node |
| `MTL_CPU_ISOLATION` | wrapper, for the command | `exclusive` or `none` |

If the partition is unavailable, `try` prints one `WARNING` with the reason and
runs the command unconfined; `require` prints `isolate.sh: ERROR ... (<why>)`
and exits without running it: 3 when another wrapper holds the lock, else 1.
Usage errors exit 2. Otherwise the command's exit status is the
wrapper's. CI (`.github/scripts/gtest.sh`) runs NoCtx with `MTL_ISOLATE=require`.

## Requirements

- Root (the acceptance hook calls it through `sudo -n`).
- cgroup v2 with the `cpuset` controller (`/sys/fs/cgroup/cgroup.controllers`). If
  it is not enabled for the root's children (`cgroup.subtree_control`),
  `isolate.sh` enables it, which restricts nothing; systemd may turn it off
  again, and the next wrapper re-enables it.
- The `isolated` value of `cpuset.cpus.partition`, Linux 6.1 or later.
  `cpuset.cpus.exclusive` (Linux 6.7) is written when present. Validated on 6.8.
- No root-level sibling cgroup with an explicit overlapping `cpuset.cpus`,
  such as k3s's `kubepods.slice` (`AllowedCPUs=0-255`): the kernel then
  refuses the partition. `isolate.sh` never changes other cgroups to make room.
- At least 6 physical cores on each port's NUMA node.

## What it does

- **Partition.** Creates `/sys/fs/cgroup/mtl-isolate-<pid>` with
  `cpuset.cpus` = the chosen CPUs (and `cpuset.cpus.exclusive`),
  `cpuset.cpus.partition` = `isolated`, and reads the state back. Those CPUs
  leave every other cgroup and load balancing, so no foreign task (containers,
  pods) runs there. The cgroup gets `cgroup.pressure=0`, which stops its PSI
  averaging.
- **CPUs.** For each distinct NUMA node of the ports: the 4 highest-numbered
  physical cores plus their SMT siblings, never the node's first 2 cores. The
  partition is the union, and `cpuset.mems` is the ports' nodes plus those of
  `MTL_ISOLATE_MEM_PORTS`. MTL binds each
  scheduler to its port's node, so every port node needs CPUs. Setup fails if a
  port's node cannot be resolved or has too few cores.
- **Port P.** EAL's main lcore is the partition's first CPU, and `mtl_init()`
  binds the main thread to port P's node (`numa_bind`). Setup fails unless that
  CPU is on port P's node, i.e. port P's node must hold the partition's
  lowest-numbered CPU. Do not pass `--lcores`: EAL then pins its main lcore to CPU 0,
  outside the cgroup.
- **Start CPU.** The command starts on the partition's first CPU, EAL's main
  lcore, which runs no MTL scheduler.
- **Housekeeping, exclusive mode only.** IRQ affinities
  (`/proc/irq/*/smp_affinity_list`) are moved off the partition where the
  kernel allows it, `/proc/irq/default_smp_affinity` excludes it (VF MSI-X
  vectors are only allocated when the ports open), `vm.stat_interval` is
  raised to 120 s, and `kernel.numa_balancing` is set to 0 where the kernel
  has it: its scan runs as task work on the busiest threads, the MTL
  schedulers, and stalls them for up to ~400 µs. The originals are written to
  `/run/mtl-isolate-<pid>.restore` first and restored on exit.
- **Host impact.** While the command runs, the partition's CPUs are taken from
  all other workloads, movable IRQs run only on the other CPUs, system-wide
  VM counters fold per-CPU deltas only every 120 s, and automatic NUMA
  balancing migrates no process's memory.

## Cleanup and sweep

On exit the wrapper terminates what is left in its cgroup, removes it and
restores the saved settings. If the wrapper is SIGKILLed, a watcher in its own
session does this, so a kill of the wrapper's session or process group does not
reach it, and it ignores SIGPIPE in case its stderr pipe is already gone. If
both die, the next wrapper or `isolate.sh --sweep` (root) does; it exits 1 if
a partition is left, 3 if the lock is held. `.github/scripts/gtest.sh` sweeps
before and after the NoCtx run, the acceptance suite at session start, and
`task cleanup` at the start of each CI test job. `/run` is
tmpfs, so a reboot also resets the settings. Wrappers and sweeps serialize on
`flock /run/mtl-isolate.lock` (a wrapper waits 10 s, then gives up), and remove
the stale `mtl-isolate-*` cgroups of dead wrappers.

## Limits

- An isolated partition does no load balancing, so a thread runs where it
  starts: every unpinned thread shares the partition's first CPU.
- The app's main thread is placed only by the wrapper's start CPU, because EAL
  init runs in its own pthread.
- The 4th scheduler on a node lands on the SMT sibling of the main CPU.
- Not covered without boot parameters: the timer tick (`nohz_full=`), RCU
  callbacks and expedited grace periods (`rcu_nocbs=`), per-CPU work queued on
  the CPU that triggered it, and managed or per-CPU IRQs.
- RL video queues packet 0 behind warm-up pads the NIC shaper drains up to its
  target, so a late tasklet delays it only when it misses the warm-up window
  (`warm_pkts` packets, ~120 µs at 2160p59), or when there is no pad plan
  (unmeasured pad interval, unknown burst bucket) or a stall inside a pad burst
  (over 2 µs) and `WAIT_TARGET` holds it until its target.
