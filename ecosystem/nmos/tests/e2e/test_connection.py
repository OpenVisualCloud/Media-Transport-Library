# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
"""IS-05 receivers: connect, switch, refuse, restore after a failed activation, and
join the source of the SDP."""

import ipaddress
import json

from nmos_e2e import FRAME_S, NODES

# the group of tx1 and its source, the address of media on red
SSM = ("239.10.0.1", "198.18.10.11")


def test_connect_to_a_multicast_sender(e2e_nodes, nmos):
    rx1 = nmos.id_of("rx", "receivers", "rx1")
    tx1 = nmos.id_of("tx", "senders", "tx1")

    assert nmos.connect("rx1", "tx1") == 200

    active = nmos.active("rx", "receivers", rx1)
    assert active["sender_id"] == tx1
    assert active["transport_params"][0]["multicast_ip"] == "239.10.0.1"
    assert nmos.wait_receiving("rx", "rx1", "tx1")
    sub = nmos.get(f"{NODES['rx']}/x-nmos/node/v1.3/receivers/{rx1}").json()[
        "subscription"
    ]
    assert sub == {"sender_id": tx1, "active": True}


def test_switch_to_another_sender(e2e_nodes, nmos):
    assert nmos.connect("rx1", "tx1") == 200
    assert nmos.wait_receiving("rx", "rx1", "tx1")

    assert nmos.connect("rx1", "tx2") == 200

    assert nmos.wait_receiving("rx", "rx1", "tx2")
    groups = [g for gs in nmos.igmp_groups("rx").values() for g in gs]
    assert "239.10.0.2" in groups and "239.10.0.1" not in groups, groups


def test_wrong_format_is_refused_and_changes_nothing(e2e_nodes, nmos):
    assert nmos.connect("rx1", "tx1") == 200
    rx1 = nmos.id_of("rx", "receivers", "rx1")
    tx1 = nmos.id_of("tx", "senders", "tx1")
    before = nmos.active("rx", "receivers", rx1)
    sdp = nmos.sdp(tx1)
    wrong = {
        "size": sdp.replace("width=640", "width=1920").replace(
            "height=360", "height=1080"
        ),
        "payload type": sdp.replace("RTP/AVP 96", "RTP/AVP 97")
        .replace("rtpmap:96", "rtpmap:97")
        .replace("fmtp:96", "fmtp:97"),
    }

    for what, bad in wrong.items():
        status, body = nmos.patch(
            nmos.conn("rx", "receivers", rx1, "staged"), nmos.connect_body(tx1, bad)
        )
        assert 400 <= status < 500, (what, status, body)
        assert nmos.active("rx", "receivers", rx1) == before, what
    assert nmos.wait_receiving("rx", "rx1", "tx1")


def test_failed_activation_restores_the_receiver(e2e_nodes, nmos, fail_apply):
    assert nmos.connect("rx1", "tx1") == 200
    assert nmos.wait_receiving("rx", "rx1", "tx1")
    rx1 = nmos.id_of("rx", "receivers", "rx1")
    tx2 = nmos.id_of("tx", "senders", "tx2")
    before = nmos.active("rx", "receivers", rx1)
    fail_apply("rx1 apply")

    status, body = nmos.patch(
        nmos.conn("rx", "receivers", rx1, "staged"),
        nmos.connect_body(tx2, nmos.sdp(tx2)),
    )

    assert status == 500, body
    assert "restored" in json.dumps(body), body
    assert nmos.active("rx", "receivers", rx1) == before
    assert nmos.wait_receiving("rx", "rx1", "tx1"), "MTL was moved to tx2 and not back"


