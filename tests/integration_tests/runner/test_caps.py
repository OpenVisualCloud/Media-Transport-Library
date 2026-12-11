#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
"""Unit tests for caps.py: host detection, label gates and case selection."""

from __future__ import annotations

import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import caps  # noqa: E402


class FakeHost:
    """A sysfs and a procfs tree under a temp dir."""

    def __init__(self, root: Path) -> None:
        self.sys = root / "sys"
        self.proc = root / "proc"
        self.devs = self.sys / "bus/pci/devices"
        self.devs.mkdir(parents=True)
        self.proc.mkdir()
        self.dmi("Intel Corporation", "M50CYP2SBSTD")
        self.cpu("fpu sse avx2")

    def pci(
        self,
        bdf: str,
        device: str,
        driver: str = "",
        cls: str = "0x020000",
        physfn: str = "",
        speed: str = "",
        totalvfs: int | None = None,
        numa: int = 0,
    ) -> None:
        d = self.devs / bdf
        d.mkdir()
        for name, value in (
            ("vendor", "0x8086"),
            ("device", device),
            ("class", cls),
            ("numa_node", str(numa)),
        ):
            (d / name).write_text(value + "\n")
        if driver:
            drv = self.sys / "bus/pci/drivers" / driver
            drv.mkdir(parents=True, exist_ok=True)
            (d / "driver").symlink_to(drv)
        if physfn:
            (d / "physfn").symlink_to(self.devs / physfn)
        if speed:
            net = d / "net" / f"eth{bdf[-4:]}"
            net.mkdir(parents=True)
            (net / "speed").write_text(speed + "\n")
        if totalvfs is not None:
            (d / "sriov_totalvfs").write_text(f"{totalvfs}\n")

    def pf_with_vfs(self, pf: str, device: str, vfs: int, slot: str = "01") -> None:
        self.pci(pf, device, "ice", speed="100000", totalvfs=256)
        bus = pf.rsplit(":", 1)[0]
        for i in range(vfs):
            self.pci(f"{bus}:{slot}.{i}", "0x1889", "vfio-pci", physfn=pf)

    def dmi(self, vendor: str, product: str) -> None:
        dmi = self.sys / "class/dmi/id"
        dmi.mkdir(parents=True, exist_ok=True)
        (dmi / "sys_vendor").write_text(vendor + "\n")
        (dmi / "product_name").write_text(product + "\n")

    def cpu(self, flags: str) -> None:
        text = f"processor\t: 0\nflags\t\t: {flags}\n\nprocessor\t: 1\nflags\t\t: {flags}\n"
        (self.proc / "cpuinfo").write_text(text)

    def iommu(self, groups: int = 2, noiommu: str = "N") -> None:
        for g in range(groups):
            (self.sys / "kernel/iommu_groups" / str(g)).mkdir(parents=True)
        par = self.sys / "module/vfio/parameters"
        par.mkdir(parents=True)
        (par / "enable_unsafe_noiommu_mode").write_text(noiommu + "\n")

    def detect(self) -> dict:
        with mock.patch.object(caps.platform, "system", return_value="Linux"):
            return caps.detect(sysfs=self.sys, proc=self.proc)


class HostTestCase(unittest.TestCase):
    def setUp(self) -> None:
        td = tempfile.TemporaryDirectory()
        self.addCleanup(td.cleanup)
        self.host = FakeHost(Path(td.name))


