# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
"""The suite runs each command as the account, with no sudo."""

import os
import re
import subprocess  # nosec B404 # runs the commands of the engine with stub programs
from pathlib import Path, PurePosixPath

import pytest
from common.collect_platform_info import (
    _collect_hw_configuration,
    _collect_sw_configuration,
)
from common.host_setup import ensure_pf_up
from common.mtl_manager.mtlManager import MtlManager
from common.nicctl import Nicctl
from mtl_engine import dma
from mtl_engine.execute import kill_stale_processes
from mtl_engine.ramdisk import Ramdisk


class _ShellHost:
    """A host whose commands run in a local shell; ``log`` gets the stub calls."""

    name = "host"

    def __init__(self, tmp_path, root_runs="", stubs=None):
        self.log = tmp_path / "log"
        self.log.touch()
        self.cmds = []
        stubs = {
            "sudo": f'shift; echo "sudo $*" >>{self.log}',
            "pkill": f'echo "pkill $*" >>{self.log}',
            # pgrep -u 0 -x NAME: the processes that root runs
            "pgrep": f'[ "$4" = "{root_runs}" ]',
            "sleep": ":",
            **(stubs or {}),
        }
        for name, body in stubs.items():
            stub = tmp_path / name
            stub.write_text(f"#!/bin/sh\n{body}\n")
            stub.chmod(0o755)
        self._env = {**os.environ, "PATH": f"{tmp_path}:{os.environ['PATH']}"}
        self.connection = self

    def execute_command(self, cmd, **_):
        self.cmds.append(cmd)
        res = subprocess.run(  # nosec B602 # the commands of the engine
            cmd, shell=True, env=self._env, capture_output=True, text=True, check=False
        )
        res.return_code = res.returncode
        return res

    def start_process(self, cmd, **_):
        self.cmds.append(cmd)
        return type("Process", (), {"running": True, "pid": 1})()


# RxTxApp of a performance test runs as root.
@pytest.mark.parametrize("root_runs", ["", "RxTxApp"])
def test_kill_stale_processes_uses_sudo_only_for_a_process_of_root(tmp_path, root_runs):
    host = _ShellHost(tmp_path, root_runs)
    kill_stale_processes(host, names=["RxTxApp", "gst-launch-1.0"])
    log = host.log.read_text().splitlines()
    assert [line for line in log if not line.startswith("sudo")] == [
        f"pkill -{sig} -x {name}"
        for sig in ("INT", "TERM", "KILL")
        for name in ("RxTxApp", "gst-launch-1.0")
    ]
    assert [line for line in log if line.startswith("sudo")] == [
        f"sudo pkill -{sig} -x RxTxApp" for sig in ("INT", "TERM", "KILL") if root_runs
    ]


@pytest.mark.parametrize("writable", [True, False])
def test_mtl_manager_starts_only_where_the_account_can_make_its_socket(
    tmp_path, monkeypatch, writable
):
    run_dir = tmp_path / "imtl" if writable else "/nonexistent/imtl"
    monkeypatch.setattr("common.mtl_manager.mtlManager.RUN_DIR", str(run_dir))
    host = _ShellHost(tmp_path, stubs={"systemctl": "exit 3"})
    manager = MtlManager(host, mtl_path="/mtl")
    if writable:
        assert manager.start()
        assert host.cmds[-1].startswith("/mtl/")
    else:
        with pytest.raises(RuntimeError, match="cannot write /nonexistent/imtl"):
            manager.start()


def _nicctl(host):
    host.topology = type("Topology", (), {"extra_info": None})
    host.path = PurePosixPath
    return Nicctl("/mtl", host)


@pytest.mark.parametrize("usable", [True, False])
def test_vfio_node_that_the_account_cannot_open_is_an_error(
    tmp_path, monkeypatch, usable
):
    nicctl = _nicctl(_ShellHost(tmp_path))
    if usable:
        (tmp_path / "42").touch()
    monkeypatch.setattr(nicctl, "get_iommu_group", lambda vf: "42")
    monkeypatch.setattr("common.nicctl.VFIO_DIR", str(tmp_path))
    if usable:
        nicctl._check_vfio_access(["0000:af:01.0"])
    else:
        with pytest.raises(RuntimeError, match=f"cannot open {tmp_path}/42 on host"):
            nicctl._check_vfio_access(["0000:af:01.0"])


def test_rss_lut_of_reused_vfs_is_set_once_for_each_pf():
    vfs = "0000:af:01.0\n0000:af:01.1"
    host = _FakeHost({"list 0000": (vfs, 0), "iommu_group": ("/x/42", 0)})
    for pf in ("0000:af:00.0", "0000:af:00.0", "0000:af:00.1"):
        # Each test has its own Nicctl.
        assert _nicctl(host).create_vfs(pf, 2) == vfs.split()
    assert [cmd.split()[-1] for cmd in host.cmds if "vf_rss_lut" in cmd] == [
        "0000:af:00.0",
        "0000:af:00.1",
    ]


