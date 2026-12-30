# Performance goals

Each performance case has a goal: the sessions that MTL must carry on a count of cores.
The goals are in `tests/acceptance/tests/dual/performance/goals.yaml`, and they are for the
performance rig: a goal has no meaning on another host.

A case runs the load of its goal one time. When MTL fails the run, it runs one more time.
A second failure makes the case and the job red. Some runs say nothing about MTL: packets
were lost between the hosts, the sender did not keep its rate, or a host had no free
hugepages. Such a run is repeated, with at most three runs in all.

## The most sessions

After a case carried its goal, it measures how much more MTL carries. This part never makes a
case red.

1. The sender and the receiver start one time, with the sessions of the goal. The other
   sessions are in their configuration as `standby_replicas`, and do not run.
2. The test sends `SIGUSR1` to both apps. Each signal starts one more session, and the
   sessions before it keep running. The test adds one at a time.
3. It lets two statistics dumps pass, and judges the next three (30 s). When they do not pass,
   it judges three more. When packets were missing and MTL logged no drop, it first starts both apps
   again with the same load.
4. The first load that does not pass ends the search. The result is the load before it.

A port takes sessions up to its line rate: 36 of 1080p59 on 100 Gb/s. The next session goes to
the second port. The ports of one card share its limit, 100 Gb/s for an E810 and 200 Gb/s for
an E830 or E835. The test reads the speed of each link, and stops when all ports are full. A
redundant session needs both ports, so a redundant case ends at 36 on an E830, and at 18 when
both ports are of one E810.

A single-core case stays on its core, and one scheduler takes 60 sessions at most. In a multi-core case each core takes as many sessions as
at the goal, and the sessions above the goal get more cores.

"Most sessions" in the report has the sessions, the rate of each port, and the limit:

| Limit | Meaning |
| --- | --- |
| MTL | MTL did not keep the rate of one session more |
| MTL, at the goal in flight | The goal passed, but its sessions did not when the test measured them again |
| line rate | The ports are full. MTL can carry more |
| sender, receiver, host | The other app or a host stopped it, so MTL can carry more |
| not known | Packets were missing, and no log says if MTL or the network lost them |
| time | The search took 45 minutes |
| another text | A session did not start, and why |

It is one measurement. To [change the goal](#change-a-goal), run the load five times.
A run with other settings than the goals does not measure it.

## Read the report

The report is `performance_report.html` in the artifact `perf-test-report-*` of the run.

| Result | Meaning |
| --- | --- |
| carried | The case carried its goal. When it needed more than one run, the page of the run has a warning with the reason |
| missed | MTL failed two runs. The case is red |
| not decided | The network, the sender or a host decided the runs. The case is red, but this does not blame MTL |
| not finished | The job stopped before the result |

"Loop" is the time that the busiest scheduler needed for one pass over its tasklets, next
to the value of the goal. It goes up when a session needs more CPU time, also while the case
still carries its goal. It fails nothing.

`performance_results.json` in the same artifact has the same results for other programs.
There, `achieved` of a case has the most sessions, and `above_goal` lists each load that the
test tried in flight, in the form of `runs`. The logs of both apps are in `ramp/` of the logs.
A run in both lists that got to its end has `metrics`, for the measured app in its steady
traffic. A value that was not measured has no key:

| Key | Value |
| --- | --- |
| `loop_ns` | The median time of one pass of the busiest scheduler |
| `cpu_busy` | The mean `cpu busy` of the sessions. For RX it is a score that can be more than 100 |
| `mem_mbps` | The memory traffic that the CPUs make for the app, in MB/s. It needs the [monitor group](ci_runner_setup.md) of the SUT |
| `fps_min` | The mean frame rate of the worst session |
| `tasklets` | The mean time in ns of one call of each tasklet, by its name. Only in the run that carried the goal |
| `schedulers` | A list with the `id`, the mean `loop_ns` and the count of `sessions` of each scheduler that has tasklets |

The times of the tasklets come from one more run of 80 s, after the case carried its goal. MTL
then reads the clock around each tasklet and each session (`--tasklet_time`), which makes each
pass longer. So nothing else of that run is in the results. When it does not carry the load, the
case only has no `tasklets`. A run with `num_sessions` has them only with
`sut_app_args=--tasklet_time`.

The file also has `schema`, `started_at` (UTC), and `hosts` with the CPU, the kernel, the
microcode, the BIOS, the NIC, its driver and its firmware of the `sut` and the `companion`.
[Compare two of these files](perf_compare.md#compare-results-that-exist) with no new run.

## When a case is red

1. Read the detail of each run in the report. For "not decided", repair the network or the
   host, and run the case again.
2. Run the last green commit again, only this case:

   ```bash
   gh workflow run performance.yml -f branch=<last green SHA> -f test_filter='<case>'
   ```

   - It is red too: the host or the network changed. Compare the configuration of the hosts
     in both reports.
   - It is green: MTL has a regression.
3. For a regression, [compare the two versions](perf_compare.md) with
   `baseline=<last green SHA>`. It shows which tasklet needs more time.

## Change a goal

Give the loads to run in `num_sessions`: each is `sessions/cores`, and one core when it has
no cores. This runs 28 sessions five times:

```bash
gh workflow run performance.yml -f test_filter='<case>' -f num_sessions='28 28 28 28 28'
```

A single-core case runs only the loads with one core. For a new host, or a case with no
goal, try some loads first, for example `36/1 36/2 36/3`.

A load above the line rate of one port uses the second port too, as in flight. A goal is the
largest load that passed five of five runs. Change `goals.yaml` in a commit
that has the link of the runs, with the median of their loop times. A run with another
`test_time` or with `sut_app_args` still runs the goals, but the report says that it judges
those settings and not MTL.
