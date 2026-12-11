#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
"""Host capabilities for KahawaiTest: detect them, gate a CI label, select cases.

A capability is a token. A flag such as ``dma`` is there or not. A number such as
``ports:4`` is met by the same key with a value of at least 4. The tokens are the
same in detect(), FAMILY_CAPS, LABEL_CONTRACT, the MTL_NEEDS() of a case and the
``n/a: needs <cap>[: detail]`` skip of MTL_TEST_NA():

  os:linux, os:windows   platform.system()
  bare_metal, vm         DMI vendor and product, the hypervisor CPU flag
  nic:<family>           a function of an E810, E830, E835 or E610
  vf_pair                a PF with 2 VFs, or SR-IOV for 2
  pf_pair                2 PFs of one card
  ports:N                N NIC functions on vfio-pci: the --port_list of the runner
  dpdk_pmd               a NIC function on vfio-pci
  bw_mbps:N              the fastest link of a NIC function, in Mb/s
  dma                    an Intel CBDMA or DSA device on any driver; CI binds it
  iova_va                an IOMMU, so that EAL can use IOVA VA
  avx512, avx512_vbmi2   the CPU flags that mtl_get_simd_level() reads
  hdr_split, launch_time FAMILY_CAPS
"""

from __future__ import annotations

import json
import platform
import re
import sys
from collections import Counter
from collections.abc import Iterable
from pathlib import Path

NIC_IDS = {"0x1592": "E810", "0x1593": "E810", "0x12d1": "E830", "0x12d2": "E830"}
NIC_IDS |= {"0x1248": "E835", "0x1249": "E835"}
NIC_IDS |= dict.fromkeys(("0x57ae", "0x57af", "0x57b0", "0x57b1", "0x57b2"), "E610")
# One iavf VF ID serves each E8xx, so only its physfn gives the family.
VF_IDS = {"0x1889": "", "0x57ad": "E610"}
DMA_IDS = frozenset(
    "0x6f20 0x6f21 0x6f22 0x6f23 0x6f24 0x6f25 0x6f26 0x6f27 0x6f2e 0x6f2f"
    " 0x2021 0x0b00 0x0b25 0x11fb 0x1212".split()
)
VM_DMI = (
    ("QEMU", "QEMU"),
    ("KVM", "KVM"),
    ("VMware", "VMware"),
    ("Microsoft Corporation Virtual Machine", "Hyper-V"),
    ("Xen", "Xen"),
    ("VirtualBox", "VirtualBox"),
)

# What sysfs does not show, by family and function kind; a missing key adds nothing.
# An iavf VF has no buffer split and no launch time. A bw_mbps token is a ceiling.
FAMILY_CAPS = {
    ("E810", "pf"): frozenset({"hdr_split"}),
    ("E830", "pf"): frozenset({"hdr_split", "launch_time"}),
    # Not sure: launch time is checked on E830 only.
    ("E835", "pf"): frozenset({"hdr_split"}),
    ("E610", "pf"): frozenset({"bw_mbps:10000"}),
    ("E610", "vf"): frozenset({"bw_mbps:10000"}),
}

# What a host of each CI NIC label must have, from the host checks of its runners.
# Not in a contract: avx512 (not known per runner), iova_va (not checked yet),
# dpdk_pmd (the kernel_lo profile has none), hdr_split (CI runs it on VFs).
_CI_RUNNER = frozenset({"os:linux", "bare_metal", "vf_pair", "ports:4", "dma"})
LABEL_CONTRACT = {
    # The noctx_rl profile sends 42.5 Gb/s on one E810 link.
    "e810": _CI_RUNNER | {"nic:e810", "bw_mbps:50000"},
    # The *_pf_* launch time cases run here only. Not sure of the link speed.
    "e830": _CI_RUNNER | {"nic:e830", "pf_pair", "launch_time"},
    # Not sure of the link speed.
    "e835": _CI_RUNNER | {"nic:e835"},
    # For later: no runner yet, so not sure of dma and the port count.
    "e610": frozenset({"os:linux", "bare_metal", "nic:e610", "vf_pair"}),
}

