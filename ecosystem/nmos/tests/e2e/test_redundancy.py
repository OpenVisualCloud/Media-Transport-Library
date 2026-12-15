# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
"""ST 2022-7: two legs, red and blue; one leg off while the other keeps going."""

import pytest
from nmos_e2e import JOIN, LEAVE

LEG2_OFF = [{}, {"rtp_enabled": False}]
LEG2_ON = [{}, {"rtp_enabled": True}]


@pytest.fixture
def rx2_on_tx3(e2e_nodes, nmos):
    """rx2 receives both legs of tx3."""
    tx3 = nmos.id_of("tx", "senders", "tx3")
    rx2 = nmos.id_of("rx", "receivers", "rx2")
    tx_url = nmos.conn("tx", "senders", tx3, "staged")
    assert nmos.patch(tx_url, nmos.enable_body(True, LEG2_ON))[0] == 200
    assert nmos.connect("rx2", "tx3") == 200
    assert nmos.wait_receiving("rx", "rx2", "tx3")
    yield nmos.conn("rx", "receivers", rx2, "staged"), tx_url
    nmos.patch(tx_url, nmos.enable_body(True, LEG2_ON))


def test_two_leg_sender_and_receiver(rx2_on_tx3, nmos):
    tx3 = nmos.id_of("tx", "senders", "tx3")
    sdp = nmos.sdp(tx3)

    assert len(nmos.jget(nmos.conn("tx", "senders", tx3, "constraints"))) == 2
    assert "a=group:DUP PRIMARY SECONDARY" in sdp and sdp.count("m=video") == 2
    assert "239.20.0.3" in sdp and "198.18.20.11" in sdp
    groups = nmos.igmp_groups("rx")
    joined = [
        dev for dev, gs in groups.items() if "239.10.0.3" in gs or "239.20.0.3" in gs
    ]
    assert len(joined) == 2, groups


def test_receiver_leg_off_keeps_the_other_leg(rx2_on_tx3, nmos, wire):
    rx_url, _ = rx2_on_tx3

    assert nmos.patch(rx_url, nmos.enable_body(True, LEG2_OFF))[0] == 200
    t_off = nmos.last["t_req"]

    frames, tag, lost = nmos.frames("rx", "rx2", 3.0)
    assert frames > 0 and tag == "tx3" and lost == 0, (frames, tag, lost)
    assert (
        wire.igmp("239.10.0.3", "red", t_off) == []
    ), "the red leg left or joined again"
    assert wire.igmp(
        "239.20.0.3", "blue", t_off, kinds=LEAVE
    ), "the blue leg did not leave"
    assert nmos.patch(rx_url, nmos.enable_body(True, LEG2_ON))[0] == 200
    t_on = nmos.last["t_req"]
    frames, tag, lost = nmos.frames("rx", "rx2", 3.0)
    assert frames > 0 and lost == 0, (frames, tag, lost)
    assert (
        wire.igmp("239.10.0.3", "red", t_on) == []
    ), "the red leg left or joined again"
    assert wire.igmp("239.20.0.3", "blue", t_on, kinds=JOIN), "blue did not join again"


def test_sender_leg_off_keeps_the_other_leg(rx2_on_tx3, nmos, wire):
    _, tx_url = rx2_on_tx3

    assert nmos.patch(tx_url, nmos.enable_body(True, LEG2_OFF))[0] == 200
    t_off = nmos.last["t_resp"]

    assert wire.pkts("239.20.0.3", 20004, "blue", after=t_off, settle=1.0) == 0
    assert wire.pkts("239.10.0.3", 20004, "red", after=t_off, settle=0) > 0
    frames, tag, lost = nmos.frames("rx", "rx2", 2.0)
    assert frames > 0 and lost == 0, (frames, tag, lost)
    assert nmos.patch(tx_url, nmos.enable_body(True, LEG2_ON))[0] == 200
    t_on = nmos.last["t_req"]
    assert wire.pkts("239.20.0.3", 20004, "blue", after=t_on, settle=1.0) > 0
