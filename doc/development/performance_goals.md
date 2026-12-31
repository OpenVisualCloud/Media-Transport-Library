# Performance goals

Each performance case has a goal: the sessions that MTL must carry on a count of cores.
The goals are in `tests/acceptance/tests/dual/performance/goals.yaml`, and they are for the
performance rig: a goal has no meaning on another host.

A case runs the load of its goal one time. When MTL fails the run, it runs one more time.
A second failure makes the case and the job red. Some runs say nothing about MTL: packets
were lost between the hosts, the sender did not keep its rate, or a host had no free
hugepages. Such a run is repeated, with at most three runs in all.

## ST 2110-21 compliance

After a case without redundancy carried its goal, EBU LIST judges each stream that the TX sends.
In a TX case that TX is the measured app: when a stream is not narrow, the test measures one more
time. When that run does not find each stream narrow, the case and the job are red. In an RX case
the verdict is only in the report, because the other host sends. When the first capture fails,
there is no verdict, and the case is not red. A load that uses both ports is judged with the 36 sessions of the first one.

## The most sessions

After a case carried its goal, it measures how much more MTL carries. This part never makes a
case red.

1. The sender and the receiver start one time, with the sessions of the goal. The other
   sessions are in their configuration as `standby_replicas`, and do not run.
2. The test sends `SIGUSR1` to both apps. Each signal starts one more session, and the
   sessions before it keep running. The test adds one at a time.
3. It lets two statistics dumps pass, and judges the next three (30 s). When they do not pass,
   it judges three more. When the network lost packets, or packets were missing and MTL logged no
   drop, it first starts both apps again with the same load.
4. The first load that does not pass ends the search. The result is the load before it.

A port takes sessions up to 100 Gb/s, the limit of a switch port, also when the link of the
card is faster. That is 36 sessions of 1080p59, and the next session goes to the second port. The
ports of one card share its limit, 100 Gb/s for an E810 and 200 Gb/s for an E830 or E835. The test
reads the speed of each link, and stops when all ports are full. A redundant session needs both
ports, so a redundant case ends at 36 on an E830, and at 18 when both ports are of one E810.

A single-core case stays on its core, and one scheduler takes 60 sessions at most. In a multi-core
case each core takes as many sessions as at the goal, and the sessions above the goal get more
cores.

"Most sessions" in the report has the sessions, the rate of each port, and the limit:

| Limit | Meaning |
| --- | --- |
| MTL | MTL did not keep the rate of one session more |
| MTL, at the goal in flight | The goal passed, but its sessions did not when the test measured them again |
| line rate | The ports are full. MTL can carry more |
| sender, receiver, host | The other app or a host stopped it, so MTL can carry more |
| network | More than 2 % of the packets sent did not come to the NIC of the receiver |
| not known | Packets were missing, and no log says if MTL or the network lost them |
| time | The search took 45 minutes |
| another text | A session did not start, and why |

When each run is above the goal on the same cores, [raise the goal](#change-a-goal).
A run with other settings than the goals does not measure it.

## Read the report

The report is `performance_report.html` in the artifact `perf-test-report-*` of the run.

| Result | Meaning |
| --- | --- |
| carried | The case carried its goal. When it needed more than one run, the page of the run has a warning with the reason |
| missed | MTL failed two runs. The case is red |
| carried, and the case is red | EBU LIST found a stream of the TX that is not narrow |
| not decided | The network, the sender or a host decided the runs. The case is red, but this does not blame MTL |
| not finished | The job stopped before the result |

"Loop" is the time that the busiest scheduler needed for one pass over its tasklets, next
to the value of the goal. It goes up when a session needs more CPU time, also while the case
still carries its goal. It fails nothing.

`performance_results.json` in the same artifact has the same results for other programs.
There, `achieved` of a case has the most sessions, and `above_goal` lists each load that the
test tried in flight, in the form of `runs`. The logs of both apps are in `ramp/` of the logs.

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
no cores. This runs 28 and then 29 sessions:

```bash
gh workflow run performance.yml -f test_filter='<case>' -f num_sessions='28 29'
```

A single-core case runs only the loads with one core. For a new host, or a case with no
goal, try some loads first, for example `36/1 36/2 36/3`.

The most sessions in flight are not a goal: they were added one at a time, and a goal starts
all its sessions at once. Near the limit, a core that falls behind at the start does not
recover, and no session gets its frame rate. So take a load some sessions below the most, and
run it 5 times, for example `45 45 45 45 45`.

A load above the limit of one port uses the second port too, as in flight. A goal is a
load that MTL carries in each run: when a load passes in one run and fails in another, take a
smaller one. Change `goals.yaml` in a commit that has the link of the run, with its loop
time. A run with another `test_time` or with `sut_app_args` still runs the goals, but the
report says that it judges those settings and not MTL.
