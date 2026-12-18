# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
"""The NMOS APIs, the files of the test nodes and the wire capture of the e2e tests.

The nodes are mtl_nmos_test_node (tests/tools): its senders send a moving pattern
whatever the NMOS state, its receivers count frames and record the sender of the
last one (a tag in the frame). Each node writes /run/nmos/<name>.json (stats) and
<name>.igmp (a copy of /proc/net/igmp); the run directory is shared with the host.
"""

import json
import re
import time
from pathlib import Path

import requests

REGISTRY = "http://198.18.10.2:8010/x-nmos/query/v1.3"
NODES = {
    "tx": "http://198.18.10.11:3212",
    "rx": "http://198.18.10.11:3213",
    "rxu": "http://198.18.10.13:3212",
    "txu": "http://198.18.10.15:3212",
    "txp": "http://198.18.10.16:3212",
    "dut": "http://198.18.10.21:3212",
    "dtx": "http://198.18.10.31:3214",
    "drx": "http://198.18.10.31:3215",
}
# the test pattern runs at 25 frames per second
FRAME_S = 0.04
# wirecap writes a row 2 ms after its millisecond, at its next 20 ms sweep: a read
# this long after a packet sees it
WIRECAP_FLUSH_S = 0.3
# frames counted for one look at a receiver: 50 frames
COUNT_S = 2.0
# before a count of silence: what MTL queued or had in flight drains first
DRAIN_S = 1.5
# the nodes write their stats file once a second
STATS_WAIT_S = 3.0
LEAVE = ("TO_IN", "BLOCK", "v2-leave")  # TO_IN {} is the IGMPv3 leave
JOIN = ("TO_EX", "ALLOW", "v2-report")


def wait_for(fn, timeout=10.0, period=0.25):
    """The first true value of fn() within timeout, else its last value."""
    end = time.time() + timeout
    while True:
        v = fn()
        if v or time.time() > end:
            return v
        time.sleep(period)


def next_stats(path: Path, timeout=STATS_WAIT_S):
    """The stats file of a node at its first write after this call."""
    since = time.time()
    fresh = wait_for(
        lambda: path.exists() and path.stat().st_mtime > since, timeout, 0.05
    )
    assert fresh, f"{path.name} not written within {timeout} s"
    return json.loads(path.read_text())


def rss_kb(run_dir, node):
    """VmRSS of the node, from the first write of its stats file after the call"""
    return next_stats(run_dir / f"{node}.json")["proc"]["rss_kb"]


