# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation

import logging
import re

from mtl_engine.dma import (
    _prepare_idxd_for_unbind,
    _sysfs_bind_vfio,
    bind_dma_to_vfio,
    setup_host_dma,
)


class _CmdResult:
    def __init__(self, stdout: str = "", return_code: int = 0):
        self.stdout = stdout
        self.stderr = ""
        self.return_code = return_code


class _FakeConn:
    """Simulated SSH connection that tracks driver state and recorded commands."""

    def __init__(
        self,
        drivers: dict[str, str],
        *,
        idxd_loaded: bool = False,
        disable_denylist: str = "Y",
        unbind_rc: str = "0",
        iommu_blockers: str = "",
        lspci_output: str = "",
        numa_nodes: dict[str, int] | None = None,
    ):
        self.drivers = dict(drivers)
        self.idxd_loaded = idxd_loaded
        self.disable_denylist = disable_denylist
        self.unbind_rc = unbind_rc
        self.iommu_blockers = iommu_blockers
        self.lspci_output = lspci_output
        self.numa_nodes = dict(numa_nodes or {})
        self.cmds: list[str] = []

    def execute_command(self, cmd: str, **_kwargs) -> _CmdResult:
        self.cmds.append(cmd)

        if "lsmod | grep -q '^idxd '" in cmd and "modprobe -r" not in cmd:
            return _CmdResult("loaded\n" if self.idxd_loaded else "not_loaded\n")

        if "modprobe -r idxd" in cmd:
            return _CmdResult("still_loaded\n")

        if "/sys/module/vfio_pci/parameters/disable_denylist" in cmd:
            return _CmdResult(f"{self.disable_denylist}\n")

        if "modprobe vfio-pci disable_denylist=1" in cmd:
            self.disable_denylist = "Y"
            return _CmdResult("")

        if "lspci -Dn -d" in cmd:
            return _CmdResult(self.lspci_output)

        numa_match = re.search(r"/sys/bus/pci/devices/([^/]+)/numa_node", cmd)
        if numa_match:
            bdf = numa_match.group(1)
            return _CmdResult(f"{self.numa_nodes.get(bdf, 0)}\n")

        if "iommu_group" in cmd:
            return _CmdResult(self.iommu_blockers)

        drv_match = re.search(r"readlink /sys/bus/pci/devices/([^/]+)/driver\b", cmd)
        if drv_match:
            bdf = drv_match.group(1)
            return _CmdResult(f"{self.drivers.get(bdf, 'none')}\n")

        if "/driver_override" in cmd:
            return _CmdResult("0\n")

        unbind_match = re.search(r"/sys/bus/pci/devices/([^/]+)/driver/unbind", cmd)
        if unbind_match:
            bdf = unbind_match.group(1)
            if self.unbind_rc == "0":
                self.drivers[bdf] = "none"
            return _CmdResult(f"{self.unbind_rc}\n")

        bind_match = re.search(
            r"echo\s+(\S+)\s+\|\s+sudo tee /sys/bus/pci/drivers/vfio-pci/bind",
            cmd,
        )
        if bind_match:
            bdf = bind_match.group(1)
            if self.drivers.get(bdf, "none") == "none":
                self.drivers[bdf] = "vfio-pci"
            return _CmdResult("")

        return _CmdResult("")


def _fake_host(conn: _FakeConn, name: str = "mtl-runner-2"):
    return type("Host", (), {"name": name, "connection": conn})()


def _assert_no_idxd_unbind(cmds: list[str]) -> None:
    for cmd in cmds:
        assert "/sys/bus/dsa/drivers/" not in cmd, f"Unsafe DSA bus unbind: {cmd}"
        assert "modprobe -r idxd" not in cmd, f"Unsafe idxd module removal: {cmd}"
        assert "modprobe -r iaa_crypto" not in cmd, f"Unsafe iaa_crypto removal: {cmd}"
        assert "modprobe -r idxd_bus" not in cmd, f"Unsafe idxd_bus removal: {cmd}"
        assert "/driver/unbind" not in cmd, f"Unsafe PCI unbind on idxd: {cmd}"
        assert "dpdk-devbind.py -b" not in cmd, f"Unsafe dpdk-devbind on idxd: {cmd}"


def test_prepare_idxd_skips_unbind_and_rmmod_when_idxd_is_loaded(caplog):
    conn = _FakeConn({}, idxd_loaded=True, disable_denylist="N")
    host = _fake_host(conn)

    with caplog.at_level(logging.WARNING):
        ready = _prepare_idxd_for_unbind(host)

    assert ready is False
    _assert_no_idxd_unbind(conn.cmds)
    assert any("/etc/modprobe.d/blacklist-idxd.conf" in c for c in conn.cmds)
    assert any("/etc/modprobe.d/vfio-pci-denylist.conf" in c for c in conn.cmds)
    assert any("modprobe vfio-pci disable_denylist=1" in c for c in conn.cmds)
    assert "blacklist-idxd.conf" in "\n".join(caplog.messages)
    assert "reboot" in "\n".join(caplog.messages).lower()


