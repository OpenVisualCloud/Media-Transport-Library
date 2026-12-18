# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
"""The TAI clock of IS-05 scheduled absolute activations.

The node takes TAI as CLOCK_REALTIME + 37 s, and as CLOCK_REALTIME when its MTL
instance has MTL_FLAG_PTP_ENABLE and MTL_FLAG_PHC2SYS_ENABLE: then MTL sets
CLOCK_REALTIME to the PTP time, TAI. txp has both flags. No PTP grandmaster answers
here, so CLOCK_REALTIME stays on the host clock: the test asks for an activation
LEAD_S ahead on the TAI clock of txp, and checks that it applies then, not at once, as
one 37 s early would. The unit tests (api_test.cpp) cover the other flags.
"""

import time

import pytest
from nmos_e2e import wait_for

LEAD_S = 2.0
DST = "239.40.9.1"


@pytest.fixture(scope="module")
def clock_nodes(compose, nmos):
    compose.start("txp")
    assert wait_for(lambda: nmos.in_registry("nodes", "nmos-txp"), 30), compose.tail(
        "txp"
    )
    yield compose
    compose.stop_clean("txp")


def tai(ahead_s):
    t = time.time() + ahead_s
    return f"{int(t)}:{int((t - int(t)) * 1e9)}"


def test_an_absolute_activation_applies_at_its_tai(clock_nodes, nmos):
    node = "txp"
    sid = nmos.id_of(node, "senders", "txp0")
    start = time.monotonic()
    body = {
        "activation": {
            "mode": "activate_scheduled_absolute",
            "requested_time": tai(LEAD_S),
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
