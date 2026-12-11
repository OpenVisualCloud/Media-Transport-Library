#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
"""Unit tests for gtest_runner.py orchestration and parsing helpers."""

from __future__ import annotations

import json
import os
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import gtest_runner as gr  # noqa: E402


class _FakeKahawai:
    """A KahawaiTest stand-in: lists cases, prints marks, and runs each process."""

    def __init__(
        self,
        td: Path,
        cases: dict,
        timed=(),
        fails=(),
        clock=None,
        marks=None,
        skips=None,
    ):
        self.cases, self.fails, self.clock = cases, set(fails), clock
        self.skips = skips or {}
        self.lock, self.active, self.runs = threading.Lock(), [], []
        self.binary = td / "KahawaiTest"
        rows = {c: ("feat", "integrity,fps", "") for c in timed}
        rows |= marks or {}
        marks = "".join(
            f"{c}\\tapi\\t{f}\\t{ch}\\tsum\\t{n}\\n" for c, (f, ch, n) in rows.items()
        )
        self.binary.write_text(
            f'#!/bin/sh\n[ "$1" = --list_marks ] && printf "{marks}"\nexit 0\n',
            encoding="utf-8",
        )
        self.binary.chmod(0o755)

    def list_cases(self, _binary, flt: str) -> list[str]:
        return list(self.cases.get(flt, flt.split(":")))

    def run_cmd(self, cmd, env, to_s, last_log, log_fh, io_lock, *_a):
        flt = next(a.split("=", 1)[1] for a in cmd if a.startswith("--gtest_filter="))
        xml = next(a.split("xml:", 1)[1] for a in cmd if "--gtest_output=xml:" in a)
        run = {
            "cmd": cmd,
            "env": env,
            "cases": self.list_cases(None, flt),
            "overlap": [],
        }
        with self.lock:
            for other in self.active:
                other["overlap"].append(run)
                run["overlap"].append(other)
            self.active.append(run)
            self.runs.append(run)
        if self.clock is None:
            time.sleep(0.05)
        else:
            self.clock[0] += 100.0
        with self.lock:
            self.active.remove(run)
        body = "".join(
            f'<testcase classname="{c.split(".")[0]}" name="{c.split(".", 1)[1]}" '
            f'status="run" result="completed" time="0.01">'
            + ('<failure message="boom"/>' if c in self.fails else "")
            + (f'<skipped message="{self.skips[c]}"/>' if c in self.skips else "")
            + "</testcase>"
            for c in run["cases"]
        )
        Path(xml).write_text(f"<testsuites>{body}</testsuites>", encoding="utf-8")
        return (1 if any(c in self.fails for c in run["cases"]) else 0), ""

    def main(self, args: list[str], ports: list[str], **patches) -> int:
        env = {"MTL_NIC_LABEL": patches["label"]} if "label" in patches else {}
        with (
            mock.patch.object(
                gr,
                "_setup_ports",
                side_effect=patches.pop("setup", None),
                return_value=(ports, [], [], "E810"),
            ),
            mock.patch.object(gr, "_run_cmd", side_effect=self.run_cmd),
            mock.patch.object(gr, "_list_cases", side_effect=self.list_cases),
            mock.patch.object(
                gr.caps, "detect", return_value=patches.get("detected", _host(()))
            ),
            mock.patch.dict(os.environ, env),
        ):
            return gr.main(["--binary", str(self.binary), "--retries", "1", *args])


def _host(tokens, nics=()) -> dict:
    return {"os": "Linux", "platform": "bare_metal", "nics": list(nics), "dma": []} | {
        "caps": sorted(tokens)
    }


_MODULE_PATCHES: list = []


def setUpModule() -> None:
    _MODULE_PATCHES[:] = [
        mock.patch.dict(os.environ),
        mock.patch.object(gr.caps, "detect", return_value=_host(())),
    ]
    for patch in _MODULE_PATCHES:
        patch.start()
    for k in ("MTL_NIC_LABEL", "GTEST_FEATURE", "MTL_TEST_LINK_MBPS", "BIND_PVFS"):
        os.environ.pop(k, None)


def tearDownModule() -> None:
    for patch in reversed(_MODULE_PATCHES):
        patch.stop()


def _records(out_dir: Path) -> list[dict]:
    text = (out_dir / "results.jsonl").read_text(encoding="utf-8")
    return [json.loads(ln) for ln in text.splitlines() if ln.strip()]


