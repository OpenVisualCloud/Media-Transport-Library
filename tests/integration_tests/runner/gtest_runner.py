#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
"""Pure-stdlib KahawaiTest integration runner with disjoint VF-pair parallelism."""

from __future__ import annotations

import argparse
import contextlib
import fnmatch
import itertools
import json
import os
import queue
import random
import re
import secrets
import signal
import socket
import subprocess  # nosec B404 # argv lists only, no shell
import sys
import tempfile
import threading
import time
import xml.etree.ElementTree as ET  # nosec B405 # parses local JUnit XML
from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path

import caps

REPO = Path(__file__).resolve().parents[3]
SYSFS = Path("/sys")
_MTL_NICCTL = REPO / "script/mtl_nicctl.sh"
NICCTL = _MTL_NICCTL if _MTL_NICCTL.is_file() else (REPO / "script/nicctl.sh")
ISOLATE = REPO / "tests/tools/isolate/isolate.sh"
BDF_RE = re.compile(r"^[0-9a-fA-F]{4}:[0-9a-fA-F]{2}:[0-9a-fA-F]{2}\.[0-7]$")
CFG_ERR = re.compile(
    r"EAL: Cannot use IOVA as|libmtl\.so: cannot open shared object file:"
    r"|EAL: Cannot set up DMA remapping, error 12|Cannot bind to driver vfio-pci"
    r"|mt_user_params_check\(\d+\), invalid ip"
)
NOCTX_ISO = (
    "st20p_default_timestamps st20p_user_pacing st20p_exact_user_pacing "
    "st30p_user_pacing vrx_margin rl_staged_overload"
).split()
NOCTX_ENV = {
    "NOCTX_REQUIRE_STRICT": "1",
    "MTL_ISOLATE": "require",
}
_KL = "St20p*-St20p.redundant*"
_F34 = "St3*:St4*-St30p.redundant*:St40p.redundant*"
_FRD = "St20p.redundant*:St30p.redundant*:St40p.redundant*"
_F_MODES = "NoCtxTest.init_mode_*"
_F_NOCTX_RL = (
    "NoCtxTest.st20p_rl_*:NoCtxTest.st20p_redundant_1080p59_s8_equal_vrx_margin"
)
_F_NOCTX = (
    "NoCtxTest.*-NoCtxTest.*_pf_*:NoCtxTest.init_mode_*:NoCtxTest.tx_queue_cnt_24"
    ":NoCtxTest.st20p_rl_*:NoCtxTest.st20p_redundant_1080p59_s8_equal_vrx_margin"
)

GROUPS = {
    "pr_core": "st2110_20 st2110_20p st2110_22 st2110_3x_4x tx_queue_cnt",
    "core_misc": "core_misc dma_cvt st20p_kernel_loopback redundant_stats",
    "init_modes": "init_modes",
    "noctx": "noctx noctx_rl noctx_pf",
}
# (name, filter, topo, flags)
# Execution modes (IOVA, pacing, RSS, queues, PTP, hdr_split, init flags) live
# inside self-contained NoCtxTest cases rather than CLI flag-wrapper profiles.
RUNS = (
    ("st2110_20", "St20_rx*:St20_tx*", "vf_pair", "smoke,dma,par,bw"),
    ("st2110_20p", "St20p*-St20p.redundant*", "vf_pair", "smoke,par,bw"),
    ("st2110_22", "St22*", "vf_pair", "smoke,par,bw"),
    ("st2110_3x_4x", _F34, "vf_pair", "smoke,par,bw"),
    ("tx_queue_cnt", "NoCtxTest.tx_queue_cnt_24", "vf_pair", "smoke,noctx"),
    ("core_misc", "Main*:Misc*:Sch*:TxUserTimestampSync*", "vf_pair", "par"),
    ("dma_cvt", "Dma*:Cvt*", "vf_pair", "dma,par"),
    ("st20p_kernel_loopback", _KL, "kernel_lo", "noroot,par"),
    ("redundant_stats", _FRD, "vf_quad", ""),
    ("init_modes", _F_MODES, "vf_pair", "noctx,par"),
    ("noctx", _F_NOCTX, "cross_pf_quad", "noctx,env"),
    ("noctx_rl", _F_NOCTX_RL, "cross_pf_quad", "noctx,env,rl_only_retry"),
    ("noctx_pf", "NoCtxTest.*_pf_*", "pf_pair", "noctx"),
)
# A case with one of these MTL_MARK checks runs alone; the others may run in parallel.
TIME_CHECKS = frozenset(("fps", "timing", "pacing"))
PHASED_TOPOS = ("vf_pair", "kernel_lo")
EXTRA_BATCH = 8
MARK_KEYS = ("mtl_api", "mtl_feature", "mtl_checks", "mtl_summary", "mtl_needs")
# They would run on PFs that the RL cases before them in the budget left shaped.
NON_RL_INIT_MODES = (
    "NoCtxTest.init_mode_pacing_tsc*",
    "NoCtxTest.init_mode_pacing_be*",
)


class HostFault(RuntimeError):
    pass


def _bdfs(raw: str | None) -> list[str]:
    out = [x for x in re.split(r"[\s,]+", (raw or "").strip()) if x]
    if any(not BDF_RE.match(b) for b in out):
        raise ValueError(f"Invalid PCI BDF in '{raw}'")
    return list(dict.fromkeys(out))


def _nicctl(sub: str, *args: str) -> None:
    cmd = ([] if os.geteuid() == 0 else ["sudo", "-E"]) + [str(NICCTL), sub, *args]
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=180)
    except subprocess.TimeoutExpired as exc:
        raise HostFault(f"nicctl.sh {sub} {' '.join(args)} timed out") from exc
    if r.stderr.strip():
        sys.stderr.write(r.stderr)
    if r.returncode != 0:
        raise HostFault(f"nicctl.sh {sub} {' '.join(args)} failed (rc={r.returncode})")


def _slot_sip(base_sip: str, slot: int) -> str:
    parts = base_sip.split(".")
    if len(parts) == 4 and all(p.isdigit() and 0 <= int(p) <= 255 for p in parts):
        if slot == 0:
            return base_sip
        oct2 = (int(parts[2]) + slot * 7) % 250 + 1
        return f"{parts[0]}.{parts[1]}.{oct2}.{parts[3]}"
    return f"192.168.{(slot * 7 + 10) % 250 + 1}.1"


def _expand_cpulist(raw: str) -> list[int]:
    cpus: list[int] = []
    for part in raw.strip().split(","):
        if not part:
            continue
        if "-" in part:
            lo, hi = part.split("-", 1)
            cpus.extend(range(int(lo), int(hi) + 1))
        else:
            cpus.append(int(part))
    return sorted(dict.fromkeys(cpus))


def _allowed_cpus() -> set[int] | None:
    allowed: set[int] | None = None
    if hasattr(os, "sched_getaffinity"):
        try:
            allowed = set(os.sched_getaffinity(0))
        except OSError:
            allowed = None
    online_p = Path("/sys/devices/system/cpu/online")
    if online_p.is_file():
        online = set(_expand_cpulist(online_p.read_text()))
        allowed = online if allowed is None else (allowed & online)
    return allowed


def _physical_cores(cpus: list[int]) -> list[int]:
    """Keep one logical CPU per physical core, excluding core 0 and its siblings."""
    allowed = _allowed_cpus()
    seen: set[int] = set()
    phys: list[int] = []
    for c in cpus:
        if c in seen:
            continue
        if allowed is not None and c not in allowed:
            continue
        sib_p = Path(f"/sys/devices/system/cpu/cpu{c}/topology/thread_siblings_list")
        sibs = _expand_cpulist(sib_p.read_text()) if sib_p.is_file() else [c]
        seen.update(sibs)
        if 0 in sibs:
            continue
        phys.append(c)
    return phys