def test_failed_activation_restores_the_sender(e2e_nodes, nmos, fail_apply, wire):
    tx1 = nmos.id_of("tx", "senders", "tx1")
    url = nmos.conn("tx", "senders", tx1, "staged")
    before = nmos.active("tx", "senders", tx1)
    fail_apply("tx1 apply")

    try:
        status, body = nmos.patch(
            url, nmos.enable_body(True, [{"destination_ip": "239.10.0.21"}])
        )
        t_fail = nmos.last["t_resp"]

        assert status == 500, body
        assert nmos.active("tx", "senders", tx1) == before
        # MTL was moved to .21 and back: on the wire too (a kernel port does not
        # flush its TX queue, so at most one frame for .21 may still leave after
        # the 500)
        tail = wire.last("239.10.0.21", 20000, after=t_fail, settle=1.0)
        assert tail is None or tail <= FRAME_S, f"MTL still sends to .21 ({tail} s)"
        assert wire.pkts("239.10.0.1", 20000, after=t_fail, settle=0) > 0
        assert "c=IN IP4 239.10.0.1/" in nmos.sdp(tx1)
    finally:
        # /staged keeps the request that failed: stage the old destination again,
        # also after a failed assert, as the next tests send on tx1
        fail_apply(None)
        back = nmos.enable_body(True, [{"destination_ip": "239.10.0.1"}])
        restored = nmos.patch(url, back)[0]
    assert restored == 200


def test_failed_rollback_mutes_the_sender(e2e_nodes, nmos, fail_apply, wire):
    """The activation and its rollback both fail: the safe state mutes every port of
    the session for real, and /active says master_enable false."""
    tx1 = nmos.id_of("tx", "senders", "tx1")
    url = nmos.conn("tx", "senders", tx1, "staged")
    fail_apply("tx1 apply+restore")

    try:
        status, body = nmos.patch(
            url, nmos.enable_body(True, [{"destination_ip": "239.10.0.31"}])
        )
        t_fail = nmos.last["t_resp"]

        assert status == 500 and "forced to false" in json.dumps(body), body
        assert nmos.active("tx", "senders", tx1)["master_enable"] is False
        # a kernel port does not flush its TX queue: at most one frame may still leave
        for group in ("239.10.0.31", "239.10.0.1"):
            tail = wire.last(group, 20000, after=t_fail, settle=1.0)
            assert tail is None or tail <= FRAME_S, f"MTL still sends to {group}"
    finally:
        # tx1 sends again, also after a failed assert, as the next tests send on it
        fail_apply(None)
        back = nmos.enable_body(True, [{"destination_ip": "239.10.0.1"}])
        restored = nmos.patch(url, back)[0]
    assert restored == 200
    assert wire.pkts("239.10.0.1", 20000, after=nmos.last["t_req"], settle=1.0) > 0


def test_activation_after_a_failure_succeeds(e2e_nodes, nmos, fail_apply):
    fail_apply("rx1 apply")
    assert nmos.connect("rx1", "tx2") == 500
    fail_apply(None)

    assert nmos.connect("rx1", "tx2") == 200
    assert nmos.wait_receiving("rx", "rx1", "tx2")


def test_receiver_disable_leaves_the_group(e2e_nodes, nmos, wire):
    assert nmos.connect("rx1", "tx1") == 200
    assert nmos.wait_receiving("rx", "rx1", "tx1")
    rx1 = nmos.id_of("rx", "receivers", "rx1")
    url = nmos.conn("rx", "receivers", rx1, "staged")

    assert nmos.patch(url, nmos.enable_body(False))[0] == 200
    t_off = nmos.last["t_req"]

    assert nmos.silent("rx", "rx1")
    assert wire.igmp("239.10.0.1", "red", t_off, kinds=("TO_IN", "BLOCK", "v2-leave"))
    assert nmos.patch(url, nmos.enable_body(True))[0] == 200
    assert nmos.wait_receiving("rx", "rx1", "tx1")


def test_receiver_joins_the_source_of_the_sdp(e2e_nodes, nmos):
    """The SDP of tx1 names its source (a=source-filter), so rx1 joins 239.10.0.1 for
    198.18.10.11 only: an IGMPv3 source filter in /proc/net/mcfilter of rx."""
    tx1 = nmos.id_of("tx", "senders", "tx1")
    assert "a=source-filter: incl IN IP4 {} {}".format(*SSM) in nmos.sdp(tx1)
    assert nmos.connect("rx1", "tx1") == 200
    assert nmos.wait_receiving("rx", "rx1", "tx1")

    mcf = (nmos.run / "rx.igmp.mcf").read_text()
    rows = [ln.split()[2:5] for ln in mcf.splitlines()[1:]]
    # Idx Device MCA SRC INC EXC, the addresses in hex of host order
    group, source = (f"0x{int(ipaddress.IPv4Address(a)):08x}" for a in SSM)
    assert [group, source, "1"] in rows, mcf
