# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
"""Fixtures of the NMOS e2e tests: the compose environment of ../env and its nodes.

The host runs pytest and Docker; the tests reach the containers over the internal
networks, and read the files of the nodes from the run directory (NMOS_RUN).
"""

import os
import re
import shutil
import subprocess  # nosec B404 # runs docker compose with fixed arguments
import tempfile
from pathlib import Path

import pytest
from nmos_e2e import Nmos, Wire, wait_for

ENV_DIR = Path(__file__).resolve().parent.parent / "env"
# DPDK --in-memory: the nodes took 378 MiB of 2 MiB pages at the most (tx, rx, rxu
# and dut, test_fuzz.py). Five run at once in test_clock.py. A node takes a whole
# page of a larger size.
HUGEPAGES_MIN = 512 << 20
# from up to the ready mark of a node: 5 s at the most measured on 4 CPUs (an ASan
# build); the bound is for a node that never gets ready
READY_S = 60


def free_hugepages():
    total = 0
    for d in Path("/sys/kernel/mm/hugepages").glob("hugepages-*kB"):
        size_kb = int(d.name.split("-")[1][:-2])
        total += int((d / "free_hugepages").read_text()) * size_kb << 10
    return total


def cpus():
    """Four CPUs: NMOS_CPUS (a comma list), else the first four this process may use."""
    given = os.environ.get("NMOS_CPUS")
    cpu_list = (
        [int(c) for c in given.split(",")] if given else sorted(os.sched_getaffinity(0))
    )
    if len(cpu_list) < 4:
        pytest.exit(f"the nmos e2e tests need 4 CPUs, have {cpu_list}", returncode=1)
    return cpu_list[:4]


class Compose:
    def __init__(self, run_dir: Path):
        self.run = run_dir
        self.env = dict(os.environ, NMOS_RUN=str(run_dir))
        for i, c in enumerate(cpus()):
            self.env[f"NMOS_C{i}"] = str(c)
        self.cmd = ["docker", "compose", "-f", str(ENV_DIR / "compose.yaml")]
        self.cmd += ["--profile", "e2e", "--profile", "amwa"]
        self.started_by = {}

    def __call__(self, *args, check=True, timeout=180):
        r = subprocess.run(
            self.cmd + list(args),
            env=self.env,
            timeout=timeout,
            capture_output=True,
            text=True,
        )
        assert not check or r.returncode == 0, f"{args}: {r.returncode}\n{r.stderr}"
        return r

    def exec(self, service, *cmd, detach=False, check=True, timeout=600):
        return self(
            "exec",
            *(["-d"] if detach else []),
            "-T",
            service,
            *cmd,
            check=check,
            timeout=timeout,
        )

    def start(self, *nodes):
        for n in nodes:
            (self.run / f"{n}.ready").unlink(missing_ok=True)
            self.keep_log(n)
        self("up", "-d", *nodes)
        for n in nodes:
            ok = wait_for(lambda: (self.run / f"{n}.ready").exists(), READY_S)
            assert ok, f"{n} not ready in {READY_S} s:\n{self.tail(n)}"

    def keep_log(self, node):
        """A node that starts again writes a new log: keep the one of its run before as
        <node>.<the test module that started that run>.log"""
        log, before = self.run / f"{node}.log", self.started_by.get(node)
        if before and log.exists():
            dest, k = self.run / f"{node}.{before}.log", 2
            while dest.exists():
                dest, k = self.run / f"{node}.{before}.{k}.log", k + 1
            log.rename(dest)
        test = os.environ.get("PYTEST_CURRENT_TEST", "")
        self.started_by[node] = Path(test.split("::")[0]).stem or "pytest"

    def stop(self, *services):
        self("stop", "-t", "20", *services)

    def exit_code(self, service):
        out = self("ps", "-a", "--format", "{{.ExitCode}}", service).stdout.split()
        return int(out[0]) if out else None

    def stop_clean(self, node):
        """stop node: it exits 0, with no sanitizer report in its log"""
        self.stop(node)
        log = (self.run / f"{node}.log").read_text(errors="replace")
        assert self.exit_code(node) == 0, log[-4000:]
        report = re.search(r"^.*ERROR: \w+Sanitizer", log, re.M)
        assert report is None, log[report.start() :][:4000] if report else ""

    def tail(self, node, lines=30):
        try:
            return "\n".join(
                (self.run / f"{node}.log")
                .read_text(errors="replace")
                .splitlines()[-lines:]
            )
        except OSError:
            return "(no log)"


