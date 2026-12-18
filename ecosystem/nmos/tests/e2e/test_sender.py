# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
"""IS-05 senders on the wire: disable, enable and a new destination."""

from nmos_e2e import FRAME_S, NODES

GROUP = [{"destination_ip": "239.10.0.1", "destination_port": 20000}]


def test_disable_sends_no_packet_after_the_response(e2e_nodes, nmos, wire):
    tx1 = nmos.id_of("tx", "senders", "tx1")
    url = nmos.conn("tx", "senders", tx1, "staged")
    assert nmos.patch(url, nmos.enable_body(True, GROUP))[0] == 200
    assert nmos.connect("rx1", "tx1") == 200
    assert nmos.wait_receiving("rx", "rx1", "tx1")

    assert nmos.patch(url, nmos.enable_body(False))[0] == 200
    t_off = nmos.last["t_resp"]

    assert wire.pkts("239.10.0.1", 20000, after=t_off, settle=1.0) == 0
    assert nmos.silent("rx", "rx1", settle=0.2)
    assert (
        nmos.frames("tx", "tx1", 1.0)[0] > 0
    ), "the application must keep its frame rate"
    assert nmos.active("tx", "senders", tx1)["master_enable"] is False
    assert nmos.patch(url, nmos.enable_body(True))[0] == 200
    t_on = nmos.last["t_req"]
    assert wire.pkts("239.10.0.1", 20000, after=t_on, settle=1.0) > 0
    assert nmos.wait_receiving("rx", "rx1", "tx1")


def test_new_destination_moves_the_stream(e2e_nodes, nmos, wire):
    tx1 = nmos.id_of("tx", "senders", "tx1")
    url = nmos.conn("tx", "senders", tx1, "staged")
    unicast = [{"destination_ip": "198.18.10.13", "destination_port": 20000}]

    try:
        assert nmos.patch(url, nmos.enable_body(True, unicast))[0] == 200
        t_move = nmos.last["t_resp"]

        assert "c=IN IP4 198.18.10.13\r\n" in nmos.sdp(tx1)
        assert nmos.wait_receiving("rxu", "rxu1", "tx1")
        # A kernel port does not flush the TX queue (mt_txq_flush returns at
        # once), so the packets built for the old destination still leave after
        # the response: at most one frame of them. The fleet tier checks a DPDK port.
        tail = wire.last("239.10.0.1", 20000, after=t_move, settle=1.0)
        assert (
            tail is None or tail <= FRAME_S
        ), f"old destination {tail * 1000:.1f} ms after the 200"
    finally:
        assert nmos.patch(url, nmos.enable_body(True, GROUP))[0] == 200


def test_retarget_while_disabled_sends_nothing_to_the_old_destination(
    e2e_nodes, nmos, wire
):
    tx2 = nmos.id_of("tx", "senders", "tx2")
    url = nmos.conn("tx", "senders", tx2, "staged")
    groups = ["239.10.0.2", "239.10.0.12", "239.10.0.22", "239.10.0.2"]
    assert (
        nmos.patch(url, nmos.enable_body(True, [{"destination_ip": groups[0]}]))[0]
        == 200
    )

    for old, new in zip(groups, groups[1:]):
        assert nmos.patch(url, nmos.enable_body(False))[0] == 200
        t_off = nmos.last["t_resp"]
        assert (
            nmos.patch(url, nmos.enable_body(False, [{"destination_ip": new}]))[0]
            == 200
        )
        assert nmos.patch(url, nmos.enable_body(True))[0] == 200
        t_on = nmos.last["t_req"]

        assert wire.pkts(new, 20002, after=t_on, settle=1.0) > 0, new
        assert wire.pkts(old, 20002, after=t_off, settle=0) == 0, old


def test_no_manifest_api(e2e_nodes, nmos):
    """The node neither serves nor advertises the experimental Manifest API of
    nmos-cpp: 404. The manifest_href of each sender is the /transportfile of the
    Connection API."""
    base = NODES["tx"]
    for path in ("/x-manifest/", "/x-manifest/senders/"):
        assert nmos.get(f"{base}{path}").status_code == 404, path
    node = f"{base}/x-nmos/node/v1.3"
    devices = nmos.jget(f"{node}/devices/")
    hrefs = [c["href"] for d in devices for c in d["controls"]]
    assert hrefs and not [h for h in hrefs if "/x-manifest/" in h], hrefs
    senders = nmos.jget(f"{node}/senders/")
    assert senders
    for s in senders:
        # nmos-cpp gives the first version of the Connection API in the href
        href = s["manifest_href"]
        want = f"{base}/x-nmos/connection/v1.0/single/senders/{s['id']}/transportfile"
        assert href == want, href
