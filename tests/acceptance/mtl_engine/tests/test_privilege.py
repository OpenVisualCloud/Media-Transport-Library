# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
"""An account that owns its devices runs the suite with no sudo."""

import os
import subprocess  # nosec B404 # runs the commands of the engine with stub programs
from pathlib import Path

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
from mtl_engine.root_steps import pkill_cmd, root_unless


class _ShellHost:
    """A host whose commands run in a local shell; ``log`` gets the stub calls."""

    name = "host"

    def __init__(self, tmp_path, root_runs=""):
        self.log = tmp_path / "log"
        self.log.touch()
        self.cmds = []
        stubs = {
            "sudo": f'echo "sudo $*" >>{self.log}',
            "pkill": f'echo "pkill $*" >>{self.log}',
            # pgrep -u 0 -x NAME: the processes that root runs
            "pgrep": f'[ "$4" = "{root_runs}" ]',
            "sleep": ":",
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


@pytest.mark.parametrize("root_runs, sudo_calls", [("", 0), ("RxTxApp", 1)])
def test_pkill_uses_sudo_only_for_a_process_of_root(tmp_path, root_runs, sudo_calls):
    host = _ShellHost(tmp_path, root_runs)
    host.execute_command(pkill_cmd("TERM", "RxTxApp"))
    log = host.log.read_text().splitlines()
    assert log[0] == "pkill -TERM -x RxTxApp"
    assert log[1:] == ["sudo pkill -TERM -x RxTxApp"] * sudo_calls


def test_kill_stale_processes_signals_each_name_with_no_sudo(tmp_path):
    host = _ShellHost(tmp_path)
    kill_stale_processes(host, names=["RxTxApp", "gst-launch-1.0"])
    assert host.log.read_text().splitlines() == [
        f"pkill -{sig} -x {name}"
        for sig in ("INT", "TERM", "KILL")
        for name in ("RxTxApp", "gst-launch-1.0")
    ]


def test_sudo_only_when_the_account_lacks_the_right(tmp_path):
    host = _ShellHost(tmp_path)
    assert root_unless(host, f"-w {tmp_path}", "phc2sys -m") == "phc2sys -m"
    if os.geteuid():  # root needs no sudo for anything
        assert root_unless(host, "-w /nonexistent", "phc2sys") == "sudo phc2sys"


@pytest.mark.parametrize("prefix", ["", "sudo "])
def test_mtl_manager_starts_with_the_prefix_of_the_account(
    tmp_path, monkeypatch, prefix
):
    monkeypatch.setattr(
        "common.mtl_manager.mtlManager.root_unless",
        lambda host, test, command: prefix + command,
    )
    host = _ShellHost(tmp_path)
    assert MtlManager(host, mtl_path="/mtl").start()
    assert host.cmds[-1].startswith(f"{prefix}/mtl/")


@pytest.mark.parametrize("usable", [True, False])
def test_vfio_node_gets_a_new_owner_only_when_unusable(tmp_path, monkeypatch, usable):
    host = _ShellHost(tmp_path)
    node = tmp_path / "42"
    if usable:
        node.touch()
    nicctl = object.__new__(Nicctl)
    nicctl.connection, nicctl._vfio_granted, nicctl._remote_user = host, set(), "me"
    monkeypatch.setattr(nicctl, "get_iommu_group", lambda vf: "42")
    monkeypatch.setattr("common.nicctl.VFIO_DIR", str(tmp_path))
    nicctl.grant_vfio_access(["0000:af:01.0"])
    assert host.log.read_text().splitlines() == (
        [] if usable else [f"sudo chown me {node}", f"sudo chmod 0600 {node}"]
    )


def test_ramdisk_in_shm_needs_no_root(tmp_path, monkeypatch):
    monkeypatch.setattr("mtl_engine.ramdisk.SHM", str(tmp_path))
    host = _ShellHost(tmp_path)
    path = tmp_path / "me" / "media"
    path.mkdir(parents=True)
    (path / "left").touch()
    ramdisk = Ramdisk(host, str(path), 0)
    ramdisk.mount()
    assert path.is_dir() and not list(path.iterdir())
    ramdisk.unmount()
    assert not path.exists()
    with pytest.raises(RuntimeError, match="needs 1000000 GiB"):
        Ramdisk(host, str(path), 1000000).mount()
    assert not path.exists()
    assert not host.log.read_text()


@pytest.mark.parametrize("path", ["/dev/shm", "/dev/shm/", "/dev/shm/../etc", "/tmp/a"])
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
    host = _FakeHost({"basename": ("eth0", 0), "flags": (flags, 0), "sudo": ("", 1)})
    if up:
        ensure_pf_up(host, "0000:af:00.0")
    else:
        with pytest.raises(RuntimeError, match="eth0 .* is down.*the host must"):
            ensure_pf_up(host, "0000:af:00.0")
    assert ("sudo ip link set eth0 up" in host.cmds) is not up


def test_a_running_manager_service_that_nobody_can_stop_is_an_error():
    host = _FakeHost({"is-active": ("", 0), "sudo": ("", 1)})
    with pytest.raises(RuntimeError, match="mtl-manager.service runs on host"):
        MtlManager(host).start()


def test_dma_device_on_vfio_needs_no_root():
    host = _FakeHost({"iommu_group": ("", 0), "/driver": ("vfio-pci", 0)})
    assert dma.bind_dma_to_vfio(host, "0000:6a:01.0")
    assert not any("sudo" in cmd for cmd in host.cmds)


def test_dma_bind_without_root_changes_no_module(caplog):
    host = _FakeHost({"/driver": ("idxd", 0), "sudo": ("", 1)})
    assert not dma.bind_dma_to_vfio(host, "0000:6a:01.0")
    assert not any("modprobe" in cmd or "tee" in cmd for cmd in host.cmds)
    assert "mtl_dma_setup.sh reset" in " ".join(caplog.messages)


@pytest.mark.parametrize(
    "uid, memory", [("0", "DDR5, 251GB"), ("", "DIMMs N/A, 251GB")]
)
def test_platform_details_of_root_are_na_without_root(uid, memory):
    host = _FakeHost(
        {
            "id -u": (uid, 0),
            "'Type:'": ("DDR5", 0),
            "free -h": ("251Gi", 0),
            "turbostat": ("180.5", 0),
        }
    )
    hw = _collect_hw_configuration(host)
    assert hw["memory"] == memory
    assert hw["tdp"] == ("180.5 W" if uid else "N/A")
    assert uid or not any("dmidecode" in c or "turbostat" in c for c in host.cmds)


def test_bios_version_needs_no_sudo(tmp_path):
    host = _ShellHost(tmp_path)
    _collect_sw_configuration(host)
    assert "sudo" not in host.log.read_text()


# The files of the performance tests, which run as root on their own hosts.
_PERF = (
    "mtl_engine/perf_compare/",
    "mtl_engine/wire_compliance.py",
    "mtl_engine/RxTxApp.py",
)


def test_only_root_steps_names_sudo():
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
        if not name.startswith(
            (*_PERF, "mtl_engine/tests/", "mtl_engine/root_steps.py")
        )
        and "sudo" in (suite / name).read_text()
    ] == []
