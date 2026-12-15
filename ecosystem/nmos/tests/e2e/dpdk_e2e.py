# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
"""The DPDK data path of the e2e tests: dtx and drx on dpdk_af_packet ports over a
bridge per leg in the network namespace of "wire" (env/wire.sh); the capture of those
links and tc netem on them.

A packet that dtx sends on vtx<n> enters the bridge at ta<n> ("in" there: what dtx
sent, when), leaves it at ra<n>, after the netem of that leg, and enters drx at vrx<n>
("in" there: what drx got). The af_packet PMD bypasses the qdisc and the capture
taps of its own interface, so nothing is seen "out" on vtx<n>.
"""

import time
from pathlib import Path

from nmos_e2e import WIRECAP_FLUSH_S

# leg: (the bridge port of dtx, the bridge port of drx, the end of drx)
LEGS = {"red": ("ta0", "ra0", "vrx0"), "blue": ("ta1", "ra1", "vrx1")}
PAD = "0.0.0.0"  # the flow wirecap gives MTL's TX flush pads


class Link:
    """tc netem and the link state of the legs to drx, inside wire."""

    def __init__(self, compose):
        self.compose = compose

    def netem(self, leg, *spec):
        """netem on the way of leg to drx, e.g. netem("blue", "loss", "10%")"""
        ra = LEGS[leg][1]
        self.compose.exec(
            "wire", "tc", "qdisc", "replace", "dev", ra, "root", "netem", *spec
        )

    def set_up(self, leg, up):
        """ra<n> down takes the carrier of vrx<n>, the port of drx, down"""
        state = "up" if up else "down"
        self.compose.exec("wire", "ip", "link", "set", LEGS[leg][1], state)

    def clear(self):
        for leg, (_, ra, _) in LEGS.items():
            self.compose.exec(
                "wire", "tc", "qdisc", "del", "dev", ra, "root", check=False
            )
            self.set_up(leg, True)


class Capture:
    """Reader of tests/tools/wirecap on ta0, ta1, vrx0 and vrx1. <prefix>.udp has one
    row per flow, interface, direction and ms: (last, pkts, first, largest gap to the
    packet before). Times are CLOCK_REALTIME."""

    def __init__(self, prefix: Path):
        self.prefix = prefix

    def _text(self, ext):
        try:
            return (self.prefix.parent / f"{self.prefix.name}.{ext}").read_text()
        except FileNotFoundError:  # wirecap has not started yet
            return ""

    def rows(self, dst, ifname, after=0.0, before=None, settle=WIRECAP_FLUSH_S):
        """(first, last, pkts, gap s) of the incoming rows of a flow with a packet
        later than after and, if given, one earlier than before"""
        time.sleep(settle)
        out = []
        for ln in self._text("udp").splitlines():
            w = ln.split()
            if len(w) < 8 or w[1] != ifname or w[2] != "in" or w[3] != dst:
                continue
            first, last = float(w[6]), float(w[0])
            if last > after and (before is None or first < before):
                out.append((first, last, int(w[5]), float(w[7]) / 1e6))
        return sorted(out)

    def pkts(self, dst, ifname, after=0.0, before=None, settle=WIRECAP_FLUSH_S):
        """packets of the rows that end later than after: 0 is exact, more is an
        upper bound by the packets of the row that holds after"""
        return sum(r[2] for r in self.rows(dst, ifname, after, before, settle))

    def last(self, dst, ifname, after=0.0, before=None, settle=WIRECAP_FLUSH_S):
        """the time of the last packet of a flow later than after, None: none"""
        rows = self.rows(dst, ifname, after, before, settle)
        return max(r[1] for r in rows) if rows else None

    def first(self, dst, ifname, after=0.0, settle=WIRECAP_FLUSH_S):
        """the time of the first row of a flow that starts later than after"""
        starts = [r[0] for r in self.rows(dst, ifname, after, None, settle)]
        starts = [t for t in starts if t > after]
        return min(starts) if starts else None

    def max_gap(self, dst, ifname, t0, t1, settle=WIRECAP_FLUSH_S):
        """the largest gap between two packets of a flow, of the rows in [t0, t1]"""
        rows = self.rows(dst, ifname, t0, t1, settle)
        return max((r[3] for r in rows), default=None)

    def igmp(self, ifname, after=0.0):
        """the outgoing IGMP lines of an interface later than after"""
        out = []
        for ln in self._text("igmp").splitlines():
            w = ln.split()
            if len(w) >= 4 and w[1] == ifname and w[2] == "out" and float(w[0]) > after:
                out.append(ln)
        return out
