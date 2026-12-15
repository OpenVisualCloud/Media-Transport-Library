# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
"""The DPDK data path: dtx and drx on dpdk_af_packet ports, a bridge per leg (env/wire.sh).

These ports have real DPDK TX and RX queues, so the TX flush of a mute, the tail of a
re-target and the redundancy of a receiver run as on a NIC with TSC pacing. They are
still kernel sockets: no flow rules, no NIC pacing or rate limiter, no PTP (see
tests/README.md). Each limit is a measurement on these ports, with the margin given at
each one; the stream is 640x360 at 25 fps, 459 packets a frame on each leg, and audio of
1 ms packets in 10 ms frames. The limits need the four CPUs of the environment to
themselves: with two other busy threads on them, 14 of 40 mute calls of the video leg
saw a gap over 5 ms.
"""

import os
import time

import pytest
from dpdk_e2e import LEGS, PAD, Capture, Link
from nmos_e2e import FRAME_S, wait_for

BOTH = [{"rtp_enabled": True}, {"rtp_enabled": True}]
LEG2_OFF = [{}, {"rtp_enabled": False}]
RED, BLUE = LEGS["red"], LEGS["blue"]
# sender, receiver, the groups of its legs
VIDEO = ("dtv", "drv", "239.40.0.1", "239.41.0.1")
AUDIO = ("dta", "dra", "239.40.0.2", "239.41.0.2")
# the kernel port nodes: their scheduler lcores and hugepages are those of dtx and drx
KERNEL_NODES = ("tx", "rx", "rxu", "dut")
# MTL holds the session lock of a receiver across the kernel's multicast leave and
# join, which wait for the RTNL lock of the host: a known defect of the MTL library.
# An update that waits longer than the 512 packets of the shared queue ring hold (44
# ms of drv) loses packets of the other leg too, and audio frames come in a burst that
# the 3 frames of st30p may not hold. An update this slow skips the detach test: the
# host is too loaded for it.
SLOW_UPDATE_S = 0.020
# the stream runs this long before each update, so that the capture has packets of
# both legs before it
RUN_S = 0.3
# a leg stays muted or detached, a sender disabled or on one group, for ten frames
HOLD_S = 0.4
# after the last update of a test: the longest wait for its first packets in the
# capture (an unmute or an enable starts within 3 frames), and the time that the tail
# of a re-target takes to reach the capture
TAIL_S = 0.5
# dtu, enabled by its fixture, runs at its rate before its first re-target, so that
# its session ring is full
STEADY_S = 1.0
# after an enable, the window in which no packet may go to the old group
WATCH_S = 0.3
# after an attach, the frames around it are counted and its IGMP join is captured
# before the stats are read
ATTACH_SETTLE_S = 0.3
# netem's delay of the blue leg is in effect before the counts start
NETEM_SETTLE_S = 1.0
# 50 frames: the guard takes the stream at its 20th frame behind, then frames come again
SHIFT_S = 2.0
# 100 video and 400 audio frames under an impairment
IMPAIRED_S = 4.0
# how long the carrier of a port of drx stays down
LINK_DOWN_S = 3.0
# a port of drx whose carrier comes back receives again within this
LINK_UP_S = 2.0
# both legs must have packets in a window of at least this
BACK_COUNT_S = 1.0


class Dpdk:
    """dtx and drx, through the APIs and the files of the nodes."""

    def __init__(self, compose, nmos):
        self.compose = compose
        self.nmos = nmos

    def url(self, kind, name):
        node = "dtx" if kind == "senders" else "drx"
        rid = self.nmos.id_of(node, kind, name)
        return self.nmos.conn(node, kind, rid, "staged")

    def sender(self, name, enable=True, legs=None):
        """PATCH a sender: (status, request time, response time)"""
        body = self.nmos.enable_body(enable, legs)
        status = self.nmos.patch(self.url("senders", name), body)[0]
        return status, self.nmos.last["t_req"], self.nmos.last["t_resp"]

    def receiver(self, name, enable=True, legs=None):
        body = self.nmos.enable_body(enable, legs)
        status = self.nmos.patch(self.url("receivers", name), body)[0]
        return status, self.nmos.last["t_req"], self.nmos.last["t_resp"]

    def connect(self, rx, tx):
        sid = self.nmos.id_of("dtx", "senders", tx)
        body = self.nmos.connect_body(sid, self.nmos.sdp(sid, node="dtx"))
        body["transport_params"] = BOTH
        return self.nmos.patch(self.url("receivers", rx), body)[0]

    def snapshot(self):
        """the stats of drx right after its next write (one a second)"""
        path = self.nmos.run / "drx.json"
        assert wait_for(path.exists, 5, 0.05), "drx wrote no stats"
        mtime = path.stat().st_mtime
        wait_for(lambda: path.stat().st_mtime != mtime, 3, 0.02)
        return self.nmos.stats("drx")

    @staticmethod
    def delta(a, b, name):
        keys = ("frames", "lost", "dup", "back", "unrecovered")
        out = {k: b[name][k] - a[name][k] for k in keys}
        out["pkts"] = [b[name]["pkts"][i] - a[name]["pkts"][i] for i in (0, 1)]
        return out

    def cmd(self, node, line):
        path = self.nmos.run / f"{node}.cmd"
        # the node reads and unlinks the file: a rename shows it only once it is whole
        tmp = path.with_suffix(".tmp")
        tmp.write_text(line + "\n")
        os.replace(tmp, path)
        assert wait_for(lambda: not path.exists(), 5), f"{node} did not take {line}"