class TestDetect(HostTestCase):
    def test_family_kind_speed_and_driver_of_each_function(self) -> None:
        self.host.pf_with_vfs("0000:c0:00.0", "0x12d2", vfs=2)
        self.host.pci("0000:c0:00.1", "0x12d2", "ice", speed="-1")
        self.host.pci("0000:ca:00.0", "0x1563", "ixgbe", speed="10000")
        got = {n["bdf"]: n for n in self.host.detect()["nics"]}
        self.assertEqual(
            sorted(got),
            ["0000:c0:00.0", "0000:c0:00.1", "0000:c0:01.0", "0000:c0:01.1"],
        )
        self.assertEqual(got["0000:c0:00.0"]["family"], "E830")
        self.assertEqual(got["0000:c0:00.0"]["kind"], "pf")
        self.assertEqual(got["0000:c0:00.0"]["speed_mbps"], 100000)
        self.assertIsNone(got["0000:c0:00.1"]["speed_mbps"])
        vf = got["0000:c0:01.1"]
        self.assertEqual(
            (vf["family"], vf["kind"], vf["pf"]), ("E830", "vf", "0000:c0:00.0")
        )
        self.assertEqual(vf["driver"], "vfio-pci")

    def test_e830_pf_pair_gives_launch_time_and_the_vf_pair_ports(self) -> None:
        self.host.pf_with_vfs("0000:c0:00.0", "0x12d2", vfs=2)
        self.host.pci("0000:c0:00.1", "0x12d2", "ice", speed="100000")
        got = set(self.host.detect()["caps"])
        want = {"nic:e830", "pf_pair", "vf_pair", "launch_time", "hdr_split"}
        want |= {"ports:2", "dpdk_pmd", "bw_mbps:100000", "os:linux", "bare_metal"}
        self.assertTrue(want <= got, want - got)

    def test_e810_has_no_launch_time_and_one_pf_is_no_pair(self) -> None:
        self.host.pf_with_vfs("0000:31:00.0", "0x1592", vfs=2)
        got = set(self.host.detect()["caps"])
        self.assertIn("nic:e810", got)
        self.assertNotIn("launch_time", got)
        self.assertNotIn("pf_pair", got)

    def test_vf_pair_from_sriov_before_the_runner_makes_vfs(self) -> None:
        self.host.pci("0000:98:00.0", "0x1249", "ice", speed="100000", totalvfs=128)
        got = set(self.host.detect()["caps"])
        self.assertIn("vf_pair", got)
        self.assertIn("nic:e835", got)
        self.assertFalse(any(c.startswith("ports:") for c in got))
        self.assertNotIn("dpdk_pmd", got)

    def test_e610_ids_and_link_ceiling(self) -> None:
        self.host.pci("0000:17:00.0", "0x57b0", "ixgbe", speed="25000", totalvfs=0)
        self.host.pci("0000:17:10.0", "0x57ad", "vfio-pci", physfn="0000:17:00.0")
        det = self.host.detect()
        self.assertEqual({n["family"] for n in det["nics"]}, {"E610"})
        self.assertIn("bw_mbps:10000", det["caps"])
        self.assertNotIn("bw_mbps:25000", det["caps"])

    def test_vm_vf_without_physfn(self) -> None:
        self.host.dmi("QEMU", "Standard PC (Q35 + ICH9, 2009)")
        self.host.pci("0000:01:00.0", "0x57ad", "vfio-pci")
        self.host.pci("0000:02:00.0", "0x1889", "vfio-pci")
        det = self.host.detect()
        kinds = {n["bdf"]: (n["family"], n["kind"]) for n in det["nics"]}
        self.assertEqual(kinds["0000:01:00.0"], ("E610", "vf"))
        self.assertEqual(kinds["0000:02:00.0"], ("", "vf"))
        self.assertEqual(det["platform"], "vm:QEMU")
        self.assertIn("vm", det["caps"])
        self.assertNotIn("bare_metal", det["caps"])
        self.assertIn("ports:2", det["caps"])

    def test_platform_from_dmi_and_hypervisor_flag(self) -> None:
        for vendor, product, flags, want in (
            ("Intel Corporation", "M50CYP2SBSTD", "fpu", "bare_metal"),
            ("Microsoft Corporation", "Virtual Machine", "fpu", "vm:Hyper-V"),
            ("VMware, Inc.", "VMware Virtual Platform", "fpu", "vm:VMware"),
            ("Supermicro", "X12", "fpu hypervisor", "vm:unknown"),
        ):
            with self.subTest(want=want):
                self.host.dmi(vendor, product)
                self.host.cpu(flags)
                self.assertEqual(self.host.detect()["platform"], want)

    def test_dma_device_on_any_driver(self) -> None:
        self.host.pci("0000:6a:01.0", "0x0b25", "vfio-pci", cls="0x088000", numa=0)
        self.host.pci("0000:00:01.0", "0x0b00", "ioatdma", cls="0x088000", numa=1)
        self.host.pci("0000:00:00.1", "0x09a4", cls="0x088000")
        det = self.host.detect()
        self.assertEqual(
            det["dma"],
            [
                {"bdf": "0000:00:01.0", "driver": "ioatdma", "numa": 1},
                {"bdf": "0000:6a:01.0", "driver": "vfio-pci", "numa": 0},
            ],
        )
        self.assertIn("dma", det["caps"])

    def test_no_dma_device(self) -> None:
        self.assertNotIn("dma", self.host.detect()["caps"])

    def test_avx512_flags_as_mtl_reads_them(self) -> None:
        self.host.cpu("fpu avx2 avx512f avx512vl")
        got = set(self.host.detect()["caps"])
        self.assertIn("avx512", got)
        self.assertNotIn("avx512_vbmi2", got)
        self.host.cpu("fpu avx2 avx512f avx512vl avx512_vbmi2")
        self.assertIn("avx512_vbmi2", self.host.detect()["caps"])
        self.host.cpu("fpu avx2")
        self.assertNotIn("avx512", self.host.detect()["caps"])

    def test_iova_va_needs_an_iommu(self) -> None:
        self.assertNotIn("iova_va", self.host.detect()["caps"])
        self.host.iommu()
        self.assertIn("iova_va", self.host.detect()["caps"])

    def test_noiommu_mode_has_no_iova_va(self) -> None:
        self.host.iommu(noiommu="Y")
        self.assertNotIn("iova_va", self.host.detect()["caps"])

    def test_os_from_platform_system(self) -> None:
        with mock.patch.object(caps.platform, "system", return_value="Windows"):
            det = caps.detect(
                sysfs=self.host.sys / "none", proc=self.host.proc / "none"
            )
        self.assertEqual(det["os"], "Windows")
        self.assertEqual(det["nics"], [])
        self.assertIn("os:windows", det["caps"])


