# Performance goals

Each performance case has a goal: the sessions that MTL must carry on a count of cores.
The goals are in `tests/acceptance/tests/dual/performance/goals.yaml`, and they are for the
performance rig: a goal has no meaning on another host.

A case runs the load of its goal one time. When MTL fails the run, it runs one more time.
A second failure makes the case and the job red. Some runs say nothing about MTL: packets
were lost between the hosts, the sender did not keep its rate, or a host had no free
hugepages. Such a run is repeated, with at most three runs in all.

After a case carried its goal, it tries one session more, and then one more, at most two
steps. It stops at the first step that does not pass, and at 36 sessions of 1080p59, which
fill the link. These runs never make a case red. The report then says, for example, "carried
28 too": one pass is a hint, so check it with five runs before you
[change the goal](#change-a-goal). A run with other settings than the goals takes no step.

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
There, `above_goal` of a case lists the steps above the goal, in the form of `runs`.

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

A goal is the largest load that passed five of five runs. Change `goals.yaml` in a commit
that has the link of the runs, with the median of their loop times. A run with another
`test_time` or with `sut_app_args` still runs the goals, but the report says that it judges
those settings and not MTL.