@pytest.fixture(scope="module")
def dpdk(compose, nmos):
    """dtx and drx, with drv receiving dtv and dra receiving dta on both legs. The
    kernel port nodes stop first, and those that ran start again after."""
    running = compose("ps", "--services", "--status", "running").stdout.split()
    stopped = [n for n in KERNEL_NODES if n in running]
    compose.stop(*KERNEL_NODES)
    compose.start("dtx", "drx")
    assert wait_for(
        lambda: all(nmos.in_registry("nodes", f"nmos-{n}") for n in ("dtx", "drx")), 30
    ), "dtx and drx did not register"
    d = Dpdk(compose, nmos)
    for tx, rx, _, _ in (VIDEO, AUDIO):
        assert d.sender(tx, True, BOTH)[0] == 200
        assert d.connect(rx, tx) == 200

    def both_legs():
        s = d.snapshot()
        return all(min(s[rx]["pkts"]) > 0 for rx in ("drv", "dra"))

    assert wait_for(both_legs, 10), "drv and dra do not receive both legs"
    yield d
    compose.stop("dtx", "drx", "wire")
    if stopped:
        compose.start(*stopped)
        assert wait_for(
            lambda: all(nmos.in_registry("nodes", f"nmos-{n}") for n in stopped), 30
        ), f"{stopped} did not register again"


@pytest.fixture
def link(dpdk):
    """netem and the link state of the legs to drx, undone after the test"""
    lk = Link(dpdk.compose)
    yield lk
    lk.clear()


@pytest.fixture
def dcap(dpdk, run_dir):
    """wirecap on what dtx sent (ta0, ta1) and what drx got (vrx0, vrx1)"""
    for ext in ("udp", "igmp", "arp", "pid"):
        (run_dir / f"dwire.{ext}").unlink(missing_ok=True)
    ifs = [RED[0], BLUE[0], RED[2], BLUE[2]]
    dpdk.compose.exec(
        "wire",
        "sh",
        "-c",
        'echo $$ >/run/nmos/dwire.pid && exec /opt/nmos/hooks/wirecap "$@"',
        "wirecap",
        "/run/nmos/dwire",
        *ifs,
        detach=True,
    )
    udp = run_dir / "dwire.udp"
    assert wait_for(udp.exists, 5), "no wirecap"
    # wirecap writes rows only once all its sockets are bound, and dtv and dta send
    assert wait_for(lambda: udp.stat().st_size > 0, 5, 0.02), "wirecap captures nothing"
    yield Capture(run_dir / "dwire")
    pid = (run_dir / "dwire.pid").read_text().strip()
    dpdk.compose.exec("wire", "kill", "-TERM", pid, check=False)


def mute_cycles(dpdk, dcap, media, rounds=5):
    """mute and unmute the blue leg of a sender: [(t_req, t_resp, u_req, u_resp)], once
    the capture has the blue leg after the last unmute (or TAIL_S went by)"""
    sender, _, _, blue = media
    out = []
    for _ in range(rounds):
        time.sleep(RUN_S)
        status, t_req, t_resp = dpdk.sender(sender, True, LEG2_OFF)
        assert status == 200
        time.sleep(HOLD_S)
        status, u_req, u_resp = dpdk.sender(sender, True, BOTH)
        assert status == 200
        out.append((t_req, t_resp, u_req, u_resp))
    wait_for(lambda: dcap.first(blue, BLUE[0], out[-1][2], settle=0), TAIL_S, 0.02)
    return out


