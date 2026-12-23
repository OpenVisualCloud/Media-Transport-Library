# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation

"""The CPUs of a test that sends and receives at the full rate of a NIC on one host."""

from __future__ import annotations

from dataclasses import dataclass

import pytest

from .performance_monitoring import format_cpus, parse_cpus

RX_CORES, TX_CORES = 10, 20


@dataclass(frozen=True)
class SocketLayout:
    tx_lcores: str
    rx_lcores: dict[bool, str]  # key: on the NUMA node of the NIC
    app_cpus: str
    away_node: int | None


def socket_layout(
    host, port: str, rx_cores: int = RX_CORES, tx_cores: int = TX_CORES
) -> SocketLayout:
    """Divide the CPUs of the socket of *port*.

    With sub-NUMA clustering a node has only a part of the memory channels.  The senders
    read their frames on the node of the NIC, so the receiver writes its frames on the
    other node of the socket.
    """
    command = (
        f"cat /sys/bus/pci/devices/{port}/numa_node; "
        "for n in /sys/devices/system/node/node[0-9]*; do "
        'c=$(cat $n/cpulist); [ -z "$c" ] || echo "node ${n##*node} '
        '$(cat /sys/devices/system/cpu/cpu${c%%[-,]*}/topology/physical_package_id) $c"; '
        "done; cat /sys/devices/system/cpu/cpu[0-9]*/topology/thread_siblings_list"
    )
    out = host.connection.execute_command(command, shell=True).stdout.split("\n")
    nic_node = max(int(out[0]), 0)
    nodes = {}
    siblings = {}
    for line in filter(None, out[1:]):
        if line.startswith("node"):
            _, node, package, cpus = line.split()
            nodes[int(node)] = (package, parse_cpus(cpus))
        else:
            cpus = parse_cpus(line)
            siblings[min(cpus)] = cpus

    def cores(node):
        return [c for c in nodes[node][1] if c in siblings]

    near = cores(nic_node)
    if len(near) < 2 + rx_cores + tx_cores:
        pytest.skip(
            f"NUMA node {nic_node} has {len(near)} cores, too few for this load"
        )
    away = next(
        (
            n
            for n in nodes
            if n != nic_node
            and nodes[n][0] == nodes[nic_node][0]
            and len(cores(n)) >= 2 + 2 * rx_cores
        ),
        None,
    )
    end = 2 + rx_cores
    rx_near = format_cpus(near[2:end])
    app = near[end + tx_cores :] if away is None else cores(away)[end:]
    if not app:
        pytest.skip(f"no core of NUMA node {nic_node} is left for the application")
    rx_away = rx_near
    if away is not None:
        # the system scheduler stays with the NIC
        rx_away = format_cpus(near[2:4] + cores(away)[2:end])
    return SocketLayout(
        tx_lcores=format_cpus(near[end : end + tx_cores]),
        rx_lcores={True: rx_near, False: rx_away},
        app_cpus=format_cpus(cpu for core in app for cpu in siblings[core]),
        away_node=away,
    )
