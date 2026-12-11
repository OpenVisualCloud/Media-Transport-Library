# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation
"""Unit tests of the nightly report's HTML generator."""

import importlib.util
import json
import re
import tempfile
import unittest
from pathlib import Path

from report_generators.html_generator import (
    _calculate_statistics,
    _detail_section,
    _generate_gtest_table,
    _generate_regression_section,
    _generate_status_detail_sections,
    _generate_summary_cards,
)
from report_generators.parsers import gtest_support_matrix, parse_gtest_log


def _gtest(nic, *rows):
    """Parse one shard of results.jsonl rows (case, result, needs, profile)."""
    recs = [
        {
            "case": case,
            "profile": profile,
            "nic": nic,
            "host": "h",
            "result": result,
            "duration_ms": 1.0,
            "message": (
                f"x.cpp:1\nn/a: needs {needs or 'dma'}" if result == "n/a" else ""
            ),
            "marks": {"mtl_needs": needs},
        }
        for case, result, needs, profile in rows
    ]
    with tempfile.TemporaryDirectory() as td:
        p = Path(td) / f"nightly-gtest-report-{nic.lower()}.jsonl"
        p.write_text("".join(json.dumps(r) + "\n" for r in recs), encoding="utf-8")
        return parse_gtest_log(p)


class RegressionSectionTest(unittest.TestCase):
    def test_each_log_toggle_opens_its_own_log(self):
        entry = {
            "platform": "pytest",
            "nic": "e810",
            "category": "st20p",
            "test_name": "t",
            "baseline_result": "PASSED",
            "current_result": "FAILED",
            "log": "AssertionError: x",
        }
        html = _generate_regression_section(
            {"regressions": [entry], "now_failing": [entry], "fixes": [entry]}
        )
        ids = re.findall(r'id="(reglog-[^"]+)"', html)
        self.assertEqual(len(ids), 3)
        self.assertEqual(len(set(ids)), 3, ids)

    def test_html_escapes_angle_brackets_and_separates_profiles(self):
        data = {
            "nic": "E810",
            "category": "St20p",
            "test_cases": [
                {
                    "test_name": "st2110_20.<process>",
                    "profile": "p1",
                    "result": "FAILED",
                    "duration": "10 ms",
                    "log": "boom <tag>",
                },
                {
                    "test_name": "st2110_20.<process>",
                    "profile": "p2",
                    "result": "FAILED",
                    "duration": "20 ms",
                    "log": "boom 2",
                },
            ],
        }
        detail_html = _detail_section(data, "gtest-detail-0", 7)
        self.assertIn("[p1] st2110_20.&lt;process&gt;", detail_html)
        self.assertIn("[p2] st2110_20.&lt;process&gt;", detail_html)
        self.assertNotIn("<process>", detail_html)
        # Keep 3-column order (Test Name, Result, Duration) for lab-portal parsing.
        self.assertNotIn("<th>Profile</th>", detail_html)
        self.assertRegex(
            detail_html,
            r'<tr><td>\[p1\] st2110_20\.&lt;process&gt;.*?</td><td class="[^"]*">FAILED</td>',
        )
        ids = re.findall(r'id="(gtest-detail-0-log-[^"]+)"', detail_html)
        self.assertEqual(len(ids), 2)
        self.assertEqual(len(set(ids)), 2)

        status_html = _generate_status_detail_sections([data], "gtest")
        self.assertIn("[p1] st2110_20.&lt;process&gt;", status_html)
        self.assertNotIn("<process>", status_html)

    def test_parse_gtest_jsonl_preserves_full_log_and_profile(self):
        long_msg = "line\n" * 200
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "nightly-gtest-report-e810.jsonl"
            p.write_text(
                json.dumps(
                    {
                        "case": "St20p.digest_1080p_s1",
                        "profile": "st2110_20p",
                        "nic": "E810",
                        "host": "mtl-runner-1",
                        "result": "failed",
                        "duration_ms": 1234.0,
                        "message": long_msg,
                    }
                )
                + "\n",
                encoding="utf-8",
            )
            suites = parse_gtest_log(p)
        self.assertEqual(len(suites), 1)
        tc = suites[0]["test_cases"][0]
        self.assertEqual(tc["profile"], "st2110_20p")
        self.assertEqual(tc["result"], "FAILED")
        self.assertEqual(tc["log"], long_msg)