class TestGtestRunnerHelpers(unittest.TestCase):
    def test_slot_sip_preserves_slot_zero_and_validates_octets(self) -> None:
        self.assertEqual(gr._slot_sip("192.168.50.1", 0), "192.168.50.1")
        s1 = gr._slot_sip("192.168.50.1", 1)
        s2 = gr._slot_sip("192.168.50.1", 2)
        self.assertNotEqual(s1, "192.168.50.1")
        self.assertNotEqual(s1, s2)
        # Invalid octet (>255) falls back to valid private address
        fb = gr._slot_sip("192.168.999.1", 0)
        self.assertTrue(fb.startswith("192.168."))
        self.assertNotEqual(fb, "192.168.999.1")

    def test_parse_xml_handles_corrupt_and_notrun_and_disabled(self) -> None:
        ctx = {"profile": "p", "nic": "E810", "host": "h"}
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "bad.xml"
            p.write_text("<testsuites><testcase", encoding="utf-8")
            self.assertEqual(gr._parse_xml(p, ctx), [])

            p2 = Path(td) / "mixed.xml"
            p2.write_text(
                """<testsuites>
                <testsuite name="S">
                  <testcase classname="S" name="ok" status="run" result="completed" time="0.1"/>
                  <testcase classname="S" name="aborted" status="notrun" result="completed" time="0.0"/>
                  <testcase classname="S" name="DISABLED_skip" status="notrun" result="suppressed" time="0.0"/>
                  <testcase classname="S" name="bad" status="run" result="completed" time="0.2">
                    <failure message="boom"/>
                  </testcase>
                </testsuite>
                </testsuites>""",
                encoding="utf-8",
            )
            rows = {r["case"]: r["result"] for r in gr._parse_xml(p2, ctx)}
            self.assertEqual(rows["S.ok"], "passed")
            self.assertEqual(rows["S.aborted"], "not_run")
            self.assertEqual(rows["S.DISABLED_skip"], "skipped")
            self.assertEqual(rows["S.bad"], "failed")

    def test_list_cases_excludes_disabled(self) -> None:
        fake = mock.Mock(
            returncode=0,
            stdout=(
                "NoCtxTest.\n"
                "  active_one\n"
                "  DISABLED_broken\n"
                "DISABLED_Suite.\n"
                "  hidden\n"
            ),
        )
        with mock.patch.object(gr.subprocess, "run", return_value=fake):
            cases = gr._list_cases(Path("/bin/true"), "*")
        self.assertEqual(cases, ["NoCtxTest.active_one"])

    def test_negative_jobs_rejected(self) -> None:
        rc = gr.main(["--jobs", "-1", "--profile", "core_misc"])
        self.assertEqual(rc, 2)

    def test_setup_ports_rejects_short_explicit_ports(self) -> None:
        selected = [r for r in gr.RUNS if r[0] == "redundant_stats"]
        with self.assertRaises(gr.HostFault):
            gr._setup_ports("0000:4b:01.0,0000:4b:01.1", selected, [], [])

    def test_main_nonzero_rc_with_all_passed_xml_marks_failure(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            fake_bin = td_p / "KahawaiTest"
            fake_bin.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
            fake_bin.chmod(0o755)
            out_dir = td_p / "out"

            def fake_run_cmd(cmd, env, to_s, tmp, log_fh, io_lock, *_a):
                for arg in cmd:
                    if arg.startswith("--gtest_output=xml:"):
                        xml_p = Path(arg.split("xml:", 1)[1])
                        xml_p.write_text(
                            '<testsuites><testsuite name="S">'
                            '<testcase classname="S" name="t1" status="run" '
                            'result="completed" time="0.01"/>'
                            "</testsuite></testsuites>",
                            encoding="utf-8",
                        )
                return 139, "Segmentation fault"

            with (
                mock.patch.object(
                    gr,
                    "_setup_ports",
                    return_value=([], [], [], "E810"),
                ),
                mock.patch.object(gr, "_run_cmd", side_effect=fake_run_cmd),
            ):
                rc = gr.main(
                    [
                        "--binary",
                        str(fake_bin),
                        "--profile",
                        "st20p_kernel_loopback",
                        "--out-dir",
                        str(out_dir),
                        "--retries",
                        "1",
                        "--jobs",
                        "1",
                    ]
                )
            self.assertEqual(rc, 1)
            recs = [
                json.loads(ln)
                for ln in (out_dir / "results.jsonl")
                .read_text(encoding="utf-8")
                .splitlines()
                if ln.strip()
            ]
            self.assertTrue(
                any(
                    r["case"].endswith(".__process__") and r["result"] == "failed"
                    for r in recs
                )
            )
            self.assertFalse(any("<" in r["case"] for r in recs))

    def test_noctx_env_does_not_shorten_durations(self) -> None:
        self.assertNotIn("NOCTX_STABILITY_SECONDS", gr.NOCTX_ENV)
        self.assertNotIn("NOCTX_TEST_DURATION", gr.NOCTX_ENV)

    def test_extract_case_logs_and_recover_crash_without_xml(self) -> None:
        log = (
            "[ RUN      ] St20_tx.first\n"
            "ok line\n"
            "[       OK ] St20_tx.first (12 ms)\n"
            "[ RUN      ] St20_tx.crasher\n"
            "fatal line before sigsegv\n"
        )
        ctx = {"profile": "st2110_20", "nic": "E810", "host": "h"}
        recs = gr._recover_from_log(log, ctx, 139)
        by_case = {r["case"]: r for r in recs}
        self.assertEqual(by_case["St20_tx.first"]["result"], "passed")
        self.assertEqual(by_case["St20_tx.crasher"]["result"], "failed")
        self.assertIn(
            "fatal line before sigsegv", by_case["St20_tx.crasher"]["message"]
        )
        self.assertIn("rc=139", by_case["St20_tx.crasher"]["message"])

    def test_empty_noctx_list_fails_instead_of_passing(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            fake_bin = td_p / "KahawaiTest"
            fake_bin.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
            fake_bin.chmod(0o755)
            out_dir = td_p / "out"
            with (
                mock.patch.object(
                    gr,
                    "_setup_ports",
                    return_value=(["0000:4b:01.0", "0000:4b:01.1"], [], [], "E810"),
                ),
                mock.patch.object(gr, "_list_cases", return_value=[]),
            ):
                rc = gr.main(
                    [
                        "--binary",
                        str(fake_bin),
                        "--profile",
                        "^init_modes$",
                        "--out-dir",
                        str(out_dir),
                        "--jobs",
                        "1",
                    ]
                )
            self.assertEqual(rc, 1)
            recs = [
                json.loads(ln)
                for ln in (out_dir / "results.jsonl")
                .read_text(encoding="utf-8")
                .splitlines()
                if ln.strip()
            ]
            self.assertTrue(
                any(
                    r["case"] == "init_modes.__empty__" and r["result"] == "failed"
                    for r in recs
                )
            )

    def test_pr_tier_does_not_pass_gtest_fail_fast(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            fake_bin = td_p / "KahawaiTest"
            fake_bin.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
            fake_bin.chmod(0o755)
            seen_cmds: list[list[str]] = []

            def fake_run_cmd(cmd, env, to_s, last_log, log_fh, io_lock, *_a):
                seen_cmds.append(cmd)
                for arg in cmd:
                    if arg.startswith("--gtest_output=xml:"):
                        Path(arg.split("xml:", 1)[1]).write_text(
                            '<testsuites><testsuite name="S">'
                            '<testcase classname="S" name="t1" status="run" '
                            'result="completed" time="0.01"/>'
                            "</testsuite></testsuites>",
                            encoding="utf-8",
                        )
                return 0, ""

            with (
                mock.patch.object(
                    gr,
                    "_setup_ports",
                    return_value=(["0000:4b:01.0", "0000:4b:01.1"], [], [], "E810"),
                ),
                mock.patch.object(gr, "_run_cmd", side_effect=fake_run_cmd),
            ):
                rc = gr.main(
                    [
                        "--binary",
                        str(fake_bin),
                        "--tier",
                        "pr",
                        "--profile",
                        "^st2110_22$",
                        "--out-dir",
                        str(td_p / "out"),
                        "--retries",
                        "1",
                        "--jobs",
                        "1",
                    ]
                )
            self.assertEqual(rc, 0)
            self.assertTrue(seen_cmds)
            self.assertNotIn("--gtest_fail_fast", seen_cmds[0])

    def test_negative_test_log_does_not_trigger_host_fault_on_later_crash(self):
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            fake_bin = td_p / "KahawaiTest"
            fake_bin.write_text("#!/bin/sh\n", encoding="utf-8")
            fake_bin.chmod(0o755)
            out_dir = td_p / "out"
            crash_log = (
                "Note: Google Test filter = Main*\n"
                "[==========] Running 2 tests from 1 test suite.\n"
                "[ RUN      ] Main.init_expect_fail\n"
                "MTL: Error: mt_user_params_check(0), invalid ip 0.0.0.0\n"
                "[       OK ] Main.init_expect_fail (0 ms)\n"
                "[ RUN      ] Main.crash_later\n"
            )
            with (
                mock.patch.object(
                    gr,
                    "_setup_ports",
                    return_value=(["0000:4b:01.0", "0000:4b:01.1"], [], [], "E810"),
                ),
                mock.patch.object(gr, "_run_cmd", return_value=(-11, crash_log)),
                mock.patch.object(
                    gr,
                    "_list_cases",
                    return_value=["Main.init_expect_fail", "Main.crash_later"],
                ),
            ):
                rc = gr.main(
                    [
                        "--binary",
                        str(fake_bin),
                        "--tier",
                        "nightly",
                        "--profile",
                        "^core_misc$",
                        "--out-dir",
                        str(out_dir),
                        "--retries",
                        "1",
                        "--jobs",
                        "1",
                    ]
                )
            self.assertEqual(rc, 1)
            recs = [
                json.loads(line)
                for line in (out_dir / "results.jsonl").read_text().splitlines()
                if line.strip()
            ]
            by_case = {r["case"]: r for r in recs}
            self.assertEqual(by_case["Main.init_expect_fail"]["result"], "passed")
            self.assertEqual(by_case["Main.crash_later"]["result"], "failed")
            self.assertNotIn("host_fault", by_case["Main.crash_later"]["message"])

    def test_shared_profile_zero_tests_fails_with_empty_record(self):
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            fake_bin = td_p / "KahawaiTest"
            fake_bin.write_text("#!/bin/sh\n", encoding="utf-8")
            fake_bin.chmod(0o755)
            out_dir = td_p / "out"
            with (
                mock.patch.object(
                    gr,
                    "_setup_ports",
                    return_value=(["0000:4b:01.0", "0000:4b:01.1"], [], [], "E810"),
                ),
                mock.patch.object(gr, "_run_cmd", return_value=(0, "")),
            ):
                rc = gr.main(
                    [
                        "--binary",
                        str(fake_bin),
                        "--tier",
                        "pr",
                        "--profile",
                        "^st2110_22$",
                        "--out-dir",
                        str(out_dir),
                        "--retries",
                        "1",
                        "--jobs",
                        "1",
                    ]
                )
            self.assertEqual(rc, 1)
            recs = [
                json.loads(line)
                for line in (out_dir / "results.jsonl").read_text().splitlines()
                if line.strip()
            ]
            self.assertEqual(len(recs), 1)
            self.assertEqual(recs[0]["case"], "st2110_22.__empty__")
            self.assertEqual(recs[0]["result"], "failed")

    def test_setup_ports_recreates_vfs_when_each_pf_has_only_two_vfs(self):
        with tempfile.TemporaryDirectory() as td:
            sysfs = Path(td) / "devices"
            pf0 = sysfs / "0000:4b:00.0"
            (pf0 / "net" / "eth0").mkdir(parents=True)
            (pf0 / "class").write_text("0x020000\n", encoding="utf-8")
            (pf0 / "device").write_text("0x1592\n", encoding="utf-8")
            (pf0 / "net" / "eth0" / "operstate").write_text("up\n", encoding="utf-8")
            drv_ice = Path(td) / "drv_ice" / "ice"
            drv_ice.mkdir(parents=True)
            (pf0 / "driver").symlink_to(drv_ice)
            drv_vfio = Path(td) / "drv_vfio" / "vfio-pci"
            drv_vfio.mkdir(parents=True)

            def make_vfs(count: int) -> None:
                for p in list(sysfs.glob("0000:4b:01.*")):
                    for sub in sorted(p.rglob("*"), reverse=True):
                        sub.unlink()
                    p.rmdir()
                for i in range(count):
                    vf = sysfs / f"0000:4b:01.{i}"
                    vf.mkdir(parents=True)
                    (vf / "class").write_text("0x020000\n", encoding="utf-8")
                    (vf / "device").write_text("0x1889\n", encoding="utf-8")
                    (vf / "driver").symlink_to(drv_vfio)
                    (vf / "physfn").symlink_to(pf0)

            make_vfs(2)
            nicctl_calls: list[tuple] = []

            def fake_nicctl(sub: str, *args: str) -> None:
                nicctl_calls.append((sub, *args))
                if sub == "disable_vf":
                    make_vfs(0)
                elif sub == "create_tvf":
                    make_vfs(int(args[1]))

            hp_dir = Path(td) / "hugepages" / "hugepages-2048kB"
            hp_dir.mkdir(parents=True)
            (hp_dir / "free_hugepages").write_text("1024\n", encoding="utf-8")

            orig_path = gr.Path

            def fake_path(p):
                s = str(p)
                if s == "/sys/bus/pci/devices":
                    return sysfs
                if s == "/sys/kernel/mm/hugepages":
                    return Path(td) / "hugepages"
                return orig_path(p)

            created, bound = [], []
            selected = [("redundant_stats", "St20p.redundant*", "vf_quad", "")]
            with (
                mock.patch.object(gr, "Path", side_effect=fake_path),
                mock.patch.object(gr, "_nicctl", side_effect=fake_nicctl),
            ):
                vf_p, _, _, nic = gr._setup_ports(None, selected, created, bound)
            self.assertEqual(len(vf_p), 6)
            self.assertEqual(nic, "E810")
            self.assertIn(("disable_vf", "0000:4b:00.0"), nicctl_calls)
            self.assertIn(("create_tvf", "0000:4b:00.0", "6"), nicctl_calls)

    def test_tx_queue_cnt_is_in_pr_tier_and_serial(self):
        by_name = {r[0]: r for r in gr.RUNS}
        self.assertIn("tx_queue_cnt", by_name)
        flags = set(by_name["tx_queue_cnt"][3].split(","))
        self.assertIn("smoke", flags)
        self.assertNotIn("par", flags)
        self.assertIn("tx_queue_cnt", gr.GROUPS["pr_core"].split())
        self.assertNotIn("tx_queue_cnt", gr.GROUPS["init_modes"].split())

    def test_noctx_rl_split_and_bw_lock_on_st30_40(self):
        by_name = {r[0]: r for r in gr.RUNS}
        self.assertIn("noctx_rl", by_name)
        self.assertIn("rl_only_retry", by_name["noctx_rl"][3].split(","))
        self.assertIn("st20p_rl_*", by_name["noctx"][1])
        self.assertIn("bw", by_name["st2110_3x_4x"][3].split(","))

    def test_default_jobs_is_serial_and_timeout_returns_nonzero(self):
        with tempfile.TemporaryDirectory() as td:
            out_dir = Path(td) / "out"
            fake_bin = Path(td) / "KahawaiTest"
            fake_bin.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
            fake_bin.chmod(0o755)
            # Run with job_timeout already expired by mocking monotonic clock jump
            calls = [0.0, 0.0, 100.0, 100.0, 100.0]

            def fake_mono():
                return calls.pop(0) if calls else 100.0

            def fake_run_cmd(cmd, env, to_s, last_log, log_fh, io_lock, *_a):
                return 124, ""

            with (
                mock.patch.object(
                    gr, "_setup_ports", return_value=([], [], [], "E810")
                ),
                mock.patch.object(gr, "_run_cmd", side_effect=fake_run_cmd),
                mock.patch.object(gr.time, "monotonic", side_effect=fake_mono),
            ):
                rc = gr.main(
                    [
                        "--binary",
                        str(fake_bin),
                        "--profile",
                        "^st20p_kernel_loopback$",
                        "--out-dir",
                        str(out_dir),
                        "--job-timeout",
                        "10",
                    ]
                )
            self.assertEqual(rc, 1)

    def test_parse_xml_extracts_test_markings(self):
        with tempfile.TemporaryDirectory() as td:
            xml = Path(td) / "marks.xml"
            xml.write_text(
                '<testsuites><testsuite name="St20">'
                '<testcase classname="St20_rx" name="digest_frame_s1" time="0.5">'
                "<properties>"
                '<property name="mtl_api" value="st20_tx,st20_rx"/>'
                '<property name="mtl_feature" value="ST20_BASE"/>'
                '<property name="mtl_checks" value="integrity,stats"/>'
                '<property name="mtl_summary" value="ST 2110-20 1080p frame digest loopback"/>'
                "</properties>"
                "</testcase></testsuite></testsuites>",
                encoding="utf-8",
            )
            recs = gr._parse_xml(
                xml, {"profile": "st2110_20", "nic": "E810", "host": "h"}
            )
            self.assertEqual(len(recs), 1)
            self.assertEqual(recs[0]["marks"]["mtl_api"], "st20_tx,st20_rx")
            self.assertEqual(recs[0]["marks"]["mtl_feature"], "ST20_BASE")
            self.assertEqual(recs[0]["marks"]["mtl_checks"], "integrity,stats")
            self.assertIn("digest", recs[0]["marks"]["mtl_summary"])

    def test_cross_pf_quad_pairs_only_same_card_pfs(self):
        with tempfile.TemporaryDirectory() as td:
            sysfs = Path(td) / "devices"
            drv_ice = Path(td) / "drv_ice" / "ice"
            drv_vfio = Path(td) / "drv_vfio" / "vfio-pci"
            drv_ice.mkdir(parents=True)
            drv_vfio.mkdir(parents=True)

            def add_pf(bdf: str, vf_bdfs: list[str]) -> None:
                pf = sysfs / bdf
                (pf / "net" / f"eth_{bdf}").mkdir(parents=True)
                (pf / "class").write_text("0x020000\n", encoding="utf-8")
                (pf / "device").write_text("0x1592\n", encoding="utf-8")
                (pf / "net" / f"eth_{bdf}" / "operstate").write_text(
                    "up\n", encoding="utf-8"
                )
                (pf / "driver").symlink_to(drv_ice)
                for vb in vf_bdfs:
                    vf = sysfs / vb
                    vf.mkdir(parents=True)
                    (vf / "class").write_text("0x020000\n", encoding="utf-8")
                    (vf / "device").write_text("0x1889\n", encoding="utf-8")
                    (vf / "driver").symlink_to(drv_vfio)
                    (vf / "physfn").symlink_to(pf)

            # Card 31 has only 1 PF with VFs; card 4b has sibling PFs .0 and .1
            add_pf("0000:31:00.0", ["0000:31:01.0", "0000:31:01.1"])
            add_pf("0000:4b:00.0", ["0000:4b:01.0", "0000:4b:01.1"])
            add_pf("0000:4b:00.1", ["0000:4b:11.0", "0000:4b:11.1"])

            hp_dir = Path(td) / "hugepages" / "hugepages-2048kB"
            hp_dir.mkdir(parents=True)
            (hp_dir / "free_hugepages").write_text("1024\n", encoding="utf-8")
            orig_path = gr.Path

            def fake_path(p):
                s = str(p)
                if s == "/sys/bus/pci/devices":
                    return sysfs
                if s == "/sys/kernel/mm/hugepages":
                    return Path(td) / "hugepages"
                return orig_path(p)

            created, bound = [], []
            selected = [("noctx", "NoCtxTest.*", "cross_pf_quad", "noctx,env")]
            with (
                mock.patch.object(gr, "Path", side_effect=fake_path),
                mock.patch.object(gr, "_nicctl"),
            ):
                _, noctx_p, _, _ = gr._setup_ports(None, selected, created, bound)
            self.assertEqual(
                noctx_p,
                ["0000:4b:01.0", "0000:4b:11.0", "0000:4b:01.1", "0000:4b:11.1"],
            )


class TestGtestRunnerScheduling(unittest.TestCase):
    PAIRS = ["0000:4b:01.0", "0000:4b:01.1", "0000:4b:01.2", "0000:4b:01.3"]

    def test_exit_on_failure_records_cases_of_skipped_profiles_as_not_run(self):
        with tempfile.TemporaryDirectory() as td:
            out = Path(td) / "out"
            fake = _FakeKahawai(
                Path(td),
                {
                    "St22*": ["St22.fail_a", "St22.b"],
                    gr._F34: ["St30.c", "St40.d"],
                    "NoCtxTest.tx_queue_cnt_24": ["NoCtxTest.tx_queue_cnt_24"],
                },
                fails={"St22.fail_a"},
            )
            rc = fake.main(
                [
                    "--tier",
                    "pr",
                    "--exit-on-failure",
                    "--jobs",
                    "1",
                    "--profile",
                    "^(st2110_22|st2110_3x_4x|tx_queue_cnt)$",
                    "--out-dir",
                    str(out),
                ],
                self.PAIRS[:2],
            )
            self.assertEqual(rc, 1)
            not_run = {r["case"] for r in _records(out) if r["result"] == "not_run"}
            self.assertEqual(not_run, {"St30.c", "St40.d", "NoCtxTest.tx_queue_cnt_24"})
            log = (out / "gtest.log").read_text(encoding="utf-8")
            self.assertIn("'not_run': 3", log)

    def test_untimed_cases_run_in_parallel_chunks_and_timed_cases_alone(self):
        untimed = [f"St22.u{i}" for i in range(4)]
        timed = ["St22.t1", "St22.t2"]
        with tempfile.TemporaryDirectory() as td:
            out = Path(td) / "out"
            fake = _FakeKahawai(Path(td), {"St22*": untimed + timed}, timed=timed)
            with mock.patch.object(
                gr,
                "_partition_lcores",
                side_effect=lambda b, n, *a: [f"{i}" for i in range(n)],
            ):
                rc = fake.main(
                    ["--tier", "pr", "--profile", "^st2110_22$", "--out-dir", str(out)],
                    self.PAIRS,
                )
            self.assertEqual(rc, 0)
            par = [r for r in fake.runs if set(r["cases"]) <= set(untimed)]
            self.assertEqual(sorted(len(r["cases"]) for r in par), [2, 2])
            self.assertTrue(all(r["overlap"] for r in par))
            ports = {r["cmd"][r["cmd"].index("--p_port") + 1] for r in par}
            sips = {next(a for a in r["cmd"] if a.startswith("--p_sip=")) for r in par}
            self.assertEqual((len(ports), len(sips)), (2, 2))
            ser = [r for r in fake.runs if set(r["cases"]) & set(timed)]
            self.assertEqual([sorted(r["cases"]) for r in ser], [timed])
            self.assertEqual(ser[0]["overlap"], [])
            modes = {r["case"]: r["execution_mode"] for r in _records(out)}
            self.assertEqual({modes[c] for c in untimed}, {"parallel"})
            self.assertEqual({modes[c] for c in timed}, {"serial"})

    def test_timed_kernel_lo_case_never_runs_beside_a_dpdk_worker(self):
        with tempfile.TemporaryDirectory() as td:
            out = Path(td) / "out"
            fake = _FakeKahawai(
                Path(td),
                {
                    "St22*": ["St22.u1", "St22.u2"],
                    gr._KL: ["St20p.klo_u", "St20p.klo_t"],
                },
                timed=["St20p.klo_t"],
            )
            with mock.patch.object(
                gr,
                "_partition_lcores",
                side_effect=lambda b, n, *a: [f"{i}" for i in range(n)],
            ):
                rc = fake.main(
                    [
                        "--tier",
                        "nightly",
                        "--jobs",
                        "1",
                        "--profile",
                        "^(st2110_22|st20p_kernel_loopback)$",
                        "--out-dir",
                        str(out),
                    ],
                    self.PAIRS[:2],
                )
            self.assertEqual(rc, 0)
            klo_t = [r for r in fake.runs if "St20p.klo_t" in r["cases"]]
            self.assertEqual(len(klo_t), 1)
            self.assertEqual(klo_t[0]["cases"], ["St20p.klo_t"])
            self.assertEqual(klo_t[0]["overlap"], [])

    def _budget_run(
        self, td: Path, sha: str, budget: str = "900", init_modes=None
    ) -> tuple[int, list[dict], str]:
        cases = {flt: [f"P_{name}.c{i}" for i in range(2)] for name, flt, *_ in gr.RUNS}
        pool = {
            "core_misc": 10,
            "init_modes": 4,
            "st20p_kernel_loopback": 6,
            "dma_cvt": 5,
        }
        for name, flt, *_ in gr.RUNS:
            if name in pool:
                prefix = "NoCtxTest" if name == "init_modes" else f"P_{name}"
                cases[flt] = [f"{prefix}.{name}_c{i}" for i in range(pool[name])]
        if init_modes:
            cases[gr._F_MODES] = init_modes
        clock = [1000.0]

        def setup(*_a):
            clock[0] += 400.0
            return self.PAIRS[:2], [], [], "E810"

        out = td / f"out_{sha}"
        fake = _FakeKahawai(td, cases, clock=clock)
        env = {"GITHUB_SHA": sha, "GTEST_TIME_BUDGET_S": budget}
        with (
            mock.patch.dict(os.environ, env),
            mock.patch.object(gr.time, "monotonic", side_effect=lambda: clock[0]),
            mock.patch.object(gr, "_has_dma", return_value=True, create=True),
            mock.patch.object(gr, "_partition_lcores", return_value=[""]),
        ):
            rc = fake.main(["--tier", "pr", "--out-dir", str(out)], [], setup=setup)
        return rc, _records(out), (out / "gtest.log").read_text(encoding="utf-8")

    def test_pr_budget_adds_seeded_extra_cases_until_the_budget(self):
        pool = {"core_misc", "init_modes", "st20p_kernel_loopback", "dma_cvt"}
        with tempfile.TemporaryDirectory() as td:
            rc, recs, log = self._budget_run(Path(td), "abc123")
            self.assertEqual(rc, 0)
            extra = [r for r in recs if r.get("budget_extra")]
            self.assertTrue(extra)
            self.assertLess(len(extra), 25)
            self.assertTrue({r["profile"] for r in extra} <= pool)
            self.assertFalse(
                any(r.get("budget_extra") for r in recs if r["profile"] not in pool)
            )
            self.assertIn("abc123", log)
            self.assertIn("900", log)
            for r in extra:
                self.assertIn(r["case"], log)
            summary = next(ln for ln in log.splitlines() if "GTEST SUMMARY" in ln)
            self.assertIn("setup=400", summary)
            self.assertIn("setup budget", log)

            _, again, _ = self._budget_run(Path(td), "abc123")
            _, other, _ = self._budget_run(Path(td), "def456")
            order = [r["case"] for r in extra]
            self.assertEqual([r["case"] for r in again if r.get("budget_extra")], order)
            self.assertNotEqual(
                [r["case"] for r in other if r.get("budget_extra")], order
            )

    def test_budget_pool_leaves_out_the_non_rl_init_mode_cases(self):
        init = [
            "NoCtxTest.init_mode_pacing_tsc_va",
            "NoCtxTest.init_mode_pacing_be_rss_l3",
            "NoCtxTest.init_mode_pacing_rl_va",
            "NoCtxTest.init_mode_iova_pa",
        ]
        with tempfile.TemporaryDirectory() as td:
            _, recs, _ = self._budget_run(Path(td), "abc", "100000", init)
        extra = {r["case"] for r in recs if r.get("budget_extra")}
        self.assertTrue({init[2], init[3]} <= extra, extra)
        self.assertFalse({init[0], init[1]} & extra)


E810_HOST = sorted(gr.caps.LABEL_CONTRACT["e810"])


class TestGtestRunnerCaps(unittest.TestCase):
    PAIRS = TestGtestRunnerScheduling.PAIRS

    def run_fake(self, td: Path, cases: dict, args: list[str], **kw) -> tuple:
        out = td / "out"
        fake = _FakeKahawai(
            td, cases, marks=kw.pop("marks", None), skips=kw.pop("skips", None)
        )
        rc = fake.main(
            [*args, "--out-dir", str(out)], kw.pop("ports", self.PAIRS[:2]), **kw
        )
        return rc, fake, _records(out), (out / "gtest.log").read_text(encoding="utf-8")

    def test_setup_gate_stops_before_any_case_and_names_the_missing_cap(self):
        with tempfile.TemporaryDirectory() as td:
            rc, fake, recs, _ = self.run_fake(
                Path(td),
                {"St22*": ["St22.a"]},
                ["--tier", "smoke", "--profile", "^st2110_22$"],
                label="e830",
                detected=_host(E810_HOST),
            )
        self.assertEqual(rc, 3)
        self.assertEqual(fake.runs, [])
        self.assertEqual({r["result"] for r in recs}, {"not_run"})
        self.assertIn("launch_time", recs[0]["message"])
        self.assertIn("nic:e830", recs[0]["message"])

    def test_setup_gate_passes_on_a_host_of_the_label(self):
        with tempfile.TemporaryDirectory() as td:
            rc, fake, _, _ = self.run_fake(
                Path(td),
                {"St22*": ["St22.a"]},
                ["--tier", "smoke", "--profile", "^st2110_22$"],
                label="e810",
                detected=_host(E810_HOST),
            )
        self.assertEqual(rc, 0)
        self.assertEqual(len(fake.runs), 1)

    def test_na_skip_is_its_own_result_and_no_skip_for_the_budget(self):
        skips = {
            "St22.na1": "x.cpp:1&#x0A;n/a: needs avx512: CPU SIMD level avx2",
            "St22.na2": "x.cpp:2&#x0A;n/a: needs dpdk_pmd: MTL_PORT_R is not a DPDK-based PMD",
        }
        with tempfile.TemporaryDirectory() as td:
            rc, _, recs, log = self.run_fake(
                Path(td),
                {"St22*": ["St22.na1", "St22.na2", "St22.ok"]},
                ["--tier", "smoke", "--profile", "^st2110_22$", "--max-skip-pct", "0"],
                skips=skips,
            )
        self.assertEqual(rc, 0)
        res = {r["case"]: r["result"] for r in recs}
        self.assertEqual(
            res, {"St22.na1": "n/a", "St22.na2": "n/a", "St22.ok": "passed"}
        )
        summary = next(ln for ln in log.splitlines() if "GTEST SUMMARY" in ln)
        self.assertIn("'n/a': 2", summary)
        self.assertIn("'skipped': 0", summary)

    def test_plain_skip_stays_skipped(self):
        with tempfile.TemporaryDirectory() as td:
            rc, _, recs, _ = self.run_fake(
                Path(td),
                {"St22*": ["St22.sk", "St22.ok"]},
                ["--tier", "smoke", "--profile", "^st2110_22$", "--max-skip-pct", "10"],
                skips={"St22.sk": "x.cpp:1&#x0A;requires --dma_auto"},
            )
        self.assertEqual(rc, 1)
        self.assertEqual({r["case"]: r["result"] for r in recs}["St22.sk"], "skipped")

    def test_coverage_gate_fails_an_n_a_the_label_promises(self):
        skips = {"St22.dma": "x.cpp:1&#x0A;n/a: needs dma: no DMA device is available"}
        for label, want in (("e810", 1), (None, 0)):
            with self.subTest(label=label), tempfile.TemporaryDirectory() as td:
                kw = {"label": label} if label else {}
                rc, _, _, log = self.run_fake(
                    Path(td),
                    {"St22*": ["St22.dma", "St22.ok"]},
                    ["--tier", "smoke", "--profile", "^st2110_22$"],
                    skips=skips,
                    detected=_host(E810_HOST),
                    **kw,
                )
                self.assertEqual(rc, want)
                self.assertEqual("coverage gate" in log, bool(label))
                if label:
                    self.assertIn("St22.dma", log)

    def test_case_with_needs_the_host_lacks_is_n_a_and_never_runs(self):
        marks = {"St22.pf": ("TSN", "integrity", "pf_pair,launch_time")}
        with tempfile.TemporaryDirectory() as td:
            rc, fake, recs, _ = self.run_fake(
                Path(td),
                {"St22*": ["St22.pf", "St22.ok"]},
                ["--tier", "smoke", "--profile", "^st2110_22$"],
                marks=marks,
                detected=_host({"pf_pair", "nic:e810"}),
            )
        self.assertEqual(rc, 0)
        self.assertNotIn("St22.pf", {c for r in fake.runs for c in r["cases"]})
        rec = next(r for r in recs if r["case"] == "St22.pf")
        self.assertEqual(rec["result"], "n/a")
        self.assertTrue(rec["message"].startswith("n/a: needs launch_time"), rec)
        self.assertEqual(rec["marks"]["mtl_needs"], "pf_pair,launch_time")

    def test_all_cases_n_a_drops_the_profile(self):
        marks = {"St22.pf": ("TSN", "integrity", "launch_time")}
        with tempfile.TemporaryDirectory() as td:
            rc, fake, recs, _ = self.run_fake(
                Path(td),
                {"St22*": ["St22.pf"]},
                ["--tier", "smoke", "--profile", "^st2110_22$"],
                marks=marks,
            )
        self.assertEqual(rc, 0)
        self.assertEqual(fake.runs, [])
        self.assertEqual([(r["case"], r["result"]) for r in recs], [("St22.pf", "n/a")])

    def test_profile_without_pf_ports_records_each_case_not_run_with_needs(self):
        pf = ["NoCtxTest.a_pf_tsn_pacing", "NoCtxTest.b_pf_tsn_pacing"]
        marks = {c: ("TSN_PF_PACING", "timing", "pf_pair,launch_time") for c in pf}

        def setup(*_a):
            return [], [], [], "E830"

        for label, want_rc in ((None, 0), ("e830", 1)):
            with self.subTest(label=label), tempfile.TemporaryDirectory() as td:
                kw = {"label": label} if label else {}
                rc, fake, recs, log = self.run_fake(
                    Path(td),
                    {"NoCtxTest.*_pf_*": pf},
                    ["--tier", "nightly", "--profile", "^noctx_pf$"],
                    marks=marks,
                    detected=_host(gr.caps.LABEL_CONTRACT["e830"]),
                    setup=setup,
                    **kw,
                )
                self.assertEqual(rc, want_rc)
                self.assertEqual(fake.runs, [])
                self.assertEqual(sorted(r["case"] for r in recs), pf)
                for r in recs:
                    self.assertEqual(r["result"], "not_run")
                    self.assertIn("no PF ports", r["message"])
                    self.assertEqual(r["marks"]["mtl_needs"], "pf_pair,launch_time")
                gate = [ln for ln in log.splitlines() if "coverage gate" in ln]
                self.assertEqual(len(gate), 2 if label else 0, gate)
                for c in pf if label else ():
                    self.assertTrue(any(c in ln for ln in gate), gate)

    def test_each_process_gets_the_lowest_pf_link_speed(self):
        nics = [
            {"bdf": "0000:4b:00.0", "kind": "pf", "pf": "", "speed_mbps": 100000},
            {"bdf": "0000:4c:00.0", "kind": "pf", "pf": "", "speed_mbps": 25000},
            {
                "bdf": "0000:4b:01.0",
                "kind": "vf",
                "pf": "0000:4b:00.0",
                "speed_mbps": None,
            },
            {
                "bdf": "0000:4c:01.0",
                "kind": "vf",
                "pf": "0000:4c:00.0",
                "speed_mbps": None,
            },
        ]
        for ports, want in (
            (["0000:4b:01.0", "0000:4c:01.0"], "25000"),
            (["0000:4b:01.0", "0000:4b:00.0"], "100000"),
            (["0000:4b:01.0", "0000:99:01.0"], None),
        ):
            with self.subTest(ports=ports), tempfile.TemporaryDirectory() as td:
                rc, fake, _, _ = self.run_fake(
                    Path(td),
                    {"St22*": ["St22.a"]},
                    ["--tier", "smoke", "--profile", "^st2110_22$"],
                    ports=ports,
                    detected=_host((), nics),
                )
                self.assertEqual(rc, 0)
                self.assertEqual(fake.runs[0]["env"].get("MTL_TEST_LINK_MBPS"), want)

    def test_tier_smoke_pr_alias_and_nightly_env(self):
        for args, env in (
            (["--tier", "smoke"], {}),
            (["--tier", "pr"], {}),
            ([], {"NIGHTLY": "0"}),
        ):
            with self.subTest(args=args, env=env), mock.patch.dict(os.environ, env):
                self.assertEqual(gr.main([*args, "--profile", "^noctx$"]), 2)
        with tempfile.TemporaryDirectory() as td:
            rc, fake, _, _ = self.run_fake(
                Path(td),
                {"St22*": ["St22.a"]},
                ["--tier", "smoke", "--profile", "^st2110_22$"],
            )
        self.assertEqual((rc, len(fake.runs)), (0, 1))

    def test_feature_selects_cases_by_their_mtl_mark_feature(self):
        rl = ["NoCtxTest.st20p_rl_a", "NoCtxTest.st20p_rl_b"]
        cases = {flt: [f"P_{name}.c0"] for name, flt, *_ in gr.RUNS}
        cases[gr._F_NOCTX_RL] = [*rl, "NoCtxTest.st20p_rl_other"]
        marks = {
            rl[0]: ("RL_OVERLOAD,RL_WIRE", "integrity", ""),
            rl[1]: ("RL_VRX_MARGIN,RL_WIRE", "integrity", ""),
            "NoCtxTest.st20p_rl_other": ("RL_PACING", "integrity", ""),
            "P_st2110_20.c0": ("RL_WIRING", "integrity", ""),
        }

        def setup(*_a):
            return self.PAIRS, self.PAIRS, [], "E810"

        for args, env in (
            (["--feature", "rl_w?re"], {}),
            ([], {"GTEST_FEATURE": "X*,RL_WIRE"}),
        ):
            with (
                self.subTest(args=args),
                tempfile.TemporaryDirectory() as td,
                mock.patch.dict(os.environ, env),
            ):
                rc, fake, recs, _ = self.run_fake(
                    Path(td),
                    cases,
                    ["--tier", "nightly", *args],
                    marks=marks,
                    setup=setup,
                )
                self.assertEqual(rc, 0)
                self.assertEqual(sorted(c for r in fake.runs for c in r["cases"]), rl)
                self.assertEqual({r["profile"] for r in recs}, {"noctx_rl"})

    def test_feature_that_selects_nothing_is_an_error(self):
        with tempfile.TemporaryDirectory() as td:
            fake = _FakeKahawai(Path(td), {"St22*": ["St22.a"]})
            rc = fake.main(
                ["--feature", "NOPE", "--out-dir", str(Path(td) / "o")], self.PAIRS
            )
        self.assertEqual(rc, 2)


class TestBindPvfsRestore(unittest.TestCase):
    BDF = "0000:31:01.0"

    def tree(self, td: Path, drv: str, override: str) -> Path:
        dev = td / "bus/pci/devices" / self.BDF
        dev.mkdir(parents=True)
        (td / "bus/pci/drivers" / drv).mkdir(parents=True)
        (dev / "driver").symlink_to(td / "bus/pci/drivers" / drv)
        (dev / "driver_override").write_text(override + "\n")
        return dev

    def test_pci_state_reads_the_driver_and_the_override(self):
        for drv, ovr, want in (
            ("iavf", "(null)", ("iavf", "")),
            ("vfio-pci", "vfio-pci", ("vfio-pci", "vfio-pci")),
        ):
            with self.subTest(drv=drv), tempfile.TemporaryDirectory() as td:
                self.tree(Path(td), drv, ovr)
                with mock.patch.object(gr, "SYSFS", Path(td)):
                    self.assertEqual(gr._pci_state(self.BDF), want)

    def test_restore_clears_the_override_then_binds_the_saved_driver(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            dev = self.tree(root, "vfio-pci", "vfio-pci")
            writes = []
            with (
                mock.patch.object(gr, "SYSFS", root),
                mock.patch.object(
                    gr,
                    "_sysfs_write",
                    side_effect=lambda p, v: writes.append((str(p), v)),
                ),
            ):
                gr._restore_pci(self.BDF, "iavf", "")
        self.assertEqual(
            writes,
            [
                (str(dev / "driver_override"), "\n"),
                (str(dev / "driver/unbind"), self.BDF),
                (str(root / "bus/pci/drivers/iavf/bind"), self.BDF),
            ],
        )

    def test_restore_keeps_a_saved_override_and_no_driver(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            dev = self.tree(root, "vfio-pci", "vfio-pci")
            writes = []
            with (
                mock.patch.object(gr, "SYSFS", root),
                mock.patch.object(
                    gr,
                    "_sysfs_write",
                    side_effect=lambda p, v: writes.append((str(p), v)),
                ),
            ):
                gr._restore_pci(self.BDF, "", "vfio-pci")
        self.assertEqual(
            writes,
            [
                (str(dev / "driver_override"), "vfio-pci\n"),
                (str(dev / "driver/unbind"), self.BDF),
            ],
        )

    def test_main_restores_each_bind_pvfs_device_at_the_end(self):
        saved = (self.BDF, "iavf", "")

        def setup(_ports, _sel, _created, bound):
            bound.append(saved)
            return [], [], [self.BDF, "0000:31:01.1"], "E830"

        with tempfile.TemporaryDirectory() as td:
            fake = _FakeKahawai(Path(td), {"NoCtxTest.*_pf_*": ["NoCtxTest.x_pf_y"]})
            with (
                mock.patch.object(gr, "_restore_pci") as restore,
                mock.patch.object(gr, "_nicctl") as nicctl,
            ):
                fake.main(
                    ["--profile", "^noctx_pf$", "--out-dir", str(Path(td) / "o")],
                    [],
                    setup=setup,
                )
        restore.assert_called_once_with(*saved)
        self.assertNotIn("bind_kernel", [c.args[0] for c in nicctl.call_args_list])


if __name__ == "__main__":
    unittest.main()
