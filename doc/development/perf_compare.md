# Compare the performance of two versions

To find out if a branch is faster or slower than `main`, start the workflow
`performance.yml` with the input `baseline`:

```bash
gh workflow run performance.yml -f branch=<your branch> -f baseline=main
```

`baseline` is a branch, a tag or a SHA. The result is a table for each case in the
summary of the run. The artifact `perf-test-report-*` holds the same as an HTML page,
`performance_report.html`, with the values of each round and the configuration of both
hosts.

## What the run does

1. The SUT builds the baseline (A) and the branch (B), one after the other, with the
   same tools and options (`task ci:build-baseline`). The other host keeps the build of
   the job for the whole run, so only the SUT changes. Both versions get the CPUs of
   `MTL_LCORE_ARGUMENT` with `--lcores`, because an older version does not read it.
   The other threads of the application run on the CPUs of the node that are not
   isolated.
2. Each case of `goals.yaml` runs, also the multi-core and the redundant ones. In place of
   its goal, each case has a fixed load: 90 % of the sessions of the goal, on the cores of
   the goal, or the first load of `num_sessions`. Use a load that both versions carry.
   All 12 cases take about 9 hours. `test_filter` selects some of them, for example
   `test_rx and single_core and 1080p and 59fps`.
   Keep `test_time` at 80 s or more: a shorter run has too few statistics to judge.
3. A runs one time first, and this run does not count: without DMA, the first RX run of
   a case can be about 10 % faster than all later ones. The cause is not known.
   Then four rounds run each version one time: A B, B A, A B, B A. So a slow drift of the
   host has the same effect on both.
   A run that the network, the sender or a host decided starts again, at most three
   times in all.
4. EBU LIST judges the ST 2110-21 compliance of the streams that each version sends, one
   time for each version, in the `test_tx` case only. In `test_rx` the other host sends,
   and its build does not change. The input `compliance` turns this off.
5. Each version runs one more time, and gets more and more sessions until it does not carry
   them ([the most sessions](performance_goals.md#the-most-sessions)). A version whose
   RxTxApp does not know `standby_replicas` has no result here.

On two hosts that you prepared yourself, give pytest the directories of two builds, each
with a `dpdk` and an `mtl` install tree that was built at `.local_install`:

```bash
pytest tests/dual/performance -k "1080p and 59fps" \
  --compare_builds=/path/a,/path/b --compare_names=main,branch --compare_rounds=4
```

## Read the result

| Metric | Source |
| --- | --- |
| Rounds that carried the load | The count of rounds in which the build kept each session at its rate |
| Scheduler loop | `avg loop` of each scheduler: the time of one pass over all its tasklets |
| Session CPU busy | `cpu busy` of the video sessions. For RX it is a score of MTL that can be more than 100, not a share of the CPU |
| Tasklet average | The time of one call of each tasklet (`--tasklet_time`) |
| CPU memory bandwidth | The memory traffic that the CPUs make for the measured app, from the resctrl counters of the kernel. The traffic of the NIC and of the DMA devices is not in it. Two values below 100 MB/s are the same |
| Frame rate, worst session | The lowest mean frame rate of a session |
| Most sessions in flight | The most sessions that the build carried. A difference of one session is "same". A larger one is measured again, and is "not clear" when the second pair does not agree. "Not judged" when MTL did not stop the build with fewer sessions, because it can carry more |

Each value is the mean over the steady part of a run. "Change" is the mean change from A
to B in a round, and "Noise" is its 95 % confidence interval. The result is "better" or
"worse" only when the change is more than 2 % and larger than the noise. Else it is "same"
when the noise is 2 % or less, and "not clear" when it is more: the run then cannot exclude
a change that matters, so do it again.
When only one round has a result, there is no noise, and the result is "not judged".

The rounds that carried the load are a count, with no noise. One round less in B is
"worse". When both builds lost the same count of rounds, the result is "not clear".
Then use a smaller load.

The compliance is "worse" when LIST finds each stream of A narrow, but not each stream of
B. When both have a stream that is not narrow, the result is "both fail", with the counts.
When LIST did not judge a stream, or the clock of the capture had a problem, the result is
"not judged". It is one capture of each stream, so do a second run to confirm.
A result never fails the case. Each "worse" result is a warning on the page of the run.

- A version that does not carry the load has no values for that run. The other rows then
  use only the rounds in which both versions carried it. The case fails when fewer than two
  such rounds are left and the count of rounds does not tell which version is better.
- With DMA, a version that moves a copy from the CPU to the DMA device has a lower CPU
  memory bandwidth, but moves the same data.
- With sub-NUMA clusters, a kernel can give a multiple of the real memory bandwidth. The
  change between A and B is still correct.
- Give the same version two times to see the noise of the hosts.
- The size of a structure can change a result with no change of the code that you
  measure. The schedulers are in one array of `struct mtl_main_impl`, and each
  `struct mt_sch_tasklet_impl` is in the DPDK heap. When only one scheduler changes,
  compare again with a baseline that has the same structure sizes.
