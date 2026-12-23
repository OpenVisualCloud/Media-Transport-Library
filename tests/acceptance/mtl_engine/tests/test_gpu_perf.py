# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation

"""Unit tests of the gpu_perf results and the CPU layout; they need no host."""

import json
from types import SimpleNamespace

import pytest
from mtl_engine.cpu_layout import socket_layout
from mtl_engine.gpu_perf import find_faults, read_result

GOOD = {
    "path": "copy",
    "fps_min": 59.9,
    "incomplete": 0,
    "port_drops": 0,
    "nombuf": 0,
    "checked": 12,
    "bad_in": 0,
    "bad_out": 0,
}


def test_read_result_finds_the_json_line():
    lines = ["EAL: Detected CPU lcores: 8", "READY", json.dumps(GOOD), "DONE"]
    # the tool writes no space after a colon
    lines[2] = lines[2].replace(": ", ":")
    assert read_result(lines) == GOOD


def test_read_result_of_a_failed_run():
    assert read_result(["zeInit: 0x78000001"]) is None


def test_a_good_result_has_no_fault():
    assert find_faults(GOOD, 59.94) == []


@pytest.mark.parametrize(
    "key,value,text",
    [
        ("fps_min", 58.0, "58.00 fps"),
        ("incomplete", 1, "incomplete"),
        ("port_drops", 7, "NIC dropped"),
        ("nombuf", 1, "mbuf"),
        ("bad_in", 1, "sent frame"),
        ("bad_out", 2, "reference"),
        ("checked", 0, "no result was compared"),
    ],
)
def test_each_fault_is_reported(key, value, text):
    faults = find_faults({**GOOD, key: value}, 59.94)
    assert len(faults) == 1 and text in faults[0]


def _host(numa, *nodes, cores=64):
    """*nodes*: (package, CPU list).  CPU n and n + cores are one core."""
    lines = [str(numa)]
    lines += [f"node {i} {package} {cpus}" for i, (package, cpus) in enumerate(nodes)]
    lines += [f"{c % cores},{c % cores + cores}" for c in range(2 * cores)]
    out = SimpleNamespace(stdout="\n".join(lines))
    return SimpleNamespace(
        connection=SimpleNamespace(execute_command=lambda *_, **__: out)
    )


def test_layout_of_a_socket_with_two_nodes():
    host = _host(0, (0, "0-31,64-95"), (0, "32-63,96-127"))
    layout = socket_layout(host, "0000:15:01.0")
    assert layout.tx_lcores == "12-31"
    assert layout.rx_lcores == {True: "2-11", False: "2-3,34-43"}
    assert layout.app_cpus == "44-63,108-127"
    assert layout.away_node == 1


def test_layout_does_not_use_the_other_socket():
    host = _host(0, (0, "0-39,64-103"), (1, "40-63,104-127"))
    layout = socket_layout(host, "0000:15:01.0")
    assert layout.away_node is None
    assert layout.rx_lcores == {True: "2-11", False: "2-11"}
    assert layout.app_cpus == "32-39,96-103"


def test_layout_of_a_small_load():
    host = _host(0, (0, "0-15,64-79"))
    layout = socket_layout(host, "0000:15:01.0", rx_cores=3, tx_cores=3)
    assert layout.rx_lcores == {True: "2-4", False: "2-4"}
    assert layout.tx_lcores == "5-7"
    assert layout.app_cpus == "8-15,72-79"


def test_a_small_node_skips():
    with pytest.raises(pytest.skip.Exception, match="too few"):
        socket_layout(_host(0, (0, "0-15,64-79")), "0000:15:01.0")
