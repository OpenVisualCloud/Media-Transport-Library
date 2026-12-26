# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation
"""A run uses the PCI addresses that it gets, also beside a second equal card."""

import sys
from pathlib import Path
from types import SimpleNamespace

import pytest
import yaml
from mfd_host.base import Host
from mfd_network_adapter.network_adapter_owner.linux import LinuxNetworkAdapterOwner
from mfd_typing import PCIAddress, PCIDevice
from pytest_mfd_config.models.topology import TopologyModel

sys.path.insert(0, str(Path(__file__).parents[2]))
from configs import gen_config  # noqa: E402
from conftest import _select_sniff_interface  # noqa: E402

PORTS = ["0000:38:00.0", "0000:38:00.1", "0000:b8:00.0", "0000:b8:00.1"]


def _generate(tmp_path, monkeypatch, *args):
    """The host that the framework builds from gen_config.py on a host with PORTS."""
    monkeypatch.chdir(tmp_path)
    argv = (
        "gen_config.py --mtl_path /mtl --ip_address 127.0.0.1 --username u --key_path k"
    )
    monkeypatch.setattr(sys, "argv", [*argv.split(), *args])
    gen_config.main()
    topology = yaml.safe_load(Path("topology_config.yaml").read_text())
    nics = [
        SimpleNamespace(
            name=bdf,
            pci_address=PCIAddress(data=bdf),
            pci_device=PCIDevice(data="8086:1592"),
        )
        for bdf in PORTS
    ]
    host = SimpleNamespace(
        name="host",
        topology=TopologyModel(**topology).hosts[0],
        network=object.__new__(LinuxNetworkAdapterOwner),
        connection=SimpleNamespace(ip="127.0.0.1"),
    )
    found = Host._get_filtered_interface_info_by_topology(host, nics, False)
    host.network_interfaces = [nic for nic, _ in found]
    config = yaml.safe_load(Path("test_config.yaml").read_text())
    return host, config["capture_cfg"]


def _names(host):
    return [nic.name for nic in host.network_interfaces]


@pytest.mark.parametrize("ports", [PORTS[:2], PORTS[2:], PORTS[3:1:-1]])
def test_the_ports_are_the_given_addresses(tmp_path, monkeypatch, ports):
    host, capture = _generate(tmp_path, monkeypatch, "--pci_device", ",".join(ports))
    assert _names(host) == ports
    assert _select_sniff_interface(host, capture).name == ports[1]


def test_the_capture_port_is_the_given_address(tmp_path, monkeypatch):
    args = ["--pci_device", ",".join(PORTS[2:]), "--capture_pci_device", PORTS[1]]
    host, capture = _generate(tmp_path, monkeypatch, *args)
    assert _names(host) == [*PORTS[2:], PORTS[1]]
    assert _select_sniff_interface(host, capture, single_host=False).name == PORTS[1]


def test_a_device_id_still_gives_the_ports_in_order(tmp_path, monkeypatch):
    args = ["--pci_device", "8086:1592,8086:1592", "--no_capture"]
    host, _ = _generate(tmp_path, monkeypatch, *args)
    assert _names(host) == PORTS[:2]
