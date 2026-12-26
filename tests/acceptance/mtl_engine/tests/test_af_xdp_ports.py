# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation

from types import SimpleNamespace

from common.nicctl import InterfaceSetup
from mtl_engine import ip_pools
from mtl_engine.rxtxapp import RxTxApp

ADDR = "2: {0}    inet {1}/24 brd 192.168.7.255 scope global {0}\\    valid_lft forever"


def test_unicast_over_af_xdp_uses_the_addresses_of_the_ports():
    given = {"eth0": "192.168.7.10", "eth1": "", "eth2": "192.168.7.11"}

    def execute_command(command, **_):
        name = command.split()[-1]
        line = ADDR.format(name, given[name]) if given[name] else ""
        return SimpleNamespace(return_code=0, stdout=line)

    host = SimpleNamespace(
        connection=SimpleNamespace(execute_command=execute_command),
        network_interfaces=[SimpleNamespace(name=n) for n in given],
    )
    setup = InterfaceSetup.__new__(InterfaceSetup)
    setup.hosts = {"host": host}
    ports, addresses = setup.get_native_af_xdp_interfaces()
    assert ports == ["native_af_xdp:eth0", "native_af_xdp:eth2"]
    assert addresses == ["192.168.7.10", "192.168.7.11"]

    ip_pools.init()
    app = RxTxApp(app_path="/unused")
    _, config = app.create_command(
        nic_port_list=ports,
        test_mode="unicast",
        source_ip=addresses[0],
        destination_ip=addresses[1],
        sessions=[{"session_type": "st20p"}, {"session_type": "st30p"}],
    )
    assert config["tx_sessions"][0]["dip"] == [addresses[1]]
    assert config["rx_sessions"][0]["ip"] == [addresses[0]]