@pytest.fixture(scope="session")
def run_dir():
    given = os.environ.get("NMOS_RUN")
    path = Path(given) if given else Path(tempfile.mkdtemp(prefix="mtl-nmos-"))
    path.mkdir(parents=True, exist_ok=True)
    (path / "amwa").mkdir(exist_ok=True)
    yield path
    if not given:
        shutil.rmtree(path, ignore_errors=True)


@pytest.fixture(scope="session")
def compose(run_dir):
    if free_hugepages() < HUGEPAGES_MIN:
        pytest.exit(
            f"free hugepages: {free_hugepages() >> 20} MiB, the tests need {HUGEPAGES_MIN >> 20} MiB",
            returncode=1,
        )
    c = Compose(run_dir)
    c("up", "-d", "registry")
    yield c
    c("down", "-v", "--remove-orphans", "-t", "20", check=False)


@pytest.fixture(scope="session")
def nmos(run_dir):
    return Nmos(run_dir)


@pytest.fixture(scope="session")
def e2e_nodes(compose, nmos):
    """tx and rx in the media namespace, rxu on red: started once, stopped at the end."""
    compose.start("tx", "rx", "rxu")
    assert wait_for(
        lambda: all(
            nmos.in_registry("nodes", f"nmos-{n}") for n in ("tx", "rx", "rxu")
        ),
        30,
    ), "the nodes did not register"
    yield compose
    compose.stop("tx", "rx", "rxu", "media")


@pytest.fixture
def wire(e2e_nodes, run_dir):
    """A capture of red and blue in the media namespace, for one test."""
    addrs = e2e_nodes.exec("media", "ip", "-o", "-4", "addr", "show").stdout
    ifs = {}
    for ln in addrs.splitlines():
        w = ln.split()
        for leg, net in (("red", "198.18.10."), ("blue", "198.18.20.")):
            if w[3].startswith(net):
                ifs[leg] = w[1]
    for ext in ("udp", "igmp", "arp", "pid"):
        (run_dir / f"wire.{ext}").unlink(missing_ok=True)
    e2e_nodes.exec(
        "media",
        "sh",
        "-c",
        'echo $$ >/run/nmos/wire.pid && exec /opt/nmos/hooks/wirecap "$@"',
        "wirecap",
        "/run/nmos/wire",
        ifs["red"],
        ifs["blue"],
        detach=True,
    )
    udp, pid = run_dir / "wire.udp", run_dir / "wire.pid"
    assert wait_for(udp.exists, 5), "wirecap did not start"
    # wirecap writes rows only once all its sockets are bound, and tx sends
    assert wait_for(lambda: udp.stat().st_size > 0, 5, 0.02), "wirecap captures nothing"
    yield Wire(run_dir / "wire", ifs)
    e2e_nodes.exec("media", "kill", "-TERM", pid.read_text().strip(), check=False)


@pytest.fixture
def fail_apply(run_dir):
    """fail_apply("rx1 apply"): each activation of rx1 fails after it called MTL,
    until fail_apply(None) (failure injection of the hooks build, see
    src/binding/mtl_binding.cpp)."""
    path = run_dir / "fail_apply"

    def arm(line):
        if line is None:
            path.unlink(missing_ok=True)
        else:
            path.write_text(line + "\n")

    yield arm
    path.unlink(missing_ok=True)
