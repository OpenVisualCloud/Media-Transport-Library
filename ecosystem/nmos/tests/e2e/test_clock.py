# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
"""The TAI clock of IS-05 scheduled absolute activations.

The node takes TAI as CLOCK_REALTIME + 37 s, and as CLOCK_REALTIME when its MTL
instance has MTL_FLAG_PTP_ENABLE and MTL_FLAG_PHC2SYS_ENABLE: then MTL sets
CLOCK_REALTIME to the PTP time, TAI. txu has neither flag, txp both. No PTP
grandmaster answers here, so CLOCK_REALTIME stays on the host clock: each test asks
for an activation LEAD_S ahead on the TAI clock of its node, and checks that it
applies then, not at once, as one 37 s early would.
"""

import time

import pytest
from nmos_e2e import wait_for

LEAD_S = 2.0
UTC_TAI_S = 37
DST = "239.40.9.1"


@pytest.fixture(scope="module")
def clock_nodes(compose, nmos):
    compose.start("txu", "txp")
    assert wait_for(
        lambda: all(nmos.in_registry("nodes", f"nmos-{n}") for n in ("txu", "txp")),
        30,
    ), compose.tail("txp")
    yield compose
    compose.stop_clean("txp")
    compose.stop("txu")


def tai(ahead_s):
    t = time.time() + ahead_s
    return f"{int(t)}:{int((t - int(t)) * 1e9)}"


@pytest.mark.parametrize(
    "node, sender, utc_tai_s", [("txu", "txu0", UTC_TAI_S), ("txp", "txp0", 0)]
)
def test_an_absolute_activation_applies_at_its_tai(
    clock_nodes, nmos, node, sender, utc_tai_s
):
    sid = nmos.id_of(node, "senders", sender)
    start = time.monotonic()
    body = {
        "activation": {
            "mode": "activate_scheduled_absolute",
            "requested_time": tai(utc_tai_s + LEAD_S),
        },
        "transport_params": [{"destination_ip": DST}],
    }
    status, r = nmos.patch(nmos.conn(node, "senders", sid, "staged"), body)
    assert status == 202, r

    def applied():
        return nmos.active(node, "senders", sid)["transport_params"][0][
            "destination_ip"
        ]

    assert wait_for(lambda: applied() == DST, LEAD_S + 3, 0.05), nmos.log(node)
    assert time.monotonic() - start >= LEAD_S - 0.2, "applied before its time"


def test_phc2sys_node_logs_its_tai_clock(clock_nodes, nmos):
    assert "CLOCK_REALTIME is the PTP time" in nmos.log("txp")
    assert "CLOCK_REALTIME is the PTP time" not in nmos.log("txu")