def ci_host(host: FakeHost, label: str) -> dict:
    """A runner of the label as the CI host checks show it, after the port setup."""
    pf = {"e810": "0x1592", "e830": "0x12d2", "e835": "0x1249"}[label]
    host.pf_with_vfs("0000:c0:00.0", pf, vfs=6)
    host.pf_with_vfs("0000:c0:00.1", pf, vfs=2, slot="11")
    host.pci("0000:6a:01.0", "0x0b25", "vfio-pci", cls="0x088000", numa=0)
    host.pci("0000:e7:01.0", "0x0b25", "vfio-pci", cls="0x088000", numa=1)
    return host.detect()


class TestSetupGate(HostTestCase):
    def test_each_ci_label_passes_on_its_runner(self) -> None:
        for label in ("e810", "e830", "e835"):
            with self.subTest(label=label):
                td = tempfile.TemporaryDirectory()
                self.addCleanup(td.cleanup)
                self.assertEqual(
                    caps.setup_gate(label, ci_host(FakeHost(Path(td.name)), label)), []
                )

    def test_e830_label_on_an_e810_host_names_what_is_missing(self) -> None:
        missing = caps.setup_gate("e830", ci_host(self.host, "e810"))
        self.assertIn("nic:e830", missing)
        self.assertIn("launch_time", missing)
        self.assertNotIn("dma", missing)

    def test_label_is_case_blind(self) -> None:
        self.assertEqual(caps.setup_gate("E810", ci_host(self.host, "e810")), [])

    def test_fewer_ports_than_the_contract(self) -> None:
        self.host.pf_with_vfs("0000:31:00.0", "0x1592", vfs=2)
        self.assertIn("ports:4", caps.setup_gate("e810", self.host.detect()))

    def test_no_label_or_unknown_label_has_no_gate(self) -> None:
        for label in ("", None, "unknown", "i225"):
            with self.subTest(label=label):
                self.assertEqual(caps.setup_gate(label, self.host.detect()), [])

    def test_contract_tokens_are_known(self) -> None:
        flags = {"dma", "vf_pair", "pf_pair", "launch_time", "bare_metal", "os:linux"}
        for label, contract in caps.LABEL_CONTRACT.items():
            with self.subTest(label=label):
                self.assertIn(f"nic:{label}", contract)
                for tok in contract - flags - {f"nic:{label}"}:
                    self.assertRegex(tok, r"^(ports|bw_mbps):\d+$")
        self.assertEqual(
            {c for c, m in caps.LABEL_CONTRACT.items() if "launch_time" in m}, {"e830"}
        )


def case(name: str, result: str, message: str = "", needs: object = ()) -> dict:
    return {"case": name, "result": result, "message": message, "needs": needs}


