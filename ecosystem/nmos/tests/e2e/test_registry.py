# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
"""IS-04: what the nodes register, after a registry restart and at shutdown."""

import re

from nmos_e2e import wait_for

NODES = {"nmos-tx", "nmos-rx", "nmos-rxu"}


def test_nodes_and_resources_registered(e2e_nodes, nmos):
    reg = {
        t: nmos.registered(t)
        for t in ("nodes", "devices", "flows", "senders", "receivers")
    }

    assert NODES <= set(reg["nodes"])
    assert {"tx1", "tx2", "tx3"} <= set(reg["senders"])
    assert {"rx1", "rx2", "rxu1"} <= set(reg["receivers"])
    nodes = {n["id"] for n in reg["nodes"].values()}
    devices = {d["id"] for d in reg["devices"].values()}
    flows = {f["id"] for f in reg["flows"].values()}
    assert all(d["node_id"] in nodes for d in reg["devices"].values())
    assert all(
        s["device_id"] in devices and s["flow_id"] in flows
        for s in reg["senders"].values()
    )
    assert all(r["device_id"] in devices for r in reg["receivers"].values())


def test_registry_restart_registers_again(e2e_nodes, nmos):
    e2e_nodes("restart", "-t", "5", "registry")

    assert wait_for(
        lambda: all(nmos.in_registry("nodes", n) for n in NODES)
        and nmos.in_registry("senders", "tx3")
        and nmos.in_registry("receivers", "rx2"),
        60,
    ), "the nodes did not register again within 60 s"


def test_shutdown_unregisters_children_first(e2e_nodes, nmos):
    e2e_nodes.stop("rxu")
    try:
        assert wait_for(lambda: not nmos.in_registry("nodes", "nmos-rxu"), 10)
        assert not nmos.in_registry("receivers", "rxu1")
        deletions = re.findall(
            r"Requesting registration deletion for (\w+)", nmos.log("rxu")
        )
        assert deletions[-1:] == ["node"], deletions
        assert deletions.index("receiver") < deletions.index("device"), deletions
        assert e2e_nodes.exit_code("rxu") == 0
    finally:
        e2e_nodes.start("rxu")
    assert wait_for(lambda: nmos.in_registry("receivers", "rxu1"), 30)