def _partition_lcores(bdf: str, want_slots: int, min_per_slot: int = 6) -> list[str]:
    """Split the PCI device's NUMA physical cores into disjoint --lcores slices."""
    if want_slots <= 1:
        return [""]
    cpulist_p = Path("/sys/bus/pci/devices") / bdf / "local_cpulist"
    if not cpulist_p.is_file():
        return [""]
    cpus = _physical_cores(_expand_cpulist(cpulist_p.read_text()))
    slots = min(want_slots, len(cpus) // min_per_slot)
    if slots <= 1:
        return [""]
    per = len(cpus) // slots
    return [
        ",".join(str(c) for c in cpus[i * per : (i + 1) * per]) for i in range(slots)
    ]


def _pci_state(bdf: str) -> tuple[str, str]:
    dev = SYSFS / "bus/pci/devices" / bdf
    drv = (dev / "driver").resolve().name if (dev / "driver").exists() else ""
    ovr_p = dev / "driver_override"
    ovr = ovr_p.read_text().strip() if ovr_p.is_file() else ""
    return drv, "" if ovr == "(null)" else ovr


def _sysfs_write(path: Path, value: str) -> None:
    if os.geteuid() == 0:
        path.write_text(value, encoding="utf-8")
        return
    cmd = ["sudo", "-n", "tee", str(path)]
    subprocess.run(
        cmd, input=value, text=True, capture_output=True, check=True, timeout=30
    )


def _restore_pci(bdf: str, drv: str, override: str) -> None:
    """Give a BIND_PVFS device back the driver and driver_override it had."""
    dev = SYSFS / "bus/pci/devices" / bdf
    _sysfs_write(dev / "driver_override", override + "\n")
    if (dev / "driver").exists():
        _sysfs_write(dev / "driver/unbind", bdf)
    if drv:
        _sysfs_write(SYSFS / "bus/pci/drivers" / drv / "bind", bdf)


def _setup_ports(
    ports_arg: str | None, selected: list, created: list[str], bound: list[tuple]
) -> tuple[list[str], list[str], list[str], str]:
    def scan():
        by, pf_vfs, up_ice = {}, {}, []
        sysfs = Path("/sys/bus/pci/devices")
        for d in sorted(sysfs.iterdir()) if sysfs.is_dir() else ():
            cls = (d / "class").read_text().strip() if (d / "class").is_file() else ""
            if not BDF_RE.match(d.name) or not cls.startswith("0x0200"):
                continue
            drv = (d / "driver").resolve().name if (d / "driver").exists() else ""
            pf = (d / "physfn").resolve().name if (d / "physfn").exists() else ""
            dev = d / "device"
            did = dev.read_text().strip().lower() if dev.is_file() else ""
            by[d.name] = (drv, pf, did)
            if drv == "vfio-pci" and pf:
                pf_vfs.setdefault(pf, []).append(d.name)
            nets = sorted((d / "net").iterdir()) if (d / "net").is_dir() else []
            op = nets[0] / "operstate" if nets else None
            if not pf and drv == "ice" and op and op.is_file():
                if op.read_text().strip() == "up":
                    up_ice.append(d.name)
        return by, pf_vfs, up_ice

    pvf = _bdfs(os.environ.get("BIND_PVFS"))
    for bdf in pvf:
        bound.append((bdf, *_pci_state(bdf)))
        _nicctl("bind_pmd", bdf)
    by, pf_vfs, up_ice = scan()
    topos = {r[2] for r in selected}
    need = 4 if "vf_quad" in topos else (2 if "vf_pair" in topos else 0)
    noctx_p: list[str] = []

    if "cross_pf_quad" in topos and not ports_arg and len(pvf) < 4:
        # Pair only PFs on the same PCI card (same domain:bus:dev prefix, matching
        # legacy ${pf%.*}) so TX and RX never land on uncabled ports of different NICs.
        def _card(bdf: str) -> str:
            return bdf.rsplit(".", 1)[0]

        def _find_sibling_pair(pfs: list[str]) -> tuple[str, str] | None:
            by_card: dict[str, list[str]] = {}
            for p in sorted(pfs):
                by_card.setdefault(_card(p), []).append(p)
            for group in by_card.values():
                if len(group) >= 2:
                    return group[0], group[1]
            return None

        ready = [pf for pf, vfs in sorted(pf_vfs.items()) if len(vfs) >= 2]
        pair = _find_sibling_pair(ready)
        if pair is None:
            # Prefer a card that already has one ready PF plus an up sibling PF.
            cand_pool = list(dict.fromkeys([*ready, *up_ice]))
            cand_pair = _find_sibling_pair(cand_pool)
            if cand_pair is not None:
                for idx_p, pf in enumerate(cand_pair):
                    if pf not in ready and pf in up_ice:
                        created.append(pf)
                        _nicctl("create_tvf", pf, "6" if idx_p == 0 else "2")
                        ready.append(pf)
                if created:
                    by, pf_vfs, up_ice = scan()
                pair = _find_sibling_pair(
                    [p for p in cand_pair if len(pf_vfs.get(p, [])) >= 2]
                )
        if pair is not None:
            a, b = pf_vfs.get(pair[0], []), pf_vfs.get(pair[1], [])
            if len(a) >= 2 and len(b) >= 2:
                noctx_p = [a[0], b[0], a[1], b[1]]

    vf_p = (
        _bdfs(ports_arg) if ports_arg else pf_vfs.get(created[0], []) if created else []
    )
    if need and len(vf_p) < need:
        if ports_arg:
            raise HostFault(
                f"Need {need} ports from --ports, got {len(vf_p)} ({ports_arg})"
            )
        by_pf: dict[str, list[str]] = {}
        for bdf, (drv, pf, _) in sorted(by.items()):
            if drv == "vfio-pci":
                by_pf.setdefault(pf or "_", []).append(bdf)
        cands = [
            v for _, v in sorted(by_pf.items(), key=lambda kv: (-len(kv[1]), kv[0]))
        ]
        found = next((v for v in cands if len(v) >= need), [])
        vf_p = pvf if len(pvf) >= need else found
        avail_ice = [p for p in up_ice if p not in created and p not in pf_vfs]
        if len(vf_p) < need and not avail_ice:
            # Fall back to an up ice PF with fewer than `need` VFs (e.g. 2 VFs/PF).
            avail_ice = [
                p for p in up_ice if p not in created and len(pf_vfs.get(p, [])) < need
            ]
        if len(vf_p) < need and avail_ice:
            pf = avail_ice[0]
            if pf in pf_vfs:
                _nicctl("disable_vf", pf)
            created.append(pf)
            _nicctl("create_tvf", pf, "6")
            by, pf_vfs, _ = scan()
            vf_p = pf_vfs.get(created[-1], [])
        if len(vf_p) < need:
            raise HostFault(f"Need {need} vfio-pci ports, got {len(vf_p)}")

    noctx_p = noctx_p or (vf_p or pvf)[:4]
    if not pvf:
        pfs = (by[p][1] for p in [*vf_p, *noctx_p] if p in by and by[p][1])
        for pf in dict.fromkeys(pf for pf in pfs if pf not in created):
            _nicctl("vf_rss_lut", pf)
    if any(r[2] != "kernel_lo" for r in selected):
        hp = Path("/sys/kernel/mm/hugepages")
        hfs = [
            hp / s / "free_hugepages"
            for s in ("hugepages-2048kB", "hugepages-1048576kB")
        ]
        if sum(int(p.read_text()) for p in hfs if p.is_file()) == 0:
            raise HostFault("No free 2 MB or 1 GB hugepages on this host")
    nic = os.environ.get("MTL_NIC_LABEL", "")
    for p in [] if nic else (vf_p or noctx_p or pvf):
        pf_id = by.get(by.get(p, ("", "", ""))[1], ("", "", ""))[2]
        nic = caps.NIC_IDS.get(pf_id) or caps.NIC_IDS.get(
            by.get(p, ("", "", ""))[2], ""
        )
        if nic:
            break
    return vf_p, noctx_p, pvf, nic or "unknown"


def _sudo(root: bool, extra: dict[str, str]) -> list[str]:
    if not root or os.geteuid() == 0:
        return []
    path = f"PATH={os.environ.get('PATH', '')}"
    return ["sudo", "-E", "env", path, *[f"{k}={v}" for k, v in extra.items()]]


def _kill_proc_group(proc: subprocess.Popen, sig: int) -> None:
    """Signal a child process group, falling back to sudo kill when child ran as root."""
    try:
        os.killpg(proc.pid, sig)
    except ProcessLookupError:
        pass
    except PermissionError:
        if os.geteuid() != 0:
            subprocess.run(
                ["sudo", "-n", "kill", f"-{int(sig)}", "--", f"-{proc.pid}"],
                capture_output=True,
                timeout=10,
            )


def _run_cmd(
    cmd: list[str],
    env: dict[str, str],
    to_s: int,
    last_log: Path,
    log_fh,
    io_lock: threading.Lock,
    active_procs: set[subprocess.Popen] | None = None,
    state_lock: threading.Lock | None = None,
) -> tuple[int, str]:
    chunks: list[str] = []
    proc = subprocess.Popen(
        cmd,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        env=env,
        start_new_session=True,
    )
    if active_procs is not None and state_lock is not None:
        with state_lock:
            active_procs.add(proc)

    def _drain() -> None:
        assert proc.stdout is not None
        with last_log.open("w", encoding="utf-8", errors="replace") as lf:
            while True:
                raw = proc.stdout.readline()
                if not raw:
                    break
                text = raw.decode("utf-8", errors="replace")
                chunks.append(text)
                lf.write(text)
                lf.flush()
                with io_lock:
                    sys.stdout.write(text)
                    sys.stdout.flush()
                    log_fh.write(text)
                    log_fh.flush()
                    log_fh.flush()

    reader = threading.Thread(target=_drain, daemon=True)
    reader.start()
    try:
        rc = proc.wait(timeout=to_s)
    except subprocess.TimeoutExpired:
        for sig, ws in ((signal.SIGTERM, 15), (signal.SIGKILL, 5)):
            try:
                _kill_proc_group(proc, sig)
                proc.wait(timeout=ws)
                break
            except (ProcessLookupError, subprocess.TimeoutExpired):
                pass
        rc = 124
    finally:
        if active_procs is not None and state_lock is not None:
            with state_lock:
                active_procs.discard(proc)
        reader.join(timeout=5)
        if proc.stdout is not None:
            proc.stdout.close()
    return rc, "".join(chunks)


_GTEST_LINE_RE = re.compile(
    r"^\[\s*(RUN|OK|FAILED|SKIPPED)\s*\]\s+(\S+)(?:\s+\((\d+)\s*ms\))?"
)


def _extract_case_logs(txt: str, max_chars: int = 16384) -> dict[str, str]:
    """Extract full console output per test case between [ RUN ] and end markers."""
    logs: dict[str, str] = {}
    cur_case: str | None = None
    buf: list[str] = []
    for ln in txt.splitlines():
        m = _GTEST_LINE_RE.match(ln)
        if m:
            tag, case = m.group(1), m.group(2)
            if tag == "RUN":
                if cur_case is not None:
                    logs[cur_case] = "\n".join(buf)[-max_chars:]
                cur_case = case
                buf = [ln]
                continue
            if cur_case == case:
                buf.append(ln)
                logs[cur_case] = "\n".join(buf)[-max_chars:]
                cur_case = None
                buf = []
                continue
        if cur_case is not None:
            buf.append(ln)
    if cur_case is not None:
        logs[cur_case] = "\n".join(buf)[-max_chars:]
    return logs


def _recover_from_log(txt: str, ctx: dict[str, str], rc: int) -> list[dict]:
    """Recover completed and crashing test cases from console output when XML is absent."""
    case_logs = _extract_case_logs(txt)
    records: list[dict] = []
    running: str | None = None
    for ln in txt.splitlines():
        m = _GTEST_LINE_RE.match(ln)
        if not m:
            continue
        tag, case, dur = m.group(1), m.group(2), m.group(3)
        if tag == "RUN":
            running = case
        elif tag in ("OK", "FAILED", "SKIPPED"):
            res = {"OK": "passed", "FAILED": "failed", "SKIPPED": "skipped"}[tag]
            msg = case_logs.get(case, "") if res == "failed" else ""
            records.append(
                {
                    "case": case,
                    **ctx,
                    "result": res,
                    "duration_ms": float(dur or 0),
                    "message": msg,
                }
            )
            if running == case:
                running = None
    if running is not None:
        log = case_logs.get(running, "")
        msg = f"crashed or timed out (rc={rc})\n{log}".strip()
        records.append(
            {
                "case": running,
                **ctx,
                "result": "failed",
                "duration_ms": 0.0,
                "message": msg,
            }
        )
    return records


def _parse_xml(
    xml: Path, ctx: dict[str, str], case_logs: dict[str, str] | None = None
) -> list[dict]:
    if not xml.is_file():
        return []
    try:
        root = ET.parse(xml).getroot()  # nosec B314
    except (ET.ParseError, OSError):
        return []
    out = []
    for tc in root.iter("testcase"):
        cls, name = tc.attrib.get("classname", ""), tc.attrib.get("name", "")
        case = f"{cls}.{name}" if cls else name
        fail = tc.find("failure")
        fail = tc.find("error") if fail is None else fail
        skip = tc.find("skipped")
        status = tc.attrib.get("status", "")
        result_attr = tc.attrib.get("result", "")
        if fail is not None:
            res = "failed"
            xml_msg = (fail.attrib.get("message") or fail.text or "").strip()
            msg = (case_logs or {}).get(case) or xml_msg
        elif skip is not None or result_attr == "skipped":
            msg = (skip.attrib.get("message") if skip is not None else "") or ""
            res = "n/a" if caps.parse_na(msg) else "skipped"
        elif status == "notrun" or result_attr == "suppressed":
            is_dis = (
                cls.startswith("DISABLED_")
                or name.startswith("DISABLED_")
                or "/DISABLED_" in name
            )
            res = "skipped" if is_dis else "not_run"
            msg = "disabled" if is_dis else "not run (aborted)"
        else:
            res, msg = "passed", ""
        ms = round(float(tc.attrib.get("time", "0") or 0) * 1000, 1)
        props: dict[str, str] = {}
        for key in MARK_KEYS:
            if key in tc.attrib:
                props[key] = tc.attrib[key]
        props_el = tc.find("properties")
        if props_el is not None:
            for prop in props_el.findall("property"):
                pname = prop.attrib.get("name", "")
                if pname in MARK_KEYS:
                    props[pname] = prop.attrib.get("value", "")
        rec = {"case": case, **ctx, "result": res, "duration_ms": ms, "message": msg}
        if props:
            rec["marks"] = props
        out.append(rec)
    return out


def _list_cases(binary: Path, flt: str) -> list[str]:
    cmd = [str(binary), "--gtest_list_tests", f"--gtest_filter={flt}"]
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=30)
    if r.returncode != 0:
        raise RuntimeError(f"--gtest_list_tests failed (rc={r.returncode}) for '{flt}'")
    cases, suite = [], ""
    for ln in r.stdout.splitlines():
        ln = ln.split("#", 1)[0].rstrip()
        if ln and not ln.startswith(" ") and ln.endswith("."):
            suite = ln[:-1]
        elif ln.startswith("  ") and suite:
            name = ln.strip()
            if (
                suite.startswith("DISABLED_")
                or name.startswith("DISABLED_")
                or "/DISABLED_" in name
            ):
                continue
            cases.append(f"{suite}.{name}")
    return cases