@pytest.mark.parametrize("rc", [0, 1])
def test_a_pci_rescan_that_the_account_cannot_do_is_an_error(rc):
    nicctl = _nicctl(_FakeHost({"rescan": ("", rc)}))
    if rc:
        with pytest.raises(RuntimeError, match="does not answer"):
            nicctl._force_pci_reset("0000:af:00.0")
    else:
        nicctl._force_pci_reset("0000:af:00.0")


def test_ramdisk_in_shm_needs_no_root(tmp_path, monkeypatch):
    monkeypatch.setattr("mtl_engine.ramdisk.SHM", str(tmp_path))
    host = _ShellHost(tmp_path)
    path = tmp_path / "me" / "media"
    path.mkdir(parents=True)
    (path / "left").touch()
    ramdisk = Ramdisk(host, str(path), 0)
    ramdisk.create()
    assert path.is_dir() and not list(path.iterdir())
    ramdisk.remove()
    assert not path.exists()
    with pytest.raises(RuntimeError, match="needs 1000000 GiB"):
        Ramdisk(host, str(path), 1000000).create()
    assert not path.exists()
    assert not host.log.read_text()


@pytest.mark.parametrize(
    "path", ["/dev/shm", "/dev/shm/", "/dev/shm/../etc", "/mnt/ramdisk/media"]
)
def test_ramdisk_refuses_a_directory_that_is_not_its_own(tmp_path, path):
    with pytest.raises(ValueError):
        Ramdisk(_ShellHost(tmp_path), path, 1)


class _FakeHost:
    """A host whose commands give the reply of the first key that they contain."""

    name = "host"

    def __init__(self, replies):
        self.replies, self.cmds, self.connection = replies, [], self

    def execute_command(self, cmd, **_):
        self.cmds.append(cmd)
        out, rc = next((r for key, r in self.replies.items() if key in cmd), ("", 0))
        return type("Result", (), {"stdout": out, "stderr": "no", "return_code": rc})()


@pytest.mark.parametrize("flags, up", [("0x1003", True), ("0x1002", False)])
def test_pf_is_set_up_only_when_down(flags, up):
    host = _FakeHost({"basename": ("eth0", 0), "flags": (flags, 0), "ip link": ("", 1)})
    if up:
        ensure_pf_up(host, "0000:af:00.0")
    else:
        with pytest.raises(RuntimeError, match="eth0 .* is down.*the host must"):
            ensure_pf_up(host, "0000:af:00.0")
    assert ("ip link set eth0 up" in host.cmds) is not up


def test_a_running_manager_service_is_an_error():
    host = _FakeHost({"is-active": ("", 0)})
    with pytest.raises(RuntimeError, match="mtl-manager.service runs on host"):
        MtlManager(host).start()


@pytest.mark.parametrize("closed_node, usable", [("", True), ("/dev/vfio/7", False)])
def test_dma_device_of_another_account_is_not_used(closed_node, usable):
    host = _FakeHost(
        {
            "node=": (closed_node, 0),
            "iommu_grp": ("", 0),
            "/driver": ("vfio-pci", 0),
        }
    )
    assert dma.bind_dma_to_vfio(host, "0000:6a:01.0") is usable
    assert not any("driver_override" in cmd for cmd in host.cmds)


@pytest.mark.parametrize(
    "driver, reason, writes",
    [
        ("idxd", "mtl_dma_setup.sh reset", False),
        ("none", "driver=none: no. The account needs write access", True),
    ],
)
def test_dma_bind_that_the_account_cannot_do_tells_why(caplog, driver, reason, writes):
    host = _FakeHost({"driver_override": ("", 1), "/driver": (driver, 0)})
    assert not dma.bind_dma_to_vfio(host, "0000:6a:01.0")
    assert any("driver_override" in cmd for cmd in host.cmds) is writes
    assert reason in " ".join(caplog.messages)


def test_platform_details_of_root_are_na():
    host = _FakeHost({"free -h": ("251Gi", 0)})
    hw = _collect_hw_configuration(host)
    assert hw["memory"] == "DIMMs N/A, 251GB"
    assert hw["tdp"] == "N/A"
    assert not any("dmidecode" in c or "turbostat" in c for c in host.cmds)


def test_software_details_need_no_sudo(tmp_path):
    host = _ShellHost(tmp_path)
    _collect_sw_configuration(host)
    assert "sudo" not in host.log.read_text()


# The performance tests run their apps as root, and execute.py stops them.
_PERF = (
    "mtl_engine/perf_compare/",
    "mtl_engine/wire_compliance.py",
    "mtl_engine/RxTxApp.py",
    "mtl_engine/execute.py",
)


def test_only_the_performance_tests_name_sudo():
    suite = Path(__file__).parents[2]
    files = [
        *suite.glob("conftest.py"),
        *(
            f
            for d in ("common", "create_pcap_file", "mtl_engine", "tests/single")
            for f in (suite / d).rglob("*.py")
        ),
    ]
    assert len(files) > 100
    assert [
        name
        for name in (str(f.relative_to(suite)) for f in files)
        if not name.startswith((*_PERF, "mtl_engine/tests/"))
        and re.search(r"\bsudo\b", (suite / name).read_text())
    ] == []