ENDED = ("passed", "failed", "flaky")
MARK_FIELDS = ("case", "api", "feature", "checks", "summary", "needs")
NA_RE = re.compile(
    r"(?:^|\s)n/a: needs ([a-z0-9_]+(?::[a-z0-9_]+)?)(?:: (.*?))?[ \t]*$", re.M
)


def _read(path: Path) -> str:
    try:
        return path.read_text().strip()
    except (OSError, UnicodeDecodeError):
        return ""


def _int(path: Path) -> int | None:
    try:
        return int(_read(path))
    except ValueError:
        return None


def _link_name(path: Path) -> str:
    return path.resolve().name if path.exists() else ""


def _speed_mbps(dev: Path) -> int | None:
    net = dev / "net"
    nets = sorted(net.iterdir()) if net.is_dir() else []
    mbps = _int(nets[0] / "speed") if nets else None
    return mbps if mbps and mbps > 0 else None


def _num(token: str) -> tuple[str, int] | None:
    key, _, val = token.partition(":")
    return (key, int(val)) if val.isdigit() else None


def _has(caps: Iterable[str], need: str) -> bool:
    want = _num(need)
    if not want:
        return need in caps
    return any((n := _num(c)) and n[0] == want[0] and n[1] >= want[1] for c in caps)


def _needs_list(needs: str | Iterable[str] | None) -> list[str]:
    if isinstance(needs, str):
        needs = needs.split(",")
    return [n.strip() for n in needs or () if n.strip()]


def _cpu_flags(proc: Path) -> set[str]:
    for line in _read(proc / "cpuinfo").splitlines():
        if line.startswith("flags"):
            return set(line.partition(":")[2].split())
    return set()


def _platform(sysfs: Path, flags: set[str]) -> str:
    dmi = sysfs / "class/dmi/id"
    ident = f"{_read(dmi / 'sys_vendor')} {_read(dmi / 'product_name')}"
    for needle, name in VM_DMI:
        if needle in ident:
            return f"vm:{name}"
    return "vm:unknown" if "hypervisor" in flags else "bare_metal"


def detect(sysfs: Path = Path("/sys"), proc: Path = Path("/proc")) -> dict:
    """Return the NIC functions, DMA devices, OS, platform and caps of this host."""
    nics, dma, totalvfs = [], [], {}
    devs = sysfs / "bus/pci/devices"
    for d in sorted(devs.iterdir()) if devs.is_dir() else ():
        did = _read(d / "device")
        if _read(d / "vendor") != "0x8086":
            continue
        drv = _link_name(d / "driver")
        if did in DMA_IDS:
            dma.append({"bdf": d.name, "driver": drv, "numa": _int(d / "numa_node")})
            continue
        if did not in NIC_IDS and did not in VF_IDS:
            continue
        pf = _link_name(d / "physfn")
        if pf:
            family = NIC_IDS.get(_read(devs / pf / "device"), "")
        else:
            family = VF_IDS.get(did, NIC_IDS.get(did, ""))
        kind = "vf" if pf or did in VF_IDS else "pf"
        nics.append(
            {
                "bdf": d.name,
                "family": family,
                "kind": kind,
                "pf": pf,
                "driver": drv,
                "speed_mbps": _speed_mbps(d),
                "numa": _int(d / "numa_node"),
            }
        )
        totalvfs[d.name] = _int(d / "sriov_totalvfs") or 0

    flags = _cpu_flags(proc)
    plat = _platform(sysfs, flags)
    system = platform.system()
    caps = {f"os:{system.lower()}", "bare_metal" if plat == "bare_metal" else "vm"}
    speeds = []
    for n in nics:
        fam = FAMILY_CAPS.get((n["family"], n["kind"]), frozenset())
        ceil = [v for key, v in filter(None, map(_num, fam)) if key == "bw_mbps"]
        if n["family"]:
            caps.add(f"nic:{n['family'].lower()}")
        caps |= {c for c in fam if not _num(c)}
        if n["speed_mbps"]:
            speeds.append(min([n["speed_mbps"], *ceil]))
    if speeds:
        caps.add(f"bw_mbps:{max(speeds)}")
    vfio = sum(n["driver"] == "vfio-pci" for n in nics)
    if vfio:
        caps |= {"dpdk_pmd", f"ports:{vfio}"}
    vfs = Counter(n["pf"] for n in nics if n["kind"] == "vf")
    if max(vfs.values(), default=0) >= 2 or max(totalvfs.values(), default=0) >= 2:
        caps.add("vf_pair")
    cards = Counter(n["bdf"][:-2] for n in nics if n["kind"] == "pf" and n["family"])
    if max(cards.values(), default=0) >= 2:
        caps.add("pf_pair")
    if dma:
        caps.add("dma")
    groups = sysfs / "kernel/iommu_groups"
    noiommu = sysfs / "module/vfio/parameters/enable_unsafe_noiommu_mode"
    if groups.is_dir() and any(groups.iterdir()) and _read(noiommu) != "Y":
        caps.add("iova_va")
    if "avx512vl" in flags:
        caps.add("avx512")
    if "avx512_vbmi2" in flags:
        caps.add("avx512_vbmi2")
    return {
        "os": system,
        "platform": plat,
        "nics": nics,
        "dma": dma,
        "caps": sorted(caps),
    }