class TestCoverageGate(unittest.TestCase):
    def test_contract_case_that_did_not_run_fails(self) -> None:
        pf = "NoCtxTest.st20p_tx_packets_are_spread_over_frame_pf_tsn_pacing"
        for result in ("skipped", "not_run"):
            with self.subTest(result=result):
                got = caps.coverage_gate(
                    "e830", [case(pf, result, needs=["pf_pair", "launch_time"])]
                )
                self.assertEqual(len(got), 1)
                self.assertIn(pf, got[0])

    def test_contract_case_that_ended_passes(self) -> None:
        cases = [
            case(f"S.{r}", r, needs="pf_pair,launch_time")
            for r in ("passed", "failed", "flaky")
        ]
        self.assertEqual(caps.coverage_gate("e830", cases), [])

    def test_case_outside_the_contract_may_skip(self) -> None:
        pf = case("S.pf", "skipped", needs=["pf_pair", "launch_time"])
        self.assertEqual(caps.coverage_gate("e810", [pf]), [])

    def test_na_inside_the_contract_fails(self) -> None:
        for msg in (
            "dma_test.cpp:325\nn/a: needs dma: no DMA device is available",
            "n/a: needs ports:2: 1 given",
            "n/a: needs vf_pair",
        ):
            with self.subTest(msg=msg):
                got = caps.coverage_gate("e810", [case("Dma.copy", "skipped", msg)])
                self.assertEqual(len(got), 1)
                self.assertIn("Dma.copy", got[0])

    def test_na_outside_the_contract_and_plain_skip_pass(self) -> None:
        cases = [
            case(
                "Cvt.dma_avx512_vbmi2",
                "skipped",
                "n/a: needs avx512_vbmi2: CPU SIMD level avx2",
            ),
            case(
                "St20p.big",
                "skipped",
                "n/a: needs bw_mbps:400000: the link runs at 100000 Mb/s",
            ),
            case("NoCtxTest.drops", "skipped", "requires MTL_SIMULATE_PACKET_DROPS"),
            case("Dma.auto", "passed"),
        ]
        self.assertEqual(caps.coverage_gate("e810", cases), [])

    def test_no_label_has_no_gate(self) -> None:
        self.assertEqual(
            caps.coverage_gate("", [case("Dma.copy", "skipped", "n/a: needs dma")]), []
        )

    def test_runner_n_a_result_counts_as_n_a(self) -> None:
        got = caps.coverage_gate(
            "e810", [case("Dma.copy", "n/a", "x.cpp:3\nn/a: needs dma: none")]
        )
        self.assertEqual(len(got), 1)
        self.assertIn("dma", got[0])


class TestSelect(unittest.TestCase):
    def test_static_needs_split_run_and_na(self) -> None:
        marks = [
            {"case": "St20p.digest_1080p_s1", "needs": []},
            {"case": "NoCtxTest.x_pf_tsn_pacing", "needs": ["pf_pair", "launch_time"]},
            {"case": "NoCtxTest.vrx", "needs": ["ports:4", "bw_mbps:50000"]},
        ]
        run, na = caps.select(marks, ["pf_pair", "ports:10", "bw_mbps:100000"])
        self.assertEqual(run, ["St20p.digest_1080p_s1", "NoCtxTest.vrx"])
        self.assertEqual(na, ["NoCtxTest.x_pf_tsn_pacing"])

    def test_missing_lists_each_need_the_caps_lack(self) -> None:
        self.assertEqual(
            caps.missing(["pf_pair", "launch_time", "ports:4"], ["pf_pair", "ports:2"]),
            ["launch_time", "ports:4"],
        )
        self.assertEqual(caps.missing("ports:4,dma", ["ports:8", "dma"]), [])
        self.assertEqual(caps.missing("", []), [])

    def test_numbers_compare_as_at_least(self) -> None:
        marks = [{"case": "S.four", "needs": "ports:4"}]
        self.assertEqual(caps.select(marks, ["ports:2"]), ([], ["S.four"]))
        self.assertEqual(caps.select(marks, ["ports:4"]), (["S.four"], []))
        self.assertEqual(caps.select(marks, ["ports"]), ([], ["S.four"]))


class TestParsers(unittest.TestCase):
    def test_parse_na(self) -> None:
        for text, want in (
            ("n/a: needs dma", ("dma", "")),
            (
                "n/a: needs dma: no DMA device is available",
                ("dma", "no DMA device is available"),
            ),
            ("x.cpp:12\nn/a: needs ports:2: 1 given\n", ("ports:2", "1 given")),
            (
                "Skipped\nn/a: needs bw_mbps:42500: the link runs at 25000 Mb/s",
                ("bw_mbps:42500", "the link runs at 25000 Mb/s"),
            ),
            ("n/a: needs nic:e830: an E810 host", ("nic:e830", "an E810 host")),
        ):
            with self.subTest(text=text):
                self.assertEqual(caps.parse_na(text), want)

    def test_parse_na_rejects_other_skips(self) -> None:
        for text in (
            "",
            None,
            "Test requires at least 2 ports",
            "needs dma",
            "n/a: needs DMA now",
            "an/a: needs dma",
        ):
            with self.subTest(text=text):
                self.assertIsNone(caps.parse_na(text))

    def test_parse_mark_line(self) -> None:
        m = caps.parse_mark_line(
            "NoCtxTest.x_pf\tmtl_init\tTSN\ttiming\tA summary.\tpf_pair,launch_time\n"
        )
        self.assertEqual(m["case"], "NoCtxTest.x_pf")
        self.assertEqual(m["summary"], "A summary.")
        self.assertEqual(m["needs"], ["pf_pair", "launch_time"])
        self.assertEqual(caps.parse_mark_line("S.a\tapi\tF\tc\tsum\t")["needs"], [])

    def test_parse_mark_line_wants_six_fields(self) -> None:
        with self.assertRaises(ValueError):
            caps.parse_mark_line("S.a\tapi\tF\tc\tsum")


if __name__ == "__main__":
    unittest.main()