def _marks(binary: Path) -> dict[str, dict] | None:
    """The --list_marks marks by case, or None when the binary gives none."""
    try:
        r = subprocess.run(
            [str(binary), "--list_marks"], capture_output=True, text=True, timeout=30
        )
        lines = r.stdout.splitlines() if r.returncode == 0 else None
        marks = [caps.parse_mark_line(ln) for ln in lines or () if ln.strip()]
    except (OSError, subprocess.TimeoutExpired, ValueError):
        return None
    return None if lines is None else {m["case"]: m for m in marks}


def _mark_props(mark: dict) -> dict[str, str]:
    keys = ("api", "feature", "checks", "summary")
    return {f"mtl_{k}": mark[k] for k in keys} | {"mtl_needs": ",".join(mark["needs"])}


def _feature_match(mark: dict | None, patterns: list[str]) -> bool:
    tags = mark["feature"].split(",") if mark else []
    return any(
        fnmatch.fnmatchcase(t.upper(), p.upper()) for t in tags for p in patterns
    )


def _narrow(binary: Path, runs: list, keep, keep_empty: bool) -> tuple[list, dict]:
    """Keep the cases of each run for which keep(case) is true; return the dropped ones."""
    out, dropped = [], {}
    for name, flt, topo, flags in runs:
        try:
            cases = _list_cases(binary, flt)
        except RuntimeError:
            cases = []
        kept = [c for c in cases if keep(c)]
        if kept == cases and (cases or keep_empty):
            out.append((name, flt, topo, flags))
            continue
        dropped[name] = [c for c in cases if c not in kept]
        if kept:
            out.append((name, ":".join(kept), topo, flags))
    return out, dropped