class Nmos:
    def __init__(self, run_dir: Path):
        self.run = run_dir
        self.http = requests.Session()
        # the hosts of the tests are on internal networks: never use a proxy
        self.http.trust_env = False
        self.last = {}

    # ---------------------------------------------------------- HTTP

    def get(self, url):
        return self.http.get(url, timeout=5)

    def jget(self, url):
        r = self.get(url)
        r.raise_for_status()
        return r.json()

    def patch(self, url, body):
        """(status, body); self.last has the wall clock of the request and response."""
        self.last["t_req"] = time.time()
        r = self.http.patch(url, json=body, timeout=10)
        self.last["t_resp"] = time.time()
        try:
            return r.status_code, r.json()
        except ValueError:
            return r.status_code, r.text

    def conn(self, node, kind, rid, endpoint=""):
        base = NODES[node] + "/x-nmos/connection/v1.1/single"
        return f"{base}/{kind}/{rid}/{endpoint}"

    def resources(self, node, typ):
        return self.jget(f"{NODES[node]}/x-nmos/node/v1.3/{typ}/")

    def id_of(self, node, typ, label):
        for r in self.resources(node, typ):
            if r["label"] == label:
                return r["id"]
        raise KeyError(f"{node} has no {typ} {label}")

    def registered(self, typ):
        return {r["label"]: r for r in self.jget(f"{REGISTRY}/{typ}/")}

    def in_registry(self, typ, label):
        try:
            return label in self.registered(typ)
        except requests.RequestException:
            return False

    def active(self, node, kind, rid):
        return self.jget(self.conn(node, kind, rid, "active"))

    def sdp(self, sender_id, node="tx"):
        return self.get(self.conn(node, "senders", sender_id, "transportfile")).text

    def connect_body(self, sender_id, sdp, enable=True):
        return {
            "sender_id": sender_id,
            "master_enable": enable,
            "activation": {"mode": "activate_immediate"},
            "transport_file": {"type": "application/sdp", "data": sdp},
        }

    def enable_body(self, enable, legs=None):
        body = {"master_enable": enable, "activation": {"mode": "activate_immediate"}}
        if legs is not None:
            body["transport_params"] = legs
        return body

    def connect(self, rx, sender, rx_node="rx"):
        """PATCH receiver rx with the SDP of sender: the status."""
        sid = self.id_of("tx", "senders", sender)
        rid = self.id_of(rx_node, "receivers", rx)
        url = self.conn(rx_node, "receivers", rid, "staged")
        return self.patch(url, self.connect_body(sid, self.sdp(sid)))[0]

    # ---------------------------------------------------------- node files

    def stats(self, node):
        try:
            data = json.loads((self.run / f"{node}.json").read_text())
        except (OSError, ValueError):
            return {}
        return {s["name"]: s for s in data["sessions"]}

    def frames(self, node, name, secs=COUNT_S):
        """(frames delivered in secs, tag of the last frame, frames lost in secs)"""
        a = self.stats(node).get(name, {})
        time.sleep(secs)
        b = self.stats(node).get(name, {})
        lost = b.get("lost", 0) - a.get("lost", 0)
        return b.get("frames", 0) - a.get("frames", 0), b.get("tag"), lost

    def receiving(self, node, name, tag=None, secs=1.5):
        n, t, _ = self.frames(node, name, secs)
        return n > 0 and (tag is None or t == tag)

    def wait_receiving(self, node, name, tag, timeout=15.0):
        return wait_for(lambda: self.receiving(node, name, tag), timeout, 0)

    def silent(self, node, name, settle=DRAIN_S, secs=2.5):
        time.sleep(settle)
        return self.frames(node, name, secs)[0] == 0

    def igmp_groups(self, node):
        """/proc/net/igmp of the node: {interface: [groups]}"""
        out, dev = {}, None
        try:
            lines = (self.run / f"{node}.igmp").read_text().splitlines()[1:]
        except FileNotFoundError:  # the node has not written it yet
            return out
        for ln in lines:
            m = re.match(r"^\d+\s+(\S+)\s*:", ln)
            if m:
                dev = m.group(1)
                out[dev] = []
                continue
            m = re.match(r"^\s+([0-9A-F]{8})\s", ln)
            if m and dev:
                h = m.group(1)
                ip = ".".join(str(int(h[i : i + 2], 16)) for i in (6, 4, 2, 0))
                if not ip.startswith("224.0.0."):
                    out[dev].append(ip)
        return out

    def log(self, node):
        try:
            return (self.run / f"{node}.log").read_text(errors="replace")
        except FileNotFoundError:  # the node has not started yet
            return ""


class Wire:
    """Reader of tests/tools/wirecap: <prefix>.udp has one line per flow and ms,
    <prefix>.igmp one line per IGMP packet; times are CLOCK_REALTIME."""

    def __init__(self, prefix: Path, ifs):
        self.prefix = prefix
        self.ifs = ifs  # {"red": ifname, "blue": ifname} in the media namespace

    def _lines(self, ext):
        try:
            return (self.prefix.parent / f"{self.prefix.name}.{ext}").read_text()
        except FileNotFoundError:  # wirecap has not started yet
            return ""

    def udp(self, dst, port=None, leg=None, after=0.0, settle=WIRECAP_FLUSH_S):
        """[(first, last, pkts)] of the outgoing buckets of a flow later than after"""
        time.sleep(settle)
        rows = []
        for ln in self._lines("udp").splitlines():
            w = ln.split()
            if len(w) < 7 or w[2] != "out" or w[3] != dst:
                continue
            if (port and int(w[4]) != port) or (leg and w[1] != self.ifs[leg]):
                continue
            if float(w[0]) > after:
                rows.append((float(w[6]), float(w[0]), int(w[5])))
        return rows

    def pkts(self, dst, port=None, leg=None, after=0.0, settle=WIRECAP_FLUSH_S):
        return sum(r[2] for r in self.udp(dst, port, leg, after, settle))

    def last(self, dst, port=None, leg=None, after=0.0, settle=WIRECAP_FLUSH_S):
        """seconds from after to the last packet of a flow, None: no packet after it"""
        rows = self.udp(dst, port, leg, after, settle)
        return max(r[1] for r in rows) - after if rows else None

    def igmp(self, group, leg=None, after=0.0, kinds=LEAVE + JOIN):
        """[(time, record)] of the outgoing IGMP records of group later than after"""
        out = []
        for ln in self._lines("igmp").splitlines():
            w = ln.split()
            if len(w) < 5 or w[2] != "out" or float(w[0]) <= after:
                continue
            if leg and w[1] != self.ifs[leg]:
                continue
            recs = (
                list(zip(w[4::2], w[5::2])) if w[3] == "v3-report" else [(w[3], w[4])]
            )
            out += [(float(w[0]), r) for r, g in recs if g == group and r in kinds]
        return out
