# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation

"""Performance-test specific fixtures.

CPU governor, turbo and isolation checks live here so they only run for tests
marked ``performance``, not for the broader nightly suite that also
depends on ``nic_port_list``.
"""

import pytest
from common.host_setup import (
    check_cpu_isolation,
    check_cpu_performance_governor,
    check_turbo_boost_enabled,
)
from conftest import get_host_mtl_path, is_host_sut
from mtl_engine.perf_compare import PerfCompare


@pytest.fixture(scope="session", autouse=True)
def performance_host_setup(hosts: dict) -> None:
    """Check the host settings that performance tests depend on."""
    for host in hosts.values():
        check_cpu_performance_governor(host)
        check_turbo_boost_enabled(host)
        check_cpu_isolation(host)


# nic_port_list makes the VFs of NIC 0's two ports, host.vfs and host.vfs_r, that the
# case starts from.
@pytest.fixture
def perf_compare(request, hosts, test_config, nic_port_list):
    """The run of a perf-compare case: build A and build B, each a TX instance on the
    second host and an RX instance on the SUT. After the case it stops the units and
    removes the CAT groups that the run left on both."""
    rx_host = next((h for h in hosts.values() if is_host_sut(h)), None)
    tx_host = next((h for h in hosts.values() if h is not rx_host), None)
    if not rx_host or not tx_host:
        pytest.fail("perf-compare needs a SUT and a second host")
    run = PerfCompare(
        request.config,
        test_config,
        {"rx": rx_host, "tx": tx_host},
        {"rx": get_host_mtl_path(rx_host), "tx": get_host_mtl_path(tx_host)},
    )
    yield run
    run.cleanup()