def test_dpdk_video_leg_mute_pauses_the_other_leg_briefly(dpdk, dcap):
    """The mute flushes the TX ring of the muted port, 1024 pads here, after the
    session lock is released, so the other leg sends through it: red has packets within
    the pads of blue in at least one of the five mutes (a flush may fall in its frame
    gap). With the flush under the lock it has none, as it waits for the lock. Red's
    largest gap during the call is its frame gap, 1.8 ms in 40 mutes, and 1.8 to 3.4 ms
    with the flush under the lock: the limit, 5 ms, the one of the audio twin, catches a
    stall of the other leg, not the lock."""
    _, _, red, blue = VIDEO
    during = []
    for t_req, t_resp, u_req, u_resp in mute_cycles(dpdk, dcap, VIDEO):
        assert dcap.pkts(blue, BLUE[0], t_resp, u_req, settle=0) == 0
        assert dcap.pkts(PAD, BLUE[0], t_req, t_resp, settle=0) > 0, "no flush"
        # red sends while blue flushes: its rows that lie within the pads of blue
        pads = dcap.rows(PAD, BLUE[0], t_req, t_resp, settle=0)
        f0, f1 = min(r[0] for r in pads), max(r[1] for r in pads)
        rows = dcap.rows(red, RED[0], f0, f1, settle=0)
        during.append(sum(r[2] for r in rows if f0 <= r[0] and r[1] <= f1))
        assert dcap.pkts(PAD, RED[0], t_req, t_resp, settle=0) == 0
        pause = dcap.max_gap(red, RED[0], t_req, t_resp + 0.002, settle=0)
        assert pause is not None, "red sent nothing during the call"
        assert pause <= 0.005, f"red paused {pause * 1e3:.1f} ms"
        # the unmute starts the leg at a frame built after it: 24 to 62 ms measured
        resume = dcap.first(blue, BLUE[0], u_req, settle=0)
        assert resume is not None and resume - u_resp <= 3 * FRAME_S
    # a flush may fall in the frame gap of red, not in all five
    assert any(during), f"red sent nothing during the flush of blue: {during}"


def test_dpdk_audio_leg_mute_keeps_the_other_leg(dpdk, dcap):
    """An st30 mute drops the packets of the port at their time and flushes nothing:
    the other leg keeps its 1 ms packets (largest gap 1.01 ms in 40 mutes)."""
    _, _, red, blue = AUDIO
    for t_req, t_resp, u_req, u_resp in mute_cycles(dpdk, dcap, AUDIO):
        assert dcap.pkts(blue, BLUE[0], t_resp, u_req, settle=0) == 0
        assert dcap.pkts(PAD, BLUE[0], t_req, t_resp, settle=0) == 0
        gap = dcap.max_gap(red, RED[0], t_req, t_resp + 0.002, settle=0)
        assert gap is not None, "red sent nothing during the call"
        assert gap <= 0.005, f"red paused {gap * 1e3:.1f} ms"
        # what was built before the unmute, fifo_size (10 ms), is dropped: 9 to 11 ms
        resume = dcap.first(blue, BLUE[0], u_req, settle=0)
        assert resume is not None and resume - u_resp <= 0.030


@pytest.mark.parametrize("media", [VIDEO, AUDIO], ids=["video", "audio"])
def test_dpdk_disable_sends_nothing_after_the_response(dpdk, dcap, media):
    tx, _, red, blue = media
    legs = ((red, RED), (blue, BLUE))
    for _ in range(3):
        time.sleep(RUN_S)
        status, _, t_off = dpdk.sender(tx, False)
        assert status == 200
        time.sleep(HOLD_S)
        status, t_on, _ = dpdk.sender(tx, True, BOTH)
        assert status == 200
        for group, (ta, _, _) in legs:
            assert dcap.pkts(group, ta, t_off, t_on, settle=0) == 0
    wait_for(
        lambda: all(dcap.last(g, ta, t_on, settle=0) for g, (ta, _, _) in legs),
        TAIL_S,
        0.02,
    )
    for group, (ta, _, _) in legs:
        assert dcap.last(group, ta, t_on) is not None, "no packet after the enable"


@pytest.fixture
def dtu(dpdk):
    """dtu on its first group, disabled after the test"""
    groups = ("239.40.0.3", "239.40.0.13")
    assert dpdk.sender("dtu", True, [{"destination_ip": groups[0]}])[0] == 200
    yield groups
    assert dpdk.sender("dtu", False)[0] == 200


