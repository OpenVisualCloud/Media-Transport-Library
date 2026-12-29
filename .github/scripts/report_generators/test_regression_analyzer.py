# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation
"""Unit tests of the nightly report's regression analyzer."""

import sys
import unittest

from report_generators.regression_analyzer import analyze_regressions

_KEYS = (
    "regressions",
    "fixes",
    "new_failures",
    "now_failing",
    "changed_failures",
    "lost_coverage",
)


def _run(*cases):
    """The pytest data of one report holding (test_name, result, log) cases."""
    return [
        {
            "test_cases": [
                {
                    "platform": "pytest",
                    "nic": "e810",
                    "category": "st20p",
                    "test_name": name,
                    "result": result,
                    "log": log,
                }
                for name, result, log in cases
            ]
        }
    ]


def _names(current, baseline, key):
    report = analyze_regressions(current, [], baseline, [])
    return [entry["test_name"] for entry in report[key]]


class AnalyzeRegressionsTest(unittest.TestCase):
    def test_a_skipped_test_that_starts_failing_is_reported(self):
        # 2026-10-19: missing media arrived, and 80 cases that had skipped failed
        current = _run(("t", "FAILED", "AssertionError: FAILURE: x"))
        baseline = _run(("t", "SKIPPED", "Skipped: Media file not present"))
        self.assertEqual(_names(current, baseline, "now_failing"), ["t"])
        self.assertEqual(_names(current, baseline, "regressions"), [])

    def test_a_skipped_test_that_errors_is_reported(self):
        current = _run(("t", "ERROR", "Failed: Media file not present on host"))
        baseline = _run(("t", "SKIPPED", "Skipped: Media file not present"))
        self.assertEqual(_names(current, baseline, "now_failing"), ["t"])

    def test_the_first_assertion_line_is_the_failure_reason(self):
        for first in ("AssertionError: ", "Failed: ", "E   AssertionError: "):
            current = _run(("t", "FAILED", f"log\n{first}wide\nE   AssertionError: x"))
            baseline = _run(("t", "FAILED", f"log\n{first}late\nE   AssertionError: x"))
            self.assertEqual(
                _names(current, baseline, "changed_failures"), ["t"], first
            )

    def test_a_failure_for_another_reason_is_reported(self):
        current = _run(
            ("t", "FAILED", "log\nAssertionError: FAILURE: LIST non-compliance")
        )
        baseline = _run(("t", "FAILED", "log\nAssertionError: FAILURE: only 'wide'"))
        self.assertEqual(_names(current, baseline, "changed_failures"), ["t"])

    def test_numbers_and_ids_do_not_change_a_failure_reason(self):
        current = _run(
            ("t", "FAILED", "AssertionError: 3 streams, 815f825a46d3 0x716f")
        )
        baseline = _run(
            ("t", "FAILED", "AssertionError: 2 streams, 6a9fb101bcc5 0x7fe3")
        )
        self.assertEqual(_names(current, baseline, "changed_failures"), [])

    def test_a_test_that_stops_running_is_reported(self):
        for result in ("PASSED", "FAILED"):
            current = _run(("t", "SKIPPED", "Skipped: x"))
            baseline = _run(("t", result, ""))
            self.assertEqual(_names(current, baseline, "lost_coverage"), ["t"], result)

    def test_unchanged_results_report_nothing(self):
        cases = (
            ("p", "PASSED", ""),
            ("s", "SKIPPED", "Skipped: x"),
            ("f", "FAILED", "AssertionError: x"),
        )
        for key in _KEYS:
            self.assertEqual(_names(_run(*cases), _run(*cases), key), [], key)

    def test_gtest_regressions_are_scoped_by_profile(self):
        def _gtest(cases):
            return [
                {
                    "test_cases": [
                        {
                            "platform": "gtest",
                            "nic": "E810",
                            "category": "St20p",
                            "profile": prof,
                            "test_name": "St20p.digest_1080p_s1",
                            "result": res,
                            "log": log,
                        }
                        for prof, res, log in cases
                    ]
                }
            ]

        base = _gtest(
            [("st20p_tsc_pacing", "PASSED", ""), ("st20p_auto_pacing_pa", "PASSED", "")]
        )
        cur = _gtest(
            [
                ("st20p_tsc_pacing", "PASSED", ""),
                ("st20p_auto_pacing_pa", "FAILED", "timeout"),
            ]
        )
        rep = analyze_regressions([], cur, [], base)
        self.assertEqual(
            [e["test_name"] for e in rep["regressions"]],
            ["[st20p_auto_pacing_pa] St20p.digest_1080p_s1"],
        )

    def test_profiled_gtest_matches_legacy_unprofiled_baseline(self):
        base = [
            {
                "test_cases": [
                    {
                        "platform": "gtest",
                        "nic": "E810",
                        "category": "St20p",
                        "test_name": "St20p.digest_1080p_s1",
                        "result": "PASSED",
                        "log": "",
                    }
                ]
            }
        ]
        cur = [
            {
                "test_cases": [
                    {
                        "platform": "gtest",
                        "nic": "E810",
                        "category": "St20p",
                        "profile": "st2110_20p",
                        "test_name": "St20p.digest_1080p_s1",
                        "result": "FAILED",
                        "log": "AssertionError: drop",
                    }
                ]
            }
        ]
        rep = analyze_regressions([], cur, [], base)
        self.assertEqual(
            [e["test_name"] for e in rep["regressions"]],
            ["[st2110_20p] St20p.digest_1080p_s1"],
        )
        self.assertEqual(rep["coverage"]["common"], 1)

    def test_legacy_unprofiled_baseline_coverage_does_not_underflow(self):
        base = [
            {
                "test_cases": [
                    {
                        "platform": "gtest",
                        "nic": "E810",
                        "category": "St20p",
                        "test_name": "St20p.digest_1080p_s1",
                        "result": "PASSED",
                        "log": "",
                    }
                ]
            }
        ]
        cur = [
            {
                "test_cases": [
                    {
                        "platform": "gtest",
                        "nic": "E810",
                        "category": "St20p",
                        "profile": "st2110_20p",
                        "test_name": "St20p.digest_1080p_s1",
                        "result": "PASSED",
                        "log": "",
                    },
                    {
                        "platform": "gtest",
                        "nic": "E810",
                        "category": "St20p",
                        "profile": "st20p_kernel_loopback",
                        "test_name": "St20p.digest_1080p_s1",
                        "result": "PASSED",
                        "log": "",
                    },
                ]
            }
        ]
        rep = analyze_regressions([], cur, [], base)
        cov = rep["coverage"]
        self.assertEqual(cov["baseline_total"], 1)
        self.assertEqual(cov["current_total"], 2)
        self.assertEqual(cov["common"], 2)
        self.assertEqual(cov["only_in_current"], 0)
        self.assertEqual(cov["only_in_baseline"], 0)

    def test_n_a_is_never_a_regression_or_lost_coverage(self):
        current = _run(("t", "N/A", "n/a: needs dma: none"))
        for base in ("PASSED", "FAILED", "SKIPPED"):
            with self.subTest(base=base):
                for key in _KEYS:
                    self.assertEqual(_names(current, _run(("t", base, "")), key), [])

    def test_a_vanished_n_a_test_is_no_lost_coverage(self):
        rep = analyze_regressions([], [], _run(("t", "N/A", "")), [])
        self.assertEqual(rep["lost_coverage"], [])

    def test_an_n_a_test_that_starts_failing_is_reported(self):
        current = _run(("t", "FAILED", "AssertionError: x"))
        self.assertEqual(_names(current, _run(("t", "N/A", "")), "now_failing"), ["t"])

    def test_missing_baseline_test_fails_closed_as_lost_coverage(self):
        # Baseline PASSED against empty current run (e.g. crashed/missing shard)
        base = _run(("t_pass", "PASSED", ""), ("t_skip", "SKIPPED", ""))
        rep = analyze_regressions([], [], base, [])
        self.assertEqual(
            [e["test_name"] for e in rep["lost_coverage"]],
            ["t_pass"],
        )
        self.assertEqual(rep["lost_coverage"][0]["current_result"], "MISSING")
        self.assertEqual(rep["coverage"]["only_in_baseline"], 2)

    def test_the_vf_and_the_pf_leg_of_a_card_are_one_nic(self):
        import importlib.util
        import tempfile
        from pathlib import Path

        from report_generators.test_html_generator import write_gtest_json

        mod_path = Path(__file__).resolve().parents[1] / "combine_all_reports.py"
        spec = importlib.util.spec_from_file_location("combine_all_reports", mod_path)
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)

        # e830_pf: the name of the PF leg in the older runs, which are the baseline.
        for pf_leg in ("e830-pf", "e830_pf"):
            with self.subTest(pf_leg=pf_leg), tempfile.TemporaryDirectory() as td:
                for leg, host, case in (
                    ("e830-vf", "host-a", "NoCtxTest.vf_case"),
                    (pf_leg, "host-b", "NoCtxTest.pf_case"),
                ):
                    art = Path(td) / f"nightly-gtest-report-{leg}"
                    rows = [(case, "passed", "", {})]
                    write_gtest_json(art / "gtest.1.setup.json", rows)
                    (art / "gtest.log").write_text(f"Runner: Linux {host} 6.8\n")
                suites, errs = mod.collect_gtest_reports(td, ["e830-vf", pf_leg])
                self.assertEqual(errs, [])
                self.assertEqual(
                    [
                        (s["nic"], s["passed"], set(s["runner"].split(", ")))
                        for s in suites
                    ],
                    [("E830", 2, {"host-a", "host-b"})],
                )

    def test_combine_all_reports_fails_closed_on_missing_or_empty_shard(self):
        import importlib.util
        import tempfile
        from pathlib import Path

        mod_path = Path(__file__).resolve().parents[1] / "combine_all_reports.py"
        spec = importlib.util.spec_from_file_location("combine_all_reports", mod_path)
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)

        with tempfile.TemporaryDirectory() as td:
            gdir = Path(td)
            # e810 has a result; e830 has none; e835 is missing
            from report_generators.test_html_generator import write_gtest_json

            rows = [("St20p.a", "passed", "", {})]
            write_gtest_json(
                gdir / "nightly-gtest-report-e810" / "gtest.1.vf_pair.json", rows
            )
            (gdir / "nightly-gtest-report-e830").mkdir()
            merged, errs = mod.collect_gtest_reports(
                gdir, expected_shards=["e810", "e830", "e835"]
            )
            self.assertEqual(len(errs), 3)  # empty e830 + 2 expected NICs without data
            shard_rows = [r for r in merged if r["category"] == "Shard"]
            self.assertEqual(
                {r["nic"]: r["failed"] for r in shard_rows}, {"E830": 2, "E835": 1}
            )

    def test_a_unit_run_with_no_result_fails_closed(self):
        import importlib.util
        import tempfile
        from pathlib import Path

        mod_path = Path(__file__).resolve().parents[1] / "combine_all_reports.py"
        spec = importlib.util.spec_from_file_location("combine_all_reports", mod_path)
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        with tempfile.TemporaryDirectory() as td:
            data, errs = mod.collect_unit_reports(Path(td) / "unit-reports")
        self.assertEqual(len(errs), 1)
        self.assertEqual([(s["nic"], s["failed"]) for s in data], [("UNIT", 1)])

    @unittest.skipIf(sys.platform == "win32", "The shell test uses a POSIX stub")
    def test_combine_all_uploads_the_reports_of_a_failed_combine(self):
        import os
        import shutil
        import subprocess  # nosec B404 # Fixed test command, no shell interpolation
        import tempfile
        from pathlib import Path

        script = Path(__file__).resolve().parents[1] / "ci" / "report" / "reports.sh"
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            copy = root / ".github" / "scripts" / "ci" / "report" / "reports.sh"
            copy.parent.mkdir(parents=True)
            shutil.copy(script, copy)
            fake = root / "bin" / "python3"
            fake.parent.mkdir()
            fake.write_text(
                "#!/bin/sh\ntouch combined_nightly_report.html\nexit 1\n",
                encoding="utf-8",
            )
            fake.chmod(0o755)
            out = root / "github_output"
            out.write_text("", encoding="utf-8")
            env = dict(os.environ, PATH=f"{fake.parent}:{os.environ['PATH']}")
            env["GITHUB_OUTPUT"] = str(out)
            for kind in ("PYTEST", "GTEST"):
                for field in ("RUN_ID", "RUN_DATE", "RUN_NUMBER", "BRANCH", "RUN_URL"):
                    env[f"{kind}_{field}"] = "1"
            rc = subprocess.run(
                ["bash", str(copy), "combine-all"], env=env, capture_output=True
            ).returncode
            self.assertEqual(rc, 1)
            self.assertIn("reports_generated=true", out.read_text(encoding="utf-8"))


if __name__ == "__main__":
    unittest.main()