def _link_mbps(ports: list[str], nics: list[dict]) -> int | None:
    """The lowest link speed of the PFs of the ports, None if one is unknown."""
    by = {n["bdf"]: n for n in nics}
    speeds = []
    for port in ports:
        n = by.get(port)
        pf = by.get(n["pf"]) if n and n.get("pf") else n
        if not pf or not pf.get("speed_mbps"):
            return None
        speeds.append(pf["speed_mbps"])
    return min(speeds) if speeds else None


def _has_dma() -> bool:
    sysfs = Path("/sys/bus/pci/devices")
    for d in sorted(sysfs.iterdir()) if sysfs.is_dir() else ():
        cls, drv = d / "class", d / "driver"
        if cls.is_file() and cls.read_text().startswith("0x0880") and drv.exists():
            if drv.resolve().name == "vfio-pci":
                return True
    return False


def _commit_sha() -> str:
    if sha := os.environ.get("GITHUB_SHA"):
        return sha
    cmd = ["git", "-C", str(REPO), "rev-parse", "HEAD"]
    return subprocess.run(cmd, capture_output=True, text=True).stdout.strip() or "0"


def main(argv: list[str] | None = None) -> int:
    e = os.environ
    ap = argparse.ArgumentParser(description="MTL KahawaiTest integration runner.")
    add = ap.add_argument
    add("--ports", default=e.get("TEST_PORTS"))
    add("--group", choices=tuple(GROUPS), default=e.get("GTEST_GROUP") or None)
    add("--profile", default=None)
    add(
        "--feature",
        default=e.get("GTEST_FEATURE") or None,
        help="Comma list of fnmatch patterns; run only the cases with a matching "
        "MTL_MARK feature tag.",
    )
    add(
        "--tier",
        choices=("smoke", "nightly", "pr"),
        default="smoke" if e.get("NIGHTLY") == "0" else "nightly",
        help="smoke: the profiles of a pull request (pr is the old name); nightly: all.",
    )
    tmp = str(Path(tempfile.gettempdir()) / f"mtl_gtest_{os.getpid()}")
    add("--out-dir", default=e.get("GTEST_OUT_DIR") or e.get("TMP_FOLDER") or tmp)
    add("--retries", type=int, default=int(e.get("MAX_RETRIES", "2")))
    add("--timeout", type=int, default=int(e.get("TEST_CASE_TIMEOUT", "1800")))
    add(
        "--job-timeout",
        type=int,
        default=int(e.get("GTEST_JOB_TIMEOUT", "9900")),
        help="Overall wall-clock budget in seconds across all profiles and retries (default 9900s = 165m).",
    )
    add(
        "--jobs",
        type=int,
        default=int(e["GTEST_JOBS"]) if e.get("GTEST_JOBS") else None,
        help="Cap of the concurrent VF-pair workers (default: each free VF pair for "
        "the cases without a time check, 1 for the noctx profiles).",
    )
    add(
        "--max-skip-pct",
        type=float,
        default=float(e.get("GTEST_MAX_SKIP_PCT", "100")),
        help="Fail if skipped percentage exceeds this budget (default 100=warn only).",
    )
    add(
        "--exit-on-failure",
        action="store_true",
        default=e.get("EXIT_ON_FAILURE") == "1",
    )
    add("--binary", default=e.get("KAHAWAI_TEST_BINARY") or None)
    add("--p-sip", default=e.get("TEST_P_SIP") or f"192.168.{secrets.randbelow(200)}.1")
    add("--log-file", default=e.get("LOG_FILE") or None)
    a = ap.parse_args(argv)
    a.tier = "smoke" if a.tier == "pr" else a.tier
    if a.jobs is not None and a.jobs < 0:
        return print(f"Error: --jobs must be >= 0, got {a.jobs}", file=sys.stderr) or 2

    loc = REPO / ".local_install/mtl/bin/KahawaiTest"
    bld = REPO / "build/tests/KahawaiTest"
    if a.binary:
        binary = Path(a.binary)
    elif bld.is_file() and (
        not loc.is_file() or bld.stat().st_mtime >= loc.stat().st_mtime
    ):
        binary = bld
    else:
        binary = loc
    allowed = set(GROUPS[a.group].split()) if a.group else None
    selected = [
        r
        for r in RUNS
        if (a.tier == "nightly" or "smoke" in r[3].split(","))
        and (allowed is None or r[0] in allowed)
        and (not a.profile or re.search(a.profile, r[0]))
    ]
    if not selected:
        return print("Error: no profiles selected", file=sys.stderr) or 2
    budget_pool = [
        r
        for r in RUNS
        if a.tier == "smoke"
        and not (a.group or a.profile or a.feature)
        and "smoke" not in r[3].split(",")
        and r[2] in PHASED_TOPOS
        and ("dma" not in r[3].split(",") or _has_dma())
    ]
    budget_s = float(e.get("GTEST_TIME_BUDGET_S", "900"))
    setup_budget_s = float(e.get("GTEST_SETUP_BUDGET_S", "300"))
    if not binary.is_file():
        return print(f"Error: KahawaiTest not found at {binary}", file=sys.stderr) or 1
    marks = _marks(binary)
    patterns = [p.strip() for p in (a.feature or "").split(",") if p.strip()]
    if patterns:
        if marks is None:
            return print("Error: --feature needs --list_marks", file=sys.stderr) or 2
        wanted = {c for c, m in marks.items() if _feature_match(m, patterns)}
        selected = _narrow(binary, selected, wanted.__contains__, keep_empty=False)[0]
        if not selected:
            return (
                print(f"Error: no case has a feature {a.feature}", file=sys.stderr) or 2
            )
    needs = {c: m["needs"] for c, m in (marks or {}).items() if m["needs"]}

    out = Path(a.out_dir).resolve()
    (out / "junit").mkdir(parents=True, exist_ok=True)
    jsonl = out / "results.jsonl"
    jsonl.write_text("", encoding="utf-8")
    log_p = Path(a.log_file).resolve() if a.log_file else out / "gtest.log"
    log_p.parent.mkdir(parents=True, exist_ok=True)
    created, bound, records, done = [], [], [], set()
    io_lock = threading.Lock()
    state_lock = threading.Lock()
    dma_lock = threading.Lock()
    bw_lock = threading.Lock()
    klo_lock = threading.Lock()
    stop_ev = threading.Event()
    active_procs: set[subprocess.Popen] = set()
    sig_rc = [0]

    def last_log_path(tag: str = "") -> Path:
        if not tag:
            return out / "last.log"
        safe = re.sub(r"[^A-Za-z0-9_.-]+", "_", tag)
        return out / f"last_{safe}.log"

    def kill_active(sig: int, wait_s: float = 5.0) -> None:
        with state_lock:
            procs = list(active_procs)
        for p in procs:
            _kill_proc_group(p, sig)
        if wait_s <= 0 or not procs:
            return
        end = time.monotonic() + wait_s
        survivors: list[subprocess.Popen] = []
        for p in procs:
            rem = max(0.05, end - time.monotonic())
            try:
                p.wait(timeout=rem)
            except subprocess.TimeoutExpired:
                survivors.append(p)
        if sig != signal.SIGKILL and survivors:
            for p in survivors:
                _kill_proc_group(p, signal.SIGKILL)
            for p in survivors:
                try:
                    p.wait(timeout=5.0)
                except subprocess.TimeoutExpired:
                    pass

    def cleanup() -> None:
        saved, bound[:] = list(bound), []
        for dev in saved:
            try:
                _restore_pci(*dev)
            except (OSError, subprocess.SubprocessError) as exc:
                print(f"Warning: restore of {dev[0]} failed: {exc}", file=sys.stderr)
        batch, created[:] = list(created), []
        for bdf in batch:
            try:
                _nicctl("disable_vf", bdf)
            except HostFault as exc:
                print(f"Warning: {exc}", file=sys.stderr)

    def _sig(signum: int, _f) -> None:
        sig_rc[0] = 128 + signum
        stop_ev.set()
        kill_active(signal.SIGTERM)
        raise KeyboardInterrupt(f"signal {signum}")

    pi, pt = signal.signal(signal.SIGINT, _sig), signal.signal(signal.SIGTERM, _sig)
    host, t0, fault, failed = socket.gethostname(), time.monotonic(), "", False
    timed_out = [False]
    first_t: list[float] = []

    def mark_first_case() -> None:
        with state_lock:
            if not first_t:
                first_t.append(time.monotonic())

    def over_budget() -> bool:
        return bool(first_t) and time.monotonic() - first_t[0] >= budget_s

    deadline = t0 + max(1, a.job_timeout)
    label = e.get("MTL_NIC_LABEL", "")
    nic = label or "unknown"
    host_nics: list[dict] = []

    def link_env(ports) -> dict[str, str]:
        mbps = _link_mbps(list(ports), host_nics)
        return {"MTL_TEST_LINK_MBPS": str(mbps)} if mbps else {}

    def rem_timeout(want_s: int) -> int:
        rem = int(deadline - time.monotonic())
        if rem <= 0:
            timed_out[0] = True
            stop_ev.set()
            return 1
        return min(want_s, rem)

    noctx_to, delay = int(e.get("NOCTX_CASE_TIMEOUT", "2100")), int(
        e.get("RETRY_DELAY", "5")
    )

    def emit(
        ctx: dict[str, str],
        case: str,
        res: str,
        ms: float = 0.0,
        msg: str = "",
        extra_fields: dict | None = None,
    ) -> None:
        rec = {"case": case, **ctx, "result": res, "duration_ms": ms, "message": msg}
        if extra_fields:
            rec.update(extra_fields)
        with io_lock:
            records.append(rec)
            with jsonl.open("a", encoding="utf-8") as fh:
                fh.write(json.dumps(rec) + "\n")

    def emit_cases(ctx: dict[str, str], flt: str, res: str, msg: str) -> None:
        """One record per case of the filter, with its marks, so the gates see each."""
        try:
            cases = _list_cases(binary, flt)
        except RuntimeError:
            cases = []
        for c in cases or [f"{ctx['profile']}.*"]:
            mark = (marks or {}).get(c)
            extra = {"marks": _mark_props(mark)} if mark else None
            emit(ctx, c, res, msg=msg, extra_fields=extra)

    with log_p.open("w", encoding="utf-8", errors="replace") as log_fh:

        def tee(msg: str) -> None:
            with io_lock:
                sys.stdout.write(msg)
                log_fh.write(msg)
                log_fh.flush()

        def run_case(
            ctx,
            base,
            case,
            root,
            extra,
            to_s,
            start,
            first="",
            iso=False,
            rl_only_retry=False,
        ):
            safe = re.sub(r"[^A-Za-z0-9_.-]+", "_", case)
            sweep = [*_sudo(True, {}), str(ISOLATE), "--sweep"]
            sh = ("GTEST_TOTAL_SHARDS", "GTEST_SHARD_INDEX")
            env = {k: v for k, v in {**e, **extra}.items() if k not in sh}
            fin = {
                "case": case,
                **ctx,
                "result": "failed",
                "duration_ms": 0.0,
                "message": first,
                "attempts": start,
            }
            first_failure = first
            for att in range(start, max(1, a.retries) + 1):
                if stop_ev.is_set():
                    return {**fin, "result": "not_run", "message": "aborted"}
                if att > 1 and delay > 0:
                    if stop_ev.wait(delay):
                        return {**fin, "result": "not_run", "message": "aborted"}
                xml = out / "junit" / f"{ctx['profile']}_{safe}_try{att}.xml"
                xml.unlink(missing_ok=True)
                iso_p = [str(ISOLATE), "--"] if iso else []
                fa, xa = f"--gtest_filter={case}", f"--gtest_output=xml:{xml}"
                cmd = [*_sudo(root, extra), *iso_p, *base, fa, xa]
                if att > 1:
                    tee(f"  retrying {case} ({att}/{a.retries})\n")
                sweep_rc = 0
                if iso:
                    sweep_rc = subprocess.run(sweep, capture_output=True).returncode
                mark_first_case()
                rc, txt = _run_cmd(
                    cmd,
                    env,
                    rem_timeout(to_s),
                    last_log_path(f"{ctx['profile']}_{safe}"),
                    log_fh,
                    io_lock,
                    active_procs,
                    state_lock,
                )
                if iso:
                    post_rc = subprocess.run(sweep, capture_output=True).returncode
                    sweep_rc = sweep_rc or post_rc
                if stop_ev.is_set() and rc != 0:
                    return {**fin, "result": "not_run", "message": "aborted"}
                preamble = txt.split("[==========] Running", 1)[0]
                if rc != 0 and (m := CFG_ERR.search(preamble)):
                    raise HostFault(f"Config error in {case}: {m.group(0)}")
                case_logs = _extract_case_logs(txt)
                parsed = _parse_xml(xml, ctx, case_logs)
                st = "passed" if rc == 0 else "failed"
                cur = (
                    parsed[0]
                    if parsed
                    else {
                        **fin,
                        "result": st,
                        "message": (
                            "" if rc == 0 else (case_logs.get(case) or f"rc={rc}")
                        ),
                    }
                )
                cur["attempts"] = att
                if rc != 0 and cur["result"] in ("passed", "skipped", "n/a"):
                    cur = {
                        **cur,
                        "result": "failed",
                        "message": case_logs.get(case) or f"rc={rc}",
                    }
                if sweep_rc != 0 and cur["result"] in ("passed", "skipped", "n/a"):
                    cur = {
                        **cur,
                        "result": "failed",
                        "message": f"isolate.sh --sweep failed (rc={sweep_rc})",
                    }
                if cur["result"] in ("passed", "skipped", "n/a"):
                    if att > 1 and cur["result"] == "passed":
                        ms = f"Passed on retry {att}" + (
                            f"; first failure: {first_failure}" if first_failure else ""
                        )
                        tee(f"  FLAKY {case}: passed on attempt {att}/{a.retries}\n")
                        return {
                            **cur,
                            "result": "flaky",
                            "message": ms,
                            "first_failure": first_failure,
                            "attempts": att,
                        }
                    return cur
                if not first_failure:
                    first_failure = cur.get("message", "")
                fin = {**cur, "first_failure": first_failure}
                if rl_only_retry and "RL_INVALID" not in (cur.get("message") or txt):
                    break
            return fin

        def _rec_extras(r: dict) -> dict | None:
            ex = {
                k: r[k]
                for k in ("marks", "first_failure", "attempts")
                if k in r and r[k]
            }
            return ex or None

        def run_shared(
            name,
            flt,
            topo,
            flags,
            pair_ports,
            sip,
            lcores="",
            exec_mode="serial",
            part="",
        ):
            penv = dict(NOCTX_ENV) if "env" in flags else {}
            root = "noroot" not in flags
            ctx = {
                "profile": name,
                "nic": nic,
                "host": host,
                "execution_mode": exec_mode,
            }
            if "extra" in flags:
                ctx["budget_extra"] = True
            xml = out / "junit" / f"gtest_{name}{part}.xml"
            xml.unlink(missing_ok=True)
            if topo == "kernel_lo":
                pargs = ["--p_port", "kernel:lo", "--r_port", "kernel:lo"]
            elif topo == "vf_quad":
                pargs = ["--port_list", ",".join(pair_ports[:4])]
                penv |= link_env(pair_ports[:4])
            else:
                pargs = ["--p_port", pair_ports[0], "--r_port", pair_ports[1]]
                penv |= link_env(pair_ports[:2])
            base = [str(binary), f"--p_sip={sip}", *pargs]
            if lcores:
                base.append(f"--lcores={lcores}")
            xa, fa = f"--gtest_output=xml:{xml}", f"--gtest_filter={flt}"
            cmd = [*_sudo(root, penv), *base, xa, fa]
            lc_msg = f" lcores={lcores}" if lcores else ""
            tee(
                f"\n==> [{name}] topology={topo} ports={pair_ports}{lc_msg} filter={flt}\n"
            )
            mark_first_case()
            rc, txt = _run_cmd(
                cmd,
                {**e, **penv},
                rem_timeout(a.timeout),
                last_log_path(name + part),
                log_fh,
                io_lock,
                active_procs,
                state_lock,
            )
            case_logs = _extract_case_logs(txt)
            parsed = _parse_xml(xml, ctx, case_logs)
            if stop_ev.is_set() and rc != 0 and not parsed:
                emit(ctx, f"{name}.*", "not_run", msg="aborted")
                return False
            prof_failed = False
            if rc == 0 and not parsed:
                emit(
                    ctx,
                    f"{name}.__empty__",
                    "failed",
                    msg=f"filter '{flt}' matched 0 tests",
                )
                return True
            if rc != 0 and not parsed:
                preamble = txt.split("[==========] Running", 1)[0]
                if m := CFG_ERR.search(preamble):
                    raise HostFault(f"Config error in {name}: {m.group(0)}")
                recovered = _recover_from_log(txt, ctx, rc)
                if not recovered:
                    emit(
                        ctx,
                        f"{name}.__process__",
                        "failed",
                        msg=f"rc={rc} without XML",
                    )
                    return True
                seen_cases = set()
                for r in recovered:
                    seen_cases.add(r["case"])
                    if (
                        r["result"] == "failed"
                        and a.retries >= 2
                        and not stop_ev.is_set()
                    ):
                        r = run_case(
                            ctx, base, r["case"], root, penv, a.timeout, 2, r["message"]
                        )
                    emit(
                        ctx,
                        r["case"],
                        r["result"],
                        r["duration_ms"],
                        r["message"],
                        _rec_extras(r),
                    )
                    prof_failed = prof_failed or r["result"] in ("failed", "not_run")
                try:
                    all_cases = _list_cases(binary, flt)
                except RuntimeError:
                    all_cases = []
                remaining = [c for c in all_cases if c not in seen_cases]
                if remaining and not stop_ev.is_set():
                    rem_flt = ":".join(remaining)
                    if run_shared(
                        name,
                        rem_flt,
                        topo,
                        flags,
                        pair_ports,
                        sip,
                        lcores,
                        exec_mode,
                        part,
                    ):
                        prof_failed = True
                return prof_failed
            has_xml_fail = any(r["result"] in ("failed", "not_run") for r in parsed)
            for r in parsed:
                if r["result"] == "failed" and a.retries >= 2 and not stop_ev.is_set():
                    r = run_case(
                        ctx, base, r["case"], root, penv, a.timeout, 2, r["message"]
                    )
                emit(
                    ctx,
                    r["case"],
                    r["result"],
                    r["duration_ms"],
                    r["message"],
                    _rec_extras(r),
                )
                prof_failed = prof_failed or r["result"] in ("failed", "not_run")
            if rc != 0 and parsed and not has_xml_fail:
                emit(
                    ctx,
                    f"{name}.__process__",
                    "failed",
                    msg=f"process exited rc={rc}",
                )
                prof_failed = True
            return prof_failed

        try:
            vf_p, noctx_p, pf_p, nic = _setup_ports(a.ports, selected, created, bound)
            detected = caps.detect()
            host_nics.extend(detected["nics"])
            if label and (lacks := caps.setup_gate(label, detected)):
                raise HostFault(f"the {label} host lacks {', '.join(lacks)}")
            lacks_of = {c: caps.missing(n, detected["caps"]) for c, n in needs.items()}
            lacks_of = {c: m for c, m in lacks_of.items() if m}
            if lacks_of:

                def keep(case: str) -> bool:
                    return case not in lacks_of

                selected, na_cases = _narrow(binary, selected, keep, keep_empty=True)
                budget_pool = _narrow(binary, budget_pool, keep, keep_empty=True)[0]
                for name, cases in na_cases.items():
                    ctx = {"profile": name, "nic": nic, "host": host}
                    for c in cases:
                        msg = f"n/a: needs {lacks_of[c][0]}: MTL_NEEDS {','.join(needs[c])}"
                        emit(
                            ctx,
                            c,
                            "n/a",
                            msg=msg,
                            extra_fields={"marks": _mark_props(marks[c])},
                        )
            vf_pairs = [(vf_p[i], vf_p[i + 1]) for i in range(0, len(vf_p) - 1, 2)]
            jobs = 1 if a.jobs is None else a.jobs
            want_dpdk = (
                max(1, min(jobs, len(vf_pairs)))
                if jobs > 0
                else max(1, min(3, len(vf_pairs)))
            )
            want_free = max(1, min(a.jobs or len(vf_pairs), len(vf_pairs)))
            pair_pool: queue.Queue[tuple[int, tuple[str, str], str]] = queue.Queue()
            klo_lcores, exec_mode = "", "serial"

            def fill_pool(n: int, klo: bool) -> int:
                nonlocal pair_pool, klo_lcores
                lcs = (
                    _partition_lcores(vf_pairs[0][0], n + 1) if klo and vf_pairs else []
                )
                klo_lcores = lcs[n] if len(lcs) > n else ""
                if not klo_lcores:
                    lcs = _partition_lcores(vf_pairs[0][0], n) if vf_pairs else [""]
                n = max(1, min(n, len(lcs)))
                pair_pool = queue.Queue()
                for idx, pair in enumerate(vf_pairs[:n]):
                    pair_pool.put((idx, pair, lcs[idx] if idx < len(lcs) else ""))
                return n + (1 if klo_lcores else 0)

            n_free = fill_pool(want_free, False)

            def flag_set(flag_s: str) -> set[str]:
                return set(flag_s.split(",")) if flag_s else set()

            phased = [
                r
                for r in selected
                if r[2] in PHASED_TOPOS and "noctx" not in flag_set(r[3])
            ]
            par_runs = [r for r in selected if "par" in r[3].split(",")]
            ser_runs = [r for r in selected if "par" not in r[3].split(",")]
            par_runs = [r for r in par_runs if r not in phased]
            ser_runs = [r for r in ser_runs if r not in phased]
            timed = (
                None
                if marks is None
                else {
                    c
                    for c, m in marks.items()
                    if TIME_CHECKS & set(m["checks"].split(","))
                }
            )

            def split_cases(flt: str) -> tuple[list[str], list[str]] | None:
                try:
                    cases = _list_cases(binary, flt)
                except RuntimeError:
                    return None
                slow = [c for c in cases if timed is None or c in timed]
                return ([c for c in cases if c not in slow], slow) if cases else None

            # Cases with no time check run in parallel chunks; timed ones run alone.
            phase_a: list[tuple] = []
            phase_b: list[tuple] = []
            for name, flt, topo, flag_s in phased:
                flags, cases = flag_set(flag_s), split_cases(flt)
                if cases is None:
                    phase_b.append(("shared", name, flt, topo, flags, ""))
                    continue
                fast, slow = cases
                k = min(len(fast), n_free if topo == "vf_pair" else 1)
                for i in range(k):
                    arg = ":".join(fast[i::k])
                    phase_a.append(
                        ("shared", name, arg, topo, flags - {"bw"}, f"_p{i}")
                    )
                if slow:
                    phase_b.append(("shared", name, ":".join(slow), topo, flags, ""))

            tasks: list[tuple] = []
            noctx_par_names: set[str] = set()
            for name, flt, topo, flag_s in par_runs:
                flags = flag_set(flag_s)
                if "noctx" in flags:
                    cases = _list_cases(binary, flt)
                    if not cases:
                        ctx = {"profile": name, "nic": nic, "host": host}
                        emit(
                            ctx,
                            f"{name}.__empty__",
                            "failed",
                            msg=f"filter '{flt}' matched 0 cases",
                        )
                        failed = True
                        continue
                    # Run TSC pacing before RL on any VF pair (DPDK < 26.07.91).
                    cases.sort(key=lambda c: (0 if "tsc" in c else 1, c))
                    tee(f"\n==> [{name}] queuing {len(cases)} per-process cases\n")
                    noctx_par_names.add(name)
                    for c in cases:
                        c_flags = flags | ({"dma"} if "dma" in c else set())
                        tasks.append(("noctx_case", name, c, topo, c_flags, ""))
                else:
                    tasks.append(("shared", name, flt, topo, flags, ""))
            tasks.sort(
                key=lambda t: 0 if (t[0] == "noctx_case" and "tsc" in t[2]) else 1
            )
            emitted_noctx_cases: set[tuple[str, str]] = set()

            def _exec_task(task: tuple) -> tuple[str, bool]:
                kind, name, arg, topo, flags, part = task
                if stop_ev.is_set() or ("extra" in flags and over_budget()):
                    return name, False
                need_pair = topo == "vf_pair"
                need_dma = "dma" in flags
                need_bw = "bw" in flags
                slot_item = None
                try:
                    if need_pair:
                        slot_item = pair_pool.get()
                        slot_id, pair, lc = slot_item
                        sip = _slot_sip(a.p_sip, slot_id)
                    else:
                        pair, lc = ("kernel:lo", "kernel:lo"), klo_lcores
                        sip = _slot_sip(a.p_sip, 100)
                    if stop_ev.is_set():
                        return name, False
                    with contextlib.ExitStack() as stack:
                        if not need_pair:
                            stack.enter_context(klo_lock)
                        if need_bw:
                            stack.enter_context(bw_lock)
                        if need_dma:
                            stack.enter_context(dma_lock)
                        if stop_ev.is_set():
                            return name, False
                        if kind == "shared":
                            pf = run_shared(
                                name, arg, topo, flags, pair, sip, lc, exec_mode, part
                            )
                            with state_lock:
                                done.add(name)
                            return name, pf
                        ctx = {
                            "profile": name,
                            "nic": nic,
                            "host": host,
                            "execution_mode": exec_mode,
                        }
                        if "extra" in flags:
                            ctx["budget_extra"] = True
                        base = [
                            str(binary),
                            f"--p_sip={sip}",
                            f"--p_port={pair[0]}",
                            f"--r_port={pair[1]}",
                        ]
                        if lc:
                            base.append(f"--lcores={lc}")
                        r = run_case(
                            ctx, base, arg, True, link_env(pair), noctx_to, 1, iso=False
                        )
                        emit(
                            ctx,
                            r["case"],
                            r["result"],
                            r["duration_ms"],
                            r["message"],
                            _rec_extras(r),
                        )
                        with state_lock:
                            emitted_noctx_cases.add((name, arg))
                        return name, r["result"] in ("failed", "not_run")
                finally:
                    if slot_item is not None:
                        pair_pool.put(slot_item)

            def _run_task(task: tuple) -> None:
                nonlocal failed
                if _exec_task(task)[1]:
                    failed = True
                    if a.exit_on_failure:
                        stop_ev.set()

            def run_wave(wave: list[tuple], workers: int) -> None:
                nonlocal exec_mode
                if not wave or stop_ev.is_set():
                    return
                exec_mode = "parallel" if workers > 1 and len(wave) > 1 else "serial"
                if exec_mode == "parallel":
                    tee(
                        f"\n==> Parallel dispatch: {len(wave)} tasks, {workers} workers\n"
                    )
                with ThreadPoolExecutor(max_workers=workers) as ex:
                    futs = [ex.submit(_run_task, t) for t in wave]
                    try:
                        for fut in as_completed(futs):
                            fut.result()
                    except BaseException:
                        stop_ev.set()
                        kill_active(signal.SIGTERM)
                        for fut in futs:
                            fut.cancel()
                        # Record unstarted parallel noctx cases as not_run.
                        for k, nm, arg, *_ in tasks:
                            if (
                                k == "noctx_case"
                                and (nm, arg) not in emitted_noctx_cases
                            ):
                                emit(
                                    {"profile": nm, "nic": nic, "host": host},
                                    arg,
                                    "not_run",
                                    msg="aborted",
                                )
                                emitted_noctx_cases.add((nm, arg))
                        raise

            def has_klo(wave: list[tuple]) -> bool:
                return any(t[3] == "kernel_lo" for t in wave)

            # Non-RL pacing (TSC and BE) noctx cases first, so PF RL shapers never
            # throttle non-RL queues on sibling VFs.
            non_rl = [
                t
                for t in tasks
                if t[0] == "noctx_case" and ("tsc" in t[2] or "pacing_be" in t[2])
            ]
            run_wave(non_rl, fill_pool(want_dpdk, False))
            run_wave(phase_a, fill_pool(want_free, has_klo(phase_a)))
            rest = [t for t in tasks if t not in non_rl]
            run_wave(rest, fill_pool(want_dpdk, has_klo(rest)))
            done.update(noctx_par_names)
            run_wave(phase_b, fill_pool(1, False))
            for name, flt, topo, flag_s in ser_runs:
                if failed and a.exit_on_failure:
                    break
                flags = set(flag_s.split(",")) if flag_s else set()
                penv = dict(NOCTX_ENV) if "env" in flags else {}
                root = "noroot" not in flags
                ctx = {
                    "profile": name,
                    "nic": nic,
                    "host": host,
                    "execution_mode": "serial",
                }
                if "noctx" not in flags:
                    ports = vf_p[:4] if topo == "vf_quad" else vf_p[:2]
                    if run_shared(name, flt, topo, flags, ports, a.p_sip, "", "serial"):
                        failed = True
                else:
                    ports, need = (
                        (pf_p[:2], 2)
                        if topo == "pf_pair"
                        else (vf_p[:2], 2) if topo == "vf_pair" else (noctx_p[:4], 4)
                    )
                    if len(ports) < need:
                        if topo == "pf_pair":
                            tee(f"\n==> [{name}] not run (no PF ports)\n")
                            msg = "not run: no PF ports (set BIND_PVFS)"
                            emit_cases(ctx, flt, "not_run", msg)
                            done.add(name)
                            continue
                        raise HostFault(f"{name} needs {need} ports, got {len(ports)}")
                    pl = ",".join(ports)
                    base = [str(binary), f"--p_sip={a.p_sip}", f"--port_list={pl}"]
                    cases = _list_cases(binary, flt)
                    if not cases:
                        emit(
                            ctx,
                            f"{name}.__empty__",
                            "failed",
                            msg=f"filter '{flt}' matched 0 cases",
                        )
                        failed = True
                        done.add(name)
                        continue
                    tee(f"\n==> [{name}] {len(cases)} per-process cases on {pl}\n")
                    for c in cases:
                        wants_iso = any(sub in c for sub in NOCTX_ISO)
                        iso = wants_iso and ISOLATE.is_file()
                        if wants_iso and not iso:
                            if penv.get("MTL_ISOLATE") == "require":
                                emit(
                                    ctx,
                                    c,
                                    "failed",
                                    msg=f"{ISOLATE} missing with MTL_ISOLATE=require",
                                )
                                failed = True
                                if a.exit_on_failure:
                                    break
                                continue
                            tee(
                                f"Warning: {ISOLATE} not found; running {c} unconfined\n"
                            )
                        ie = {}
                        if iso:
                            ie = {
                                "MTL_ISOLATE_PORTS": ",".join(ports[0::2]),
                                "MTL_ISOLATE_MEM_PORTS": ",".join(ports[1::2]),
                            }
                        r = run_case(
                            ctx,
                            base,
                            c,
                            root,
                            {**penv, **ie, **link_env(ports)},
                            noctx_to,
                            1,
                            iso=iso,
                            rl_only_retry="rl_only_retry" in flags,
                        )
                        emit(
                            ctx,
                            r["case"],
                            r["result"],
                            r["duration_ms"],
                            r["message"],
                            _rec_extras(r),
                        )
                        if r["result"] in ("failed", "not_run"):
                            failed = True
                            if a.exit_on_failure:
                                break
                done.add(name)

            # PR tier: seeded extra batches until the test time reaches the budget.
            if (
                budget_pool
                and not (failed and a.exit_on_failure)
                and not stop_ev.is_set()
            ):
                seed = _commit_sha()
                rng = random.Random(seed)  # nosec B311 # Repeatable test order only
                batches: list[tuple[bool, tuple]] = []
                for name, flt, topo, flag_s in budget_pool:
                    flags = flag_set(flag_s) | {"extra"}
                    cases = split_cases(flt)
                    for slow, sel in zip((False, True), cases or ()):
                        sel = [
                            c
                            for c in sel
                            if not any(
                                fnmatch.fnmatchcase(c, p) for p in NON_RL_INIT_MODES
                            )
                        ]
                        rng.shuffle(sel)
                        if "noctx" in flags:
                            for c in sel:
                                cf = flags | ({"dma"} if "dma" in c else set())
                                batches.append(
                                    (slow, ("noctx_case", name, c, topo, cf, ""))
                                )
                            continue
                        f = flags if slow else flags - {"bw"}
                        for i in range(0, len(sel), EXTRA_BATCH):
                            arg = ":".join(sel[i : i + EXTRA_BATCH])
                            batches.append(
                                (
                                    slow,
                                    ("shared", name, arg, topo, f, f"_x{len(batches)}"),
                                )
                            )
                rng.shuffle(batches)
                tee(
                    f"\n==> Time budget {budget_s:.0f}s, seed {seed}: "
                    f"{len(batches)} extra batches\n"
                )
                for slow, grp in itertools.groupby(batches, key=lambda b: b[0]):
                    if over_budget():
                        break
                    wave = [t for _, t in grp]
                    if slow:
                        for t in wave:
                            run_wave([t], fill_pool(1, False))
                    else:
                        run_wave(wave, fill_pool(want_free, has_klo(wave)))

            if failed and a.exit_on_failure:
                seen = {(r["profile"], r["case"]) for r in records}
                for name, flt, *_ in selected:
                    if (name, f"{name}.*") in seen:
                        continue
                    try:
                        cases = _list_cases(binary, flt)
                    except RuntimeError:
                        cases = []
                    ctx = {"profile": name, "nic": nic, "host": host}
                    for c in cases:
                        if (name, c) not in seen:
                            emit(
                                ctx, c, "not_run", msg="not run: an earlier case failed"
                            )
        except KeyboardInterrupt:
            stop_ev.set()
            kill_active(signal.SIGTERM)
            if not sig_rc[0]:
                sig_rc[0] = 130
        except HostFault as exc:
            fault = str(exc)
            for name, *_ in selected:
                if name not in done:
                    ctx = {"profile": name, "nic": nic, "host": host}
                    emit(ctx, f"{name}.*", "not_run", msg=f"host_fault: {fault}")
        finally:
            cleanup()
            signal.signal(signal.SIGINT, pi)
            signal.signal(signal.SIGTERM, pt)
        if label and not fault:
            gaps = caps.coverage_gate(
                label, [{**r, "needs": needs.get(r["case"], [])} for r in records]
            )
            for gap in gaps:
                tee(f"\nError: coverage gate: {gap}\n")
            failed = failed or bool(gaps)
        keys = ("passed", "failed", "flaky", "skipped", "not_run", "n/a")
        cnt = {k: sum(1 for r in records if r["result"] == k) for k in keys}
        total = sum(cnt.values()) - cnt["n/a"]
        skip_pct = (100.0 * cnt["skipped"] / total) if total else 0.0
        el = round(time.monotonic() - t0, 1)
        if timed_out[0]:
            failed = True
            tee(
                f"\nError: job timeout ({a.job_timeout}s) expired before all tests finished\n"
            )
        if total and skip_pct > a.max_skip_pct:
            failed = True
            tee(
                f"\nError: skipped {cnt['skipped']}/{total} ({skip_pct:.1f}%) "
                f"exceeds --max-skip-pct={a.max_skip_pct:.1f}%\n"
            )
        setup_s = round((first_t[0] if first_t else time.monotonic()) - t0, 1)
        if setup_s > setup_budget_s:
            tee(
                f"\nWarning: runner setup took {setup_s}s, over the setup budget "
                f"GTEST_SETUP_BUDGET_S={setup_budget_s:.0f}s\n"
            )
        extra_cases = [r for r in records if r.get("budget_extra")]
        if extra_cases:
            tee(f"\nExtra cases of the time budget ({len(extra_cases)}):\n")
            for xc in extra_cases:
                tee(f"  - [{xc['profile']}] {xc['case']}: {xc['result']}\n")
        flaky_cases = [r for r in records if r["result"] == "flaky"]
        if flaky_cases:
            tee("\nFlaky cases (passed only on retry):\n")
            for fc in flaky_cases:
                tee(
                    f"  - [{fc.get('profile', '')}] {fc['case']} (attempts={fc.get('attempts', 2)})\n"
                )
        tee(
            f"\n=== GTEST SUMMARY ({host}/{nic}): {cnt} skip_pct={skip_pct:.1f}% "
            f"setup={setup_s}s elapsed={el}s ===\n"
        )
    if sig_rc[0]:
        return sig_rc[0]
    return 3 if fault else (1 if failed else 0)


if __name__ == "__main__":
    sys.exit(main())
