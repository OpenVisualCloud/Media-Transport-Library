# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
"""Each address of a run comes from the two ranges of the environment."""

from ipaddress import ip_address, ip_network

import pytest
from mtl_engine import ip_pools
from mtl_engine.rxtxapp import multicast_groups

IPS, GROUPS = "192.168.11.128/25", "239.1.11.128/25"
UNICAST = ("rx", "tx", "rx_r", "tx_r")


@pytest.fixture(autouse=True)
def ranges(monkeypatch):
    monkeypatch.setenv("MTL_TEST_IP_RANGE", IPS)
    monkeypatch.setenv("MTL_TEST_MCAST_RANGE", GROUPS)
    ip_pools.init()


def test_the_pools_stay_in_their_range():
    for pool, net in [(p, IPS) for p in UNICAST] + [("rx_multicast", GROUPS)]:
        ends = {ip_network(net)[0], ip_network(net)[-1]}
        addresses = {ip_address(a) for a in getattr(ip_pools, pool)}
        assert addresses and addresses <= set(ip_network(net)) - ends, pool


def test_no_address_is_in_two_pools():
    addresses = [a for pool in UNICAST for a in getattr(ip_pools, pool)]
    assert len(addresses) == len(set(addresses))


@pytest.mark.parametrize("name", ["MTL_TEST_IP_RANGE", "MTL_TEST_MCAST_RANGE"])
def test_a_missing_range_stops_ci_and_has_a_default_elsewhere(monkeypatch, name):
    monkeypatch.delenv(name)
    monkeypatch.setenv("GITHUB_ACTIONS", "true")
    with pytest.raises(ValueError, match=name):
        ip_pools.init()
    monkeypatch.delenv("GITHUB_ACTIONS")
    ip_pools.init()
    assert "192.168.0.1" in ip_pools.rx or "239.1.0.1" in ip_pools.rx_multicast


def test_a_range_below_128_addresses_is_refused(monkeypatch):
    monkeypatch.setenv("MTL_TEST_IP_RANGE", "192.168.11.0/26")
    with pytest.raises(ValueError, match="MTL_TEST_IP_RANGE"):
        ip_pools.init()


def test_each_leg_of_a_performance_group_has_its_own_address():
    """Both ends get the same groups, two ports of 43 sessions, 4 to a group: the
    largest case takes 22."""

    def groups(role, key):
        entry = {key: ["192.0.2.1"], "st20p": [{"replicas": 43}]}
        config = {f"{role}_sessions": [entry, {**entry, "st20p": [{"replicas": 43}]}]}
        multicast_groups(config, role, 4)
        return [a for e in config[f"{role}_sessions"] for a in e[key]]

    sent = groups("tx", "dip")
    assert len(sent) == len(set(sent)) == 22
    assert all(ip_address(a) in ip_network(GROUPS) for a in sent)
    assert groups("rx", "ip") == sent