class NotApplicableTest(unittest.TestCase):
    def test_an_n_a_record_has_its_own_status_and_count(self):
        suites = _gtest(
            "E810",
            ("Cvt.dma_avx512", "n/a", "", "dma_cvt"),
            ("Cvt.dma_auto", "passed", "", "dma_cvt"),
        )
        s = suites[0]
        self.assertEqual(
            (s["passed"], s["failed"], s["skipped"], s["na"], s["total"]),
            (1, 0, 0, 1, 2),
        )
        tc = next(t for t in s["test_cases"] if t["test_name"] == "Cvt.dma_avx512")
        self.assertEqual(tc["result"], "N/A")
        self.assertIn("n/a: needs dma", tc["log"])

    def test_the_html_counts_show_n_a(self):
        suites = _gtest("E810", ("S.na", "n/a", "", "p"), ("S.ok", "passed", "", "p"))
        stats = _calculate_statistics([], suites)
        self.assertEqual(stats["gtest"]["na"], 1)
        self.assertEqual(stats["combined"]["na"], 1)
        self.assertEqual(stats["gtest"]["pass_rate"], 100)
        cards = _generate_summary_cards("GTest Summary", stats["gtest"], "gtest")
        self.assertRegex(cards, r'card-label">N/A</div><div class="card-value">1<')
        table = _generate_gtest_table(suites)
        self.assertIn("<th>N/A</th>", table)
        self.assertIn('class="result-na">N/A<', table)


class SupportMatrixTest(unittest.TestCase):
    def test_one_row_per_case_and_one_column_per_nic(self):
        data = _gtest(
            "E810",
            ("S.a", "passed", "", "p"),
            ("S.b", "failed", "", "p"),
            ("S.c", "skipped", "", "p"),
            ("N.pf", "n/a", "pf_pair,launch_time", "noctx_pf"),
            ("p.__process__", "failed", "", "p"),
            ("noctx_pf.*", "skipped", "", "noctx_pf"),
        ) + _gtest(
            "E830",
            ("S.a", "passed", "", "p"),
            ("S.b", "not_run", "", "p"),
            ("N.pf", "passed", "pf_pair,launch_time", "noctx_pf"),
            ("S.e", "flaky", "", "p"),
        )
        labels, rows = gtest_support_matrix(data)
        self.assertEqual(labels, ["E810", "E830"])
        got = {r["case"]: (r["needs"], r["cells"]) for r in rows}
        self.assertEqual(
            got,
            {
                "N.pf": ("pf_pair,launch_time", {"E810": "N/A", "E830": "PASS"}),
                "S.a": ("", {"E810": "PASS", "E830": "PASS"}),
                "S.b": ("", {"E810": "FAIL", "E830": "NOT RUN"}),
                "S.c": ("", {"E810": "SKIP"}),
                "S.e": ("", {"E830": "PASS"}),
            },
        )
        self.assertEqual([r["case"] for r in rows], sorted(got))

    def test_a_case_of_two_profiles_shows_its_worst_result(self):
        for results, want in (
            (("passed", "failed"), "FAIL"),
            (("skipped", "passed"), "PASS"),
            (("n/a", "skipped"), "SKIP"),
            (("passed", "not_run"), "NOT RUN"),
        ):
            with self.subTest(results=results):
                data = _gtest(
                    "E810", *[("S.a", r, "", f"p{i}") for i, r in enumerate(results)]
                )
                self.assertEqual(
                    gtest_support_matrix(data)[1][0]["cells"], {"E810": want}
                )

    def test_the_gtest_section_has_the_matrix(self):
        html = _generate_gtest_table(
            _gtest("E810", ("N.pf", "n/a", "pf_pair,launch_time", "noctx_pf"))
            + _gtest("E830", ("N.pf", "passed", "pf_pair,launch_time", "noctx_pf"))
        )
        self.assertIn("Support Matrix", html)
        self.assertIn("<th>Case</th><th>Needs</th><th>E810</th><th>E830</th>", html)
        self.assertIn("<td>N.pf</td><td>pf_pair,launch_time</td>", html)
        self.assertIn(
            '<td class="result-na">N/A</td><td class="result-passed">PASS</td>', html
        )


@unittest.skipUnless(importlib.util.find_spec("openpyxl"), "openpyxl is not installed")
class ExcelNotApplicableTest(unittest.TestCase):
    def test_the_excel_report_counts_n_a_and_has_the_matrix(self):
        from openpyxl import load_workbook
        from report_generators.excel_generator import generate_excel_report

        data = _gtest(
            "E810", ("N.pf", "n/a", "pf_pair", "noctx_pf"), ("S.a", "passed", "", "p")
        )
        with tempfile.TemporaryDirectory() as td:
            out = Path(td) / "r.xlsx"
            generate_excel_report([], data, out)
            wb = load_workbook(out)
        rows = [[c.value for c in r] for r in wb["GTest Results"].iter_rows()]
        head = next(r for r in rows if r[:2] == ["NIC", "Test Category"])
        self.assertIn("N/A", head)
        summary = [[c.value for c in r] for r in wb["Summary"].iter_rows()]
        self.assertIn(["Total N/A:", 1], [r[:2] for r in summary])
        matrix = [[c.value for c in r] for r in wb["Support Matrix"].iter_rows()]
        self.assertEqual(matrix[0], ["Case", "Needs", "E810"])
        self.assertIn(["N.pf", "pf_pair", "N/A"], matrix)


if __name__ == "__main__":
    unittest.main()
