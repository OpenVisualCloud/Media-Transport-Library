# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation
"""The addresses of a run: the environment gives the two ranges, /25 or larger."""

import ipaddress
import os

POOL_SIZE = 8
# The ranges on the computer of a developer. CI sets both variables. Not 239.0.0.x:
# its multicast MACs are those of the 224.0.0.x control groups, which reach each VF.
DEFAULTS = {
    "MTL_TEST_IP_RANGE": "192.168.0.0/25",
    "MTL_TEST_MCAST_RANGE": "239.1.0.0/25",
}

rx: list[str] = []
tx: list[str] = []
# The second port of a redundant session.
rx_r: list[str] = []
tx_r: list[str] = []
rx_multicast: list[str] = []


def _addresses(name: str) -> list[str]:
    """The addresses of the range *name*, without its first and its last one."""
    value = os.environ.get(name)
    if not value:
        if os.environ.get("GITHUB_ACTIONS"):
            raise ValueError(f"{name} is not set")
        value = DEFAULTS[name]
    net = ipaddress.IPv4Network(value)
    if net.prefixlen > 25:
        raise ValueError(f"{name}={value} has fewer than 128 addresses")
    return [str(address) for address in net.hosts()]


def init() -> None:
    addresses = _addresses("MTL_TEST_IP_RANGE")
    for i, pool in enumerate((rx, tx, rx_r, tx_r)):
        pool[:] = addresses[i * POOL_SIZE : (i + 1) * POOL_SIZE]
    rx_multicast[:] = _addresses("MTL_TEST_MCAST_RANGE")
