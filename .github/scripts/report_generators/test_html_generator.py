# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation
"""Unit tests of the nightly report's HTML generator."""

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


def write_gtest_json(path, rows):
    """Write one GoogleTest JSON file of KahawaiTest: rows of (case, result, message, props)."""
    suites = {}
    for case, result, message, props in rows:
        suite, name = case.split(".", 1)
        skipped = result in ("skipped", "n/a")
        tc = {"name": name, "classname": suite, "status": "RUN", "time": "0.001s"}
        tc["result"] = "SKIPPED" if skipped else "COMPLETED"
        tc.update(props)
        if result == "failed":
            tc["failures"] = [{"failure": message, "type": ""}]
        if skipped:
            tc["mtl_skip"] = message
        suites.setdefault(suite, []).append(tc)
    path.parent.mkdir(parents=True, exist_ok=True)
    doc = {"testsuites": [{"name": s, "testsuite": t} for s, t in suites.items()]}
    path.write_text(json.dumps(doc), encoding="utf-8")


def _gtest(nic, *rows):
    """Parse the artifact of one NIC: rows of (case, result, needs, setup)."""
    with tempfile.TemporaryDirectory() as td:
        art = Path(td) / f"nightly-gtest-report-{nic.lower()}"
        for i, (case, result, needs, setup) in enumerate(rows):
            msg = f"n/a: needs {needs or 'dma'}: x" if result == "n/a" else ""
            write_gtest_json(
                art / f"gtest.{i + 1}.{setup}.json",
                [(case, result, msg, {"mtl_needs": needs})],
            )
        (art / "gtest.log").write_text(
            "Runner: Linux h 6.8.0 x86_64\n", encoding="utf-8"
        )
        return parse_gtest_log(art)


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
        # Keep 3-column order (Test Name, Result, Duration): tools parse these rows.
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

    def test_parse_gtest_json_preserves_full_log_and_setup(self):
        long_msg = "line\n" * 200
        with tempfile.TemporaryDirectory() as td:
            art = Path(td) / "nightly-gtest-report-e810"
            rows = [("St20p.digest_1080p_s1", "failed", long_msg, {})]
            write_gtest_json(art / "gtest.1.vf_pair.json", rows)
            (art / "gtest.log").write_text(
                "Runner: Linux mtl-runner-1 6.8.0 x86_64\n", encoding="utf-8"
            )
            suites = parse_gtest_log(art)
        self.assertEqual(len(suites), 1)
        self.assertEqual(suites[0]["runner"], "mtl-runner-1")
        tc = suites[0]["test_cases"][0]
        self.assertEqual(tc["profile"], "vf_pair")
        self.assertEqual(tc["result"], "FAILED")
        self.assertEqual(tc["log"], long_msg)

    def test_a_case_that_skips_with_n_a_is_n_a(self):
        with tempfile.TemporaryDirectory() as td:
            art = Path(td) / "nightly-gtest-report-e810"
            rows = [
                ("NoCtxTest.a", "n/a", "n/a: needs hdr_split: x", {}),
                ("NoCtxTest.b", "skipped", "no peer", {}),
            ]
            write_gtest_json(art / "gtest.4.cross_pf_quad.json", rows)
            suites = parse_gtest_log(art)
        got = {tc["test_name"]: tc["result"] for tc in suites[0]["test_cases"]}
        self.assertEqual(got, {"NoCtxTest.a": "N/A", "NoCtxTest.b": "SKIPPED"})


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
            ("S.b", "failed", "", "p"),
            ("N.pf", "passed", "pf_pair,launch_time", "noctx_pf"),
            ("S.e", "passed", "", "p"),
        )
        labels, rows = gtest_support_matrix(data)
        self.assertEqual(labels, ["E810", "E830"])
        got = {r["case"]: (r["needs"], r["cells"]) for r in rows}
        self.assertEqual(
            got,
            {
                "N.pf": ("pf_pair,launch_time", {"E810": "N/A", "E830": "PASS"}),
                "S.a": ("", {"E810": "PASS", "E830": "PASS"}),
                "S.b": ("", {"E810": "FAIL", "E830": "FAIL"}),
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


if __name__ == "__main__":
    unittest.main()


class UnitSectionTest(unittest.TestCase):
    """The unit suite of the nightly: one section of its own, in the overall counts."""

    def _unit_dir(self, td):
        unit = Path(td) / "unit-reports"
        # UnitTest runs in shards.
        write_gtest_json(unit / "gtest.0.UnitTest.json", [("Cvt.ok", "passed", "", {})])
        write_gtest_json(
            unit / "gtest.1.UnitTest.json", [("Cvt.bad", "failed", "x.cpp:9 no", {})]
        )
        write_gtest_json(
            unit / "FfmpegPluginUnitTest.json", [("Plugin.ok", "passed", "", {})]
        )
        return unit

    def test_the_report_has_a_unit_section_and_counts_it(self):
        from report_generators.html_generator import generate_html_report
        from report_generators.parsers import parse_unit_dir

        with tempfile.TemporaryDirectory() as td:
            unit = parse_unit_dir(self._unit_dir(td))
            out = Path(td) / "r.html"
            gtest = _gtest("E810", ("S.a", "passed", "", "vf_pair"))
            generate_html_report([], gtest, out, unit_data=unit)
            html = out.read_text(encoding="utf-8")
        self.assertEqual({s["category"] for s in unit}, {"Cvt", "Plugin"})
        self.assertEqual(
            {tc["profile"] for s in unit for tc in s["test_cases"]},
            {"UnitTest", "FfmpegPluginUnitTest"},
        )
        self.assertIn("<h2>Unit Test Results", html)
        self.assertIn("Cvt.bad", html)
        # The overall summary counts 4 cases: 1 gtest and 3 unit.
        self.assertEqual(_calculate_statistics([], gtest, unit)["combined"]["total"], 4)


class KnownBugTest(unittest.TestCase):
    """MTL_KNOWN_BUG: a failure is XFAILED, a pass is XPASSED, with the bug in the log."""

    def test_a_known_bug_is_xfailed_or_xpassed(self):
        bug = {"mtl_bug": "SDBQ-1: the RL shaper stays"}
        with tempfile.TemporaryDirectory() as td:
            art = Path(td) / "nightly-gtest-report-e830"
            rows = [
                ("S.bug_fails", "failed", "x.cpp:1 late", bug),
                ("S.bug_passes", "passed", "", bug),
                ("S.plain", "failed", "x.cpp:2", {}),
            ]
            write_gtest_json(art / "gtest.1.vf_pair.json", rows)
            suite = parse_gtest_log(art)[0]
        got = {tc["test_name"]: tc["result"] for tc in suite["test_cases"]}
        self.assertEqual(
            got,
            {"S.bug_fails": "XFAILED", "S.bug_passes": "XPASSED", "S.plain": "FAILED"},
        )
        self.assertEqual(
            (suite["xfailed"], suite["xpassed"], suite["failed"]), (1, 1, 1)
        )
        log = {tc["test_name"]: tc["log"] for tc in suite["test_cases"]}
        self.assertIn("SDBQ-1", log["S.bug_fails"])
        self.assertIn("SDBQ-1", log["S.bug_passes"])