def test_dpdk_retarget_tail_of_a_live_sender(dpdk, dcap, dtu):
    """A plain destination update has no fence: what the session ring holds, built to
    the old header, still leaves at its time. 226 to 264 packets (the ring holds 256
    of this format) and up to 22.6 ms after the 200 in 40 updates. The limits are
    512 packets, the most the ring holds, and one frame time."""
    time.sleep(STEADY_S)
    events = []
    for i in range(1, 5):
        old, new = dtu[(i - 1) % 2], dtu[i % 2]
        status, t_req, t_resp = dpdk.sender("dtu", True, [{"destination_ip": new}])
        assert status == 200
        events.append((old, new, t_req, t_resp))
        time.sleep(HOLD_S)
    time.sleep(TAIL_S)
    for k, (old, new, t_req, t_resp) in enumerate(events):
        until = events[k + 1][2] if k + 1 < len(events) else None
        tail = dcap.pkts(old, RED[0], t_resp, until, settle=0)
        last = dcap.last(old, RED[0], t_req, until, settle=0)
        first = dcap.first(new, RED[0], t_req, settle=0)
        assert tail <= 512, f"{tail} packets to {old} after the 200"
        assert last is not None and last - t_resp <= FRAME_S, (last, t_resp)
        # the new group follows the tail: 19.6 to 22.9 ms after the 200
        assert first is not None and first - t_resp <= 2 * FRAME_S, (first, t_resp)


def test_dpdk_retarget_while_disabled_sends_nothing_to_the_old_group(dpdk, dcap, dtu):
    for i in range(1, 5):
        old, new = dtu[(i - 1) % 2], dtu[i % 2]
        time.sleep(RUN_S)
        assert dpdk.sender("dtu", False)[0] == 200
        assert dpdk.sender("dtu", False, [{"destination_ip": new}])[0] == 200
        status, t_on, _ = dpdk.sender("dtu", True)
        assert status == 200
        time.sleep(WATCH_S)
        assert dcap.pkts(old, RED[0], t_on, settle=0) == 0, f"{old} after the enable"
        assert dcap.last(new, RED[0], t_on, settle=0) is not None


def test_dpdk_receiver_leg_detach_keeps_the_other_leg(dpdk, dcap):
    """A detach and an attach of the blue leg: IGMP on blue only, and no frame or audio
    packet lost, delivered twice or out of order. An update slower than SLOW_UPDATE_S
    skips the test, with its time: the known MTL defect may then lose packets of the
    other leg. In 150 cycles timed apart, the 3 with a loss had a detach of 73 to 103 ms;
    on an idle host the updates take 1.5 to 5.1 ms (40 updates)."""
    for rx in ("drv", "dra"):
        for _ in range(2):
            a = dpdk.snapshot()
            status, t_req, t_off = dpdk.receiver(rx, True, LEG2_OFF)
            assert status == 200
            time.sleep(HOLD_S)
            status, u_req, t_on = dpdk.receiver(rx, True, BOTH)
            assert status == 200
            took = max(t_off - t_req, t_on - u_req)
            time.sleep(ATTACH_SETTLE_S)
            b = dpdk.snapshot()
            d = dpdk.delta(a, b, rx)
            assert d["dup"] == 0 and d["back"] == 0, d
            if took > SLOW_UPDATE_S:
                pytest.skip(
                    f"{rx}: an update took {took * 1e3:.0f} ms, over the "
                    f"{SLOW_UPDATE_S * 1e3:.0f} ms of this test: the host is loaded"
                )
            assert d["lost"] == 0 and d["unrecovered"] == 0, d
            assert dcap.igmp(RED[2], t_req) == [], "the red leg left or joined"
            assert len(dcap.igmp(BLUE[2], t_req)) >= 2, "no leave and join on blue"


@pytest.fixture
def drv_on_dts(dpdk, link):
    """drv receives dts on both legs, and dtv again after the test"""
    dpdk.cmd("dtx", "shift dts 0")
    assert dpdk.sender("dts", True, BOTH)[0] == 200
    assert dpdk.connect("drv", "dts") == 200
    assert wait_for(lambda: dpdk.snapshot()["drv"]["tag"] == "dts", 5)
    yield dpdk
    dpdk.cmd("dtx", "shift dts 0")
    assert dpdk.connect("drv", "dtv") == 200
    assert dpdk.sender("dts", False)[0] == 200


# the RX guard takes a stream behind on every port at its 20th frame behind: 19 lost
GUARD_LOST = 19


