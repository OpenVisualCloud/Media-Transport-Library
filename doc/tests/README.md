# Tests

MTL has four tiers of tests. This folder describes each tier. To run the tests,
see the quick starts in [doc/development](../development/).

| Tier | Where | Runner | Needs | Design | Run |
| --- | --- | --- | --- | --- | --- |
| Unit | `tests/unit/`, `ecosystem/ffmpeg_plugin/tests/` | `UnitTest`, `FfmpegPluginUnitTest` | no NIC, no root | [unit.md](unit.md) | [unit_quickstart.md](../development/unit_quickstart.md) |
| Integration | `tests/integration_tests/` | `KahawaiTest` | NIC ports, hugepages, [permissions](../development/ci_runner_setup.md#the-account-that-runs-the-tests) | [integration.md](integration.md) | [integration_quickstart.md](../development/integration_quickstart.md) |
| Acceptance | `tests/acceptance/` | pytest | one or two hosts, the same permissions, the sample apps and plugins | [acceptance.md](acceptance.md) | [acceptance_quickstart.md](../development/acceptance_quickstart.md) |
| Fuzz | `tests/fuzz/` | libFuzzer targets | a fuzz build | [fuzz.md](fuzz.md) | [fuzz_quickstart.md](../development/fuzz_quickstart.md) |

The [test plan](test_plan.md) lists the features of MTL and the test filters of
each feature.

## Which tier for a new test

| The test checks | Tier |
| --- | --- |
| Library code with no NIC: a conversion, a parser, a pacing calculation, a state machine | Unit |
| The public API on real ports: a session, its stats, its errors, a pacing way, an init option | Integration. Use a `NoCtxTest` case when the case needs its own `mtl_init()` parameters or a NIC timestamp oracle. |
| An application end to end: RxTxApp, FFmpeg, GStreamer, media integrity, compliance, performance | Acceptance |
| A parser against bad input | Fuzz |

## CI

| Job | Workflow | Runs on | Runs |
| --- | --- | --- | --- |
| `unit-tests` | PR, nightly | build runner | the unit suite and the FFmpeg plugin unit tests |
| `unit-tests-simd` | nightly | self-hosted Xeon | the unit suite, the loopback tests of the session API, and a check of the AVX-512 VBMI2 `Cvt` kernels |
| `fuzz-tests` | PR (60 s), nightly (600 s) | build runner | each fuzz target |
| `run-gtest-tests` | PR | `e810`, `e830`, `e835` | `gtest.sh <card> vf --pr` |
| `run-noctx-rl` | PR, for a change of the RL pacing paths | `e810` | the 2 RL wire cases |
| `run-gtest` | nightly | `e810`, `e830`, `e835` | `gtest.sh <card> vf`, and a second job on e830 with `gtest.sh e830 pf` |
| `run-smoke-tests` | PR | each NIC | the pytest smoke set |
| `run-pytest` | nightly | each NIC and suite directory | the acceptance suite |
| `run-performance` | nightly, and `performance.yml` by hand | the performance rig | the performance cases against their goals, with a report of their own |
| `combined-report` | nightly | GitHub-hosted VM | one HTML report of the gtest, pytest and unit results |

A build runner is the label in the repository variable `BUILD_RUNNER`, or a
GitHub-hosted `ubuntu-22.04` VM when the variable is not set. The three build
jobs of `base_build.yml` use it too. GitHub gives no variable to a pull request
from a fork, so its jobs use the GitHub-hosted VM. When the build runners are
down, delete the variable, then cancel and run again the jobs that wait.

The PR workflow is `.github/workflows/cicd-pr-check.yml`. The nightly workflow is
`.github/workflows/nightly.yml`.

The `branch` input of `nightly.yml`, `custom-pytest.yml` and `performance.yml` selects the version to
build and test: a branch, a tag or a full 40-character SHA. The workflows and the test scripts stay
those of the branch that starts the run. The build job accepts only a version whose library reads
`MTL_LCORE_ARGUMENT`. An older one needs root: rebase it on `main`. The `baseline` input of `performance.yml`
can be older. Only a run of `main` saves the build caches.

## The nightly report

`combined-report` writes `combined_nightly_report.html` with
`.github/scripts/combine_all_reports.py`. The report has these parts:

- A summary of all tiers.
- One section for each tier: pytest, gtest and unit.
- A support matrix: one row for each gtest case, one column for each card tag.
- The regressions and fixes against the last nightly of `main`.

The report reads the pytest HTML reports, the GoogleTest JSON files of each card
tag, and the unit JSON files. A missing card tag or a missing unit result is a
FAILED row, so a gap does not look like a pass.

## Test tools

`tests/tools/` holds the tools that the tests use. To use a tool, see
[test_tools.md](../development/test_tools.md).

| Tool | Purpose |
| --- | --- |
| `RxTxApp/` | The sample application of the acceptance tests, and its loop test scripts. |
| `latency_measurement/` | Measures the end-to-end latency with FFmpeg and OCR. |
| `gstreamer_tools/` | GStreamer elements for the acceptance tests: an ancillary data generator and a time inserter. |
| `perf_debug_mcp/` | A performance debugging MCP server. See [its README](../../tests/tools/perf_debug_mcp/README.md). |