def setup_gate(label: str | None, detected: dict) -> list[str]:
    """Return the caps of the label contract that the detect() result lacks."""
    contract = LABEL_CONTRACT.get((label or "").lower(), frozenset())
    return [c for c in sorted(contract) if not _has(detected["caps"], c)]


def coverage_gate(label: str | None, cases: Iterable[dict]) -> list[str]:
    """Return a failure for each case that the label contract says must run.

    Each case is a dict with "case", "result", "message" and "needs" (a list or a
    comma-separated string of the MTL_NEEDS caps).
    """
    contract = LABEL_CONTRACT.get((label or "").lower(), frozenset())
    if not contract:
        return []
    out = []
    for c in cases:
        na = parse_na(c.get("message", ""))
        needs = _needs_list(c.get("needs"))
        res = c.get("result", "")
        if res in ("skipped", "n/a") and na and _has(contract, na[0]):
            out.append(
                f"{c['case']}: n/a for {na[0]}, which the {label} host must have"
            )
        elif needs and all(_has(contract, n) for n in needs) and res not in ENDED:
            out.append(
                f"{c['case']}: needs {','.join(needs)}, which the {label} host "
                f"must have, but ended {res or 'with no result'}"
            )
    return out


def missing(needs: str | Iterable[str] | None, caps: Iterable[str]) -> list[str]:
    """Return the needs (a list or a comma-separated string) that the caps lack."""
    caps = list(caps)
    return [n for n in _needs_list(needs) if not _has(caps, n)]


def select(cases: Iterable[dict], caps: Iterable[str]) -> tuple[list[str], list[str]]:
    """Split the cases by their static needs into (run, n/a) case names."""
    caps = list(caps)
    run, na = [], []
    for c in cases:
        (na if missing(c.get("needs"), caps) else run).append(c["case"])
    return run, na


def parse_na(text: str | None) -> tuple[str, str] | None:
    """Return (cap, detail) of a ``n/a: needs <cap>[: detail]`` skip, else None."""
    m = NA_RE.search(text or "")
    return (m.group(1), m.group(2) or "") if m else None


def parse_mark_line(line: str) -> dict:
    """Parse one ``KahawaiTest --list_marks`` line; "needs" becomes a list."""
    fields = line.rstrip("\r\n").split("\t")
    if len(fields) != len(MARK_FIELDS):
        raise ValueError(
            f"want {len(MARK_FIELDS)} tab fields, got {len(fields)}: {line!r}"
        )
    mark: dict = dict(zip(MARK_FIELDS, fields))
    mark["needs"] = _needs_list(mark["needs"])
    return mark


def main() -> int:
    print(json.dumps(detect(), indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