@pytest.mark.parametrize("blue_ms", [0, 20], ids=["legs_on_time", "blue_20ms_late"])
def test_dpdk_rtp_timestamps_going_back(drv_on_dts, link, blue_ms):
    """dts goes on a clock 1 s behind (a sender restart on another clock) and then back:
    drv drops the frames behind until the guard takes the stream, then receives again,
    with no frame twice or out of order, also with one leg late. 19 frames lost for
    jumps of 1 s and 1 h, 0 forward, in 2 runs measured each."""
    dpdk = drv_on_dts
    if blue_ms:
        link.netem("blue", "delay", f"{blue_ms}ms", "limit", "100000")
        time.sleep(NETEM_SETTLE_S)
    for shift in (1000, 0):
        a = dpdk.snapshot()
        dpdk.cmd("dtx", f"shift dts {shift}")
        time.sleep(SHIFT_S)
        d = dpdk.delta(a, dpdk.snapshot(), "drv")
        assert d["dup"] == 0 and d["back"] == 0, (shift, d)
        lost = GUARD_LOST if shift else 0
        assert lost - 1 <= d["lost"] <= lost + 1, (shift, d)


# netem on the way to drx, the blue leg the one netem delays: (spec, whether audio is
# inside its window). The st30 window ends with the frame (see the xfail below): with
# loss on red, audio holds only with blue on time.
IMPAIRMENTS = {
    "blue_lost": ([("blue", "loss", "100%")], True),
    "red_loss_10": ([("red", "loss", "10%")], True),
    "blue_reordered": (
        [("blue", "delay", "1ms", "reorder", "25%", "50%", "limit", "100000")],
        True,
    ),
    "blue_duplicated": ([("blue", "duplicate", "5%")], True),
    "red_loss_blue_20ms_late": (
        [("red", "loss", "1%"), ("blue", "delay", "20ms", "limit", "100000")],
        False,
    ),
}


@pytest.mark.parametrize("case", sorted(IMPAIRMENTS))
def test_dpdk_redundancy_under_impairment(dpdk, link, case):
    """One leg impaired, the other clean or with a loss the impaired one covers:
    no frame lost, delivered twice or out of order (none in 2 x 8 s measured)."""
    specs, audio = IMPAIRMENTS[case]
    for leg, *spec in specs:
        link.netem(leg, *spec)
    a = dpdk.snapshot()
    time.sleep(IMPAIRED_S)
    b = dpdk.snapshot()
    link.clear()
    for rx in ("drv", "dra"):
        d = dpdk.delta(a, b, rx)
        assert d["frames"] > 0, (rx, d)
        assert d["dup"] == 0 and d["back"] == 0, (rx, d)
        if rx == "drv" or audio:
            assert d["lost"] == 0 and d["unrecovered"] == 0, (rx, d)


@pytest.mark.xfail(
    strict=True,
    reason="MTL library: st30 RX closes its open frame when the leading leg starts the "
    "next one, so a later copy of the other leg cannot fill it; passes once st30 RX "
    "keeps a frame open for the copies of the late leg",
)
def test_dpdk_audio_redundancy_with_a_late_leg(dpdk, link):
    """ST 2022-7 audio with the blue leg 5 ms behind and 1 % loss on red: 42 and 49
    frames lost for 80 and 98 losses of red in 2 x 9 s measured, half of them, as the
    copy of a packet in the first half of a frame comes in time."""
    link.netem("red", "loss", "1%")
    link.netem("blue", "delay", "5ms", "limit", "100000")
    a = dpdk.snapshot()
    time.sleep(IMPAIRED_S)
    b = dpdk.snapshot()
    d = dpdk.delta(a, b, "dra")
    assert d["lost"] == 0 and d["unrecovered"] == 0, d


@pytest.mark.parametrize("leg", ["blue", "red"])
def test_dpdk_redundancy_over_a_link_down(dpdk, link, leg):
    """The carrier of one port of drx goes down for 3 s and comes back."""
    a = dpdk.snapshot()
    link.set_up(leg, False)
    time.sleep(LINK_DOWN_S)
    b = dpdk.snapshot()
    link.set_up(leg, True)
    for rx in ("drv", "dra"):
        d = dpdk.delta(a, b, rx)
        assert d["frames"] > 0 and d["lost"] == 0, (rx, d)
        assert d["dup"] == 0 and d["back"] == 0, (rx, d)
    time.sleep(LINK_UP_S)
    c = dpdk.snapshot()
    time.sleep(BACK_COUNT_S)
    e = dpdk.snapshot()
    for rx in ("drv", "dra"):
        assert min(dpdk.delta(c, e, rx)["pkts"]) > 0, f"{rx}: a leg did not come back"
        # a stall during the down is counted at the first frame after it
        d = dpdk.delta(a, e, rx)
        assert d["lost"] == 0, (rx, d)