def test_prepare_idxd_returns_true_when_idxd_is_not_loaded():
    conn = _FakeConn({}, idxd_loaded=False, disable_denylist="Y")
    host = _fake_host(conn)

    ready = _prepare_idxd_for_unbind(host)

    assert ready is True
    _assert_no_idxd_unbind(conn.cmds)
    assert not any("modprobe -r vfio_pci" in c for c in conn.cmds)


def test_sysfs_bind_vfio_refuses_device_bound_to_idxd(caplog):
    bdf = "0000:6a:01.0"
    conn = _FakeConn({bdf: "idxd"}, idxd_loaded=True)
    host = _fake_host(conn)

    with caplog.at_level(logging.ERROR):
        bound = _sysfs_bind_vfio(host, bdf)

    assert bound is False
    _assert_no_idxd_unbind(conn.cmds)
    assert not any("driver_override" in c for c in conn.cmds)
    assert not any("/vfio-pci/bind" in c for c in conn.cmds)
    assert "blacklist-idxd.conf" in "\n".join(caplog.messages)
    assert "reboot" in "\n".join(caplog.messages).lower()


def test_bind_dma_to_vfio_refuses_idxd_without_unbind_or_devbind(caplog):
    bdf = "0000:6a:01.0"
    conn = _FakeConn({bdf: "idxd"}, idxd_loaded=True, disable_denylist="Y")
    host = _fake_host(conn)

    with caplog.at_level(logging.ERROR):
        bound = bind_dma_to_vfio(host, bdf)

    assert bound is False
    _assert_no_idxd_unbind(conn.cmds)
    assert any("/etc/modprobe.d/blacklist-idxd.conf" in c for c in conn.cmds)
    assert "blacklist-idxd.conf" in "\n".join(caplog.messages)
    assert "reboot" in "\n".join(caplog.messages).lower()


def test_bind_dma_to_vfio_binds_unbound_dsa_device():
    bdf = "0000:6a:01.0"
    conn = _FakeConn({bdf: "none"}, idxd_loaded=False, disable_denylist="Y")
    host = _fake_host(conn)

    bound = bind_dma_to_vfio(host, bdf)

    assert bound is True
    assert conn.drivers[bdf] == "vfio-pci"
    assert not any("/driver/unbind" in c for c in conn.cmds)
    assert any("/sys/bus/pci/drivers/vfio-pci/bind" in c for c in conn.cmds)


def test_bind_dma_to_vfio_accepts_device_already_on_vfio_pci():
    bdf = "0000:6a:01.0"
    conn = _FakeConn({bdf: "vfio-pci"}, idxd_loaded=False)
    host = _fake_host(conn)

    bound = bind_dma_to_vfio(host, bdf)

    assert bound is True
    _assert_no_idxd_unbind(conn.cmds)
    assert not any("blacklist-idxd.conf" in c for c in conn.cmds)


def test_sysfs_bind_vfio_unbinds_non_idxd_driver():
    bdf = "0000:00:04.0"
    conn = _FakeConn({bdf: "ioatdma"}, unbind_rc="0")
    host = _fake_host(conn)

    bound = _sysfs_bind_vfio(host, bdf)

    assert bound is True
    assert conn.drivers[bdf] == "vfio-pci"
    assert any(f"/sys/bus/pci/devices/{bdf}/driver/unbind" in c for c in conn.cmds)


def test_sysfs_bind_vfio_stops_when_non_idxd_unbind_fails():
    bdf = "0000:00:04.0"
    conn = _FakeConn({bdf: "ioatdma"}, unbind_rc="139")
    host = _fake_host(conn)

    bound = _sysfs_bind_vfio(host, bdf)

    assert bound is False
    assert not any("/sys/bus/pci/drivers/vfio-pci/bind" in c for c in conn.cmds)


def test_setup_host_dma_skips_idxd_device_and_binds_unbound_candidate():
    conn = _FakeConn(
        {"0000:6a:01.0": "idxd", "0000:6b:01.0": "none"},
        idxd_loaded=True,
        disable_denylist="Y",
        lspci_output=(
            "0000:6a:01.0 0880: 8086:0b25\n" "0000:6b:01.0 0880: 8086:0b25\n"
        ),
        numa_nodes={"0000:6a:00.0": 0, "0000:6a:01.0": 0, "0000:6b:01.0": 0},
    )
    host = _fake_host(conn)

    selected = setup_host_dma(host, "0000:6a:00.0", dma_config="8086:0b25")

    assert selected == "0000:6b:01.0"
    assert conn.drivers["0000:6a:01.0"] == "idxd"
    assert conn.drivers["0000:6b:01.0"] == "vfio-pci"
    _assert_no_idxd_unbind(conn.cmds)
