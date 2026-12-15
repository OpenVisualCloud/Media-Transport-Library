#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
"""Fuzzer of the NMOS Node API (IS-04 v1.3) and Connection API (IS-05 v1.1) of one node.

It sends raw HTTP to one node and checks after every 10 cases that the node still
answers, is still registered, and has no new sanitizer report in its log. After each race
case and at the end it checks that /active matches the last plan that the node logged for
MTL and that MTL did not refuse; it does not read what MTL applied. The run is
deterministic for a seed and a case count (not for a duration). test_fuzz.py runs a short
fixed-seed run in the nightly e2e tests; a campaign runs for minutes:

  nmos_fuzz.py --node http://198.18.10.21:3212 --registry http://198.18.10.2:8010 \\
      --log /tmp/mtl-nmos/dut.log --stats /tmp/mtl-nmos/dut.json \\
      --schemas <is-05 v1.1 APIs/schemas> --seed 1 --duration 1800 --out results/

Cases (--only): get, json, syntax, sdp, head, race. Without --schemas the bodies are
built from the node's own /staged and /constraints; with --schemas the values also follow
the IS-05 JSON schemas (types, enums, ranges, patterns), with only the transport
parameters that the node stages.
"""

import argparse
import contextlib
import json
import random
import re
import socket
import sys
import threading
import time
from collections import Counter
from pathlib import Path

CN = "/x-nmos/connection/v1.1"
NODE = "/x-nmos/node/v1.3"
SANITIZER = re.compile(rb"ERROR: \w+Sanitizer|runtime error:")
CATEGORIES = (
    "get",
    "json",
    "syntax",
    "sdp",
    "head",
    "race",
)
# the mix: a race case takes about a second
WEIGHTS = {"get": 20, "json": 35, "syntax": 15, "sdp": 15, "head": 12, "race": 1}
# a 5xx that an activation may answer: MTL refused the update (activation.cpp fail())
MTL_FAILED = re.compile(r"^MTL \w+ failed")
# sent 0.1 s after a refused head: the listener answers a refusal at its next 4 KiB
# read
FILL = b"\r\n" + b"0" * 8192
# a mismatch of /active counts only if it is still there this long later: a request
# that the fuzzer gave up on may still be in flight
IN_FLIGHT_S = 3.0
# after the threads of a race case: a failed activation and rollback commits
# master_enable false in a task after its answer
RACE_SETTLE_S = 0.2
# after the last case: the requests that it gave up on finish before the end checks
END_SETTLE_S = 1.5


# ------------------------------------------------------------------- HTTP


class Answer:
    def __init__(self, status=None, head=b"", body=b"", secs=0.0, error=None):
        self.status, self.head, self.body, self.secs, self.error = (
            status,
            head,
            body,
            secs,
            error,
        )

    def json(self):
        try:
            return json.loads(self.body)
        except ValueError:
            return None


def request(method, path, body=None, headers=(), length=True):
    """the bytes of one request; body is bytes or a JSON-able value"""
    if body is not None and not isinstance(body, bytes):
        body = json.dumps(body).encode()
    lines = [f"{method} {path} HTTP/1.1", "Host: nmos"]
    lines += list(headers)
    if body is not None:
        if not any(h.lower().startswith("content-type:") for h in headers):
            lines.append("Content-Type: application/json")
        if length:
            lines.append(f"Content-Length: {len(body)}")
    raw = ("\r\n".join(lines) + "\r\n\r\n").encode("utf-8", "surrogateescape")
    return raw + (body or b"")


def exchange(host, port, raw, timeout=5.0, chunks=None):
    """send raw (or the chunks, with a pause each) and read one answer"""
    t0 = time.monotonic()
    head_only = raw.startswith(b"HEAD ")
    try:
        s = socket.create_connection((host, port), timeout=timeout)
    except OSError as e:
        return Answer(secs=time.monotonic() - t0, error=f"connect: {e}")
    with s:
        # the node may answer and close before it has read everything
        with contextlib.suppress(TimeoutError, ConnectionError):
            if chunks:
                for c, pause in chunks:
                    s.sendall(c)
                    time.sleep(pause)
            else:
                s.sendall(raw)
        data, need = b"", None
        try:
            while True:
                if need is None and b"\r\n\r\n" in data:
                    head, rest = data.split(b"\r\n\r\n", 1)
                    m = re.search(rb"(?im)^content-length:\s*(\d+)", head)
                    need = (
                        len(head) + 4 + (int(m.group(1)) if m and not head_only else 0)
                    )
                if need is not None and len(data) >= need:
                    break
                b = s.recv(65536)
                if not b:
                    break
                data += b
        except socket.timeout:
            return Answer(secs=time.monotonic() - t0, error="timeout", head=data[:200])
        except OSError as e:
            if not data:
                return Answer(secs=time.monotonic() - t0, error=f"reset: {e}")
    secs = time.monotonic() - t0
    if b"\r\n\r\n" not in data:
        return Answer(secs=secs, error="no answer" if not data else "short head")
    head, body = data.split(b"\r\n\r\n", 1)
    words = head.split(b"\r\n")[0].split()
    status = int(words[1]) if len(words) > 1 and words[1].isdigit() else None
    return Answer(status, head, body, secs, None if status else "bad status line")


def get_json(host, port, path, timeout=5.0):
    a = exchange(host, port, request("GET", path), timeout)
    return a.json() if a.status == 200 else None


# ------------------------------------------------------------------- schemas


class Schemas:
    """The IS-05 schemas of one directory, enough of JSON schema draft 4 to make values"""

    def __init__(self, directory):
        self.dir = Path(directory) if directory else None
        self.docs = {}

    def load(self, name):
        if not self.dir:
            return None
        if name not in self.docs:
            try:
                self.docs[name] = json.loads((self.dir / name).read_text())
            except (OSError, ValueError):
                self.docs[name] = None
            # the node has RTP senders and receivers only: the other transports of the
            # anyOf would accept any parameters
            if name.endswith("_transport_params.json") and self.docs[name]:
                rtp = name.replace(".json", "_rtp.json")
                self.docs[name] = {"type": "array", "items": {"$ref": rtp}}
        return self.docs[name]

    def resolve(self, s):
        while isinstance(s, dict) and "$ref" in s:
            s = self.load(s["$ref"].split("#")[0]) or {}
        return s

    def make(self, rng, s, hints, key=None, depth=0):
        """a valid value of schema s; hints[key] overrides strings and numbers"""
        s = self.resolve(s)
        if key in hints and not isinstance(hints[key], dict):
            pool = hints[key]
            return rng.choice(pool) if isinstance(pool, list) else pool
        for k in ("anyOf", "oneOf"):
            if k in s:
                opts = [self.resolve(o) for o in s[k]]
                rtp = [o for o in opts if "rtp" in json.dumps(o.get("items", {}))]
                pick = rtp[0] if rtp else rng.choice(opts)
                merged = {**{x: y for x, y in s.items() if x != k}, **pick}
                return self.make(rng, merged, hints, key, depth)
        if "enum" in s:
            return rng.choice(s["enum"])
        t = s.get("type", "object")
        if isinstance(t, list):
            t = rng.choice(t)
        if t == "object" and depth < 6:
            out = {}
            for p, ps in s.get("properties", {}).items():
                if p in s.get("required", []) or rng.random() < 0.6:
                    out[p] = self.make(rng, ps, hints, p, depth + 1)
            return out
        if t == "array" and depth < 6:
            n = hints.get("legs", 1) if key == "transport_params" else rng.randint(0, 2)
            return [
                self.make(rng, s.get("items", {}), hints, None, depth + 1)
                for _ in range(n)
            ]
        if t == "integer":
            return rng.randint(s.get("minimum", 0), s.get("maximum", 65535))
        if t == "number":
            return rng.uniform(s.get("minimum", 0), s.get("maximum", 1e6))
        if t == "boolean":
            return rng.random() < 0.5
        if t == "null":
            return None
        if s.get("format") == "ipv4":
            return f"239.{rng.randint(30, 35)}.{rng.randint(0, 3)}.{rng.randint(1, 9)}"
        if s.get("format") == "ipv6":
            return "ff0e::1"
        if s.get("pattern") == "^auto$":
            return "auto"
        if s.get("pattern", "").startswith("^[0-9]+:[0-9]+$"):
            return f"{rng.randint(0, 2**40)}:{rng.randint(0, 999999999)}"
        return "x" * rng.randint(0, 8)


# ------------------------------------------------------------------- values

BOUNDARY_INTS = [
    -1,
    0,
    1,
    65535,
    65536,
    2**31 - 1,
    2**31,
    2**32,
    2**53 + 1,
    2**63 - 1,
    2**63,
    2**64,
    -(2**63) - 1,
    10**400,
]
WEIRD_STRINGS = [
    "",
    "auto",
    "AUTO",
    " auto",
    "0.0.0.0",
    "255.255.255.255",
    "239.255.255.255",
    "224.0.0.1",
    "127.0.0.1",
    "1.2.3",
    "1.2.3.4.5",
    "256.1.1.1",
    "01.02.03.04",
    "0x7f.1.1.1",
    "::1",
    "ff02::1",
    "239.1.1.1/32",
    "239.1.1.1\x00",
    "‮239.1.1.1",
    "\ud800",
    "%s%n%x",
    "../../etc/passwd",
    "0:0",
    "-1:0",
    "1:-1",
    "99999999999999999999999999:0",
    "1:9999999999",
    "a" * 8192,
    "a" * 8193,
    "\\" * 4000,
    "é" * 3000,
    "1" * 7000 + ":" + "1" * 1000,
]


def wrong_value(rng, keep=None):
    """a value of a type or range the schema does not allow (for most keys)"""
    pool = [
        None,
        True,
        False,
        [],
        {},
        [1, 2],
        {"a": 1},
        1.5,
        -0.0,
        1e308,
        -1e308,
    ]
    pool += BOUNDARY_INTS + WEIRD_STRINGS
    v = rng.choice(pool)
    return v if v != keep else "x"


def mutate_tree(rng, doc, n):
    """n random edits deep in a JSON value: replace, delete, add, retype"""
    doc = json.loads(json.dumps(doc))
    for _ in range(n):
        path, node = [], doc
        while isinstance(node, (dict, list)) and node and rng.random() < 0.7:
            k = (
                rng.choice(list(node))
                if isinstance(node, dict)
                else rng.randrange(len(node))
            )
            path.append((node, k))
            node = node[k]
        if not path:
            return wrong_value(rng)
        parent, k = path[-1]
        op = rng.random()
        if op < 0.55:
            parent[k] = wrong_value(rng, parent[k])
        elif op < 0.7 and isinstance(parent, dict):
            del parent[k]
        elif op < 0.85 and isinstance(parent, dict):
            parent[rng.choice(["x_extra", "master_enable ", "", "\u0000"])] = 1
        elif isinstance(parent, list):
            parent.extend([parent[k]] * rng.choice([1, 2, 63]))
        else:
            parent[k] = [parent[k]]
    return doc


def raw_mutations(rng, text):
    """malformed JSON from a valid document (bytes)"""
    b = text.encode()
    choice = rng.randrange(16)
    if choice == 0:
        return b[: rng.randrange(max(1, len(b)))]
    if choice == 1:
        return b + rng.choice([b"}", b",", b" x", b"\x00", b"{}"])
    if choice == 2:
        i = rng.randrange(max(1, len(b)))
        return (
            b[:i] + rng.choice([b"\xc0\xaf", b"\xff", b"\xed\xa0\x80", b"\x80"]) + b[i:]
        )
    if choice == 3:  # deep nesting, within the 4 MiB body limit
        d = rng.choice([127, 128, 129, 1000, 100000, 1000000])
        return b"[" * d + b"]" * d
    if choice == 4:
        d = rng.choice([127, 129, 50000])
        return b'{"a":' * d + b"1" + b"}" * d
    if choice == 5:  # duplicate keys
        return b'{"master_enable": true, "master_enable": false, ' + b[1:]
    if choice == 6:
        return b.replace(b"true", b"True").replace(b"null", b"NULL")
    if choice == 7:
        return b.replace(b":", b': NaN, "y":', 1)
    if choice == 8:
        return b"1" * rng.choice([400, 5000, 100000])
    if choice == 9:
        return b'"' + b"\\u" * rng.choice([10, 3000]) + b'"'
    if choice == 10:
        return b"// comment\n" + b
    if choice == 11:
        return b.replace(b"{", b"{" + b'"k":1,' * 20000, 1)
    if choice == 12:
        return b'{"master_enable": tru'
    if choice == 13:
        return b'"' + b"a" * rng.choice([8192, 8193, 65536]) + b'"'
    if choice == 14:
        return b"\xef\xbb\xbf" + b
    return bytes(rng.randrange(256) for _ in range(rng.randrange(1, 64)))


# ------------------------------------------------------------------- SDP


def mutate_sdp(rng, sdp):
    lines = sdp.replace("\r\n", "\n").split("\n")
    lines = [ln for ln in lines if ln]
    for _ in range(rng.randint(1, 3)):
        i = rng.randrange(len(lines))
        op = rng.randrange(12)
        if op == 0:
            del lines[i]
        elif op == 1:
            lines.insert(i, lines[i])
        elif op == 2:
            lines[i] = re.sub(
                r"\d+", lambda m: str(rng.choice(BOUNDARY_INTS)), lines[i]
            )
        elif op == 3:
            lines[i] = lines[i] + rng.choice(["", " ", ";", "=", "\x00", "é", "\t"])
        elif op == 4:
            lines[i] = re.sub(
                r"(\d+\.){3}\d+", rng.choice(WEIRD_STRINGS[4:16]), lines[i]
            )
        elif op == 5:
            lines.insert(i, rng.choice(["m=video 0 RTP/AVP 96", "c=IN IP4", "a=", "x"]))
        elif op == 6:
            lines[i] = lines[i][: rng.randrange(max(1, len(lines[i])))]
        elif op == 7:
            lines.append("a=fmtp:96 " + ";".join(f"k{n}=v" for n in range(300)))
        elif op == 8:
            m = [k for k, ln in enumerate(lines) if ln.startswith("m=")]
            if m:
                lines += lines[m[0] :] * rng.choice([1, 2])
        elif op == 9:
            lines[i] = lines[i].replace(
                "fmtp:", "fmtp:" + str(rng.choice(BOUNDARY_INTS))
            )
        elif op == 10:
            lines[i] = "a=source-filter: incl IN IP4 " + rng.choice(WEIRD_STRINGS[4:16])
        else:
            lines[i] = lines[i].replace("/", "/" + rng.choice(["0", "-1", "999999"]))
    sep = rng.choice(["\r\n", "\r\n", "\n", "\r"])
    return sep.join(lines) + sep


# ------------------------------------------------------------------- the node


class Node:
    """What the fuzzer knows of the node: resources, seeds, and the oracles"""

    def __init__(self, base, registry=None, log=None, stats=None):
        hp = base.removeprefix("http://").rstrip("/").split(":")
        self.host, self.port = hp[0], int(hp[1]) if len(hp) > 1 else 80
        self.registry = registry.rstrip("/") if registry else None
        self.log = Path(log) if log else None
        self.stats = Path(stats) if stats else None
        self.log_at = self.log.stat().st_size if self.log and self.log.exists() else 0
        self.reports = []

    def x(self, raw, timeout=5.0, chunks=None):
        return exchange(self.host, self.port, raw, timeout, chunks)

    def get(self, path):
        return get_json(self.host, self.port, path)

    def discover(self):
        self.self = self.get(f"{NODE}/self") or {}
        self.senders = self.get(f"{NODE}/senders/") or []
        self.receivers = self.get(f"{NODE}/receivers/") or []
        self.label = {r["id"]: r["label"] for r in self.senders + self.receivers}
        # the node lists them in no fixed order: sorted, a seed gives one run
        self.ids = {"senders": sorted(s["id"] for s in self.senders)}
        self.ids["receivers"] = sorted(r["id"] for r in self.receivers)
        self.staged, self.constraints, self.sdps = {}, {}, []
        for kind in ("senders", "receivers"):
            for rid in self.ids[kind]:
                self.staged[rid] = self.get(f"{CN}/single/{kind}/{rid}/staged") or {}
                self.constraints[rid] = (
                    self.get(f"{CN}/single/{kind}/{rid}/constraints") or []
                )
        for sid in self.ids["senders"]:
            a = self.x(request("GET", f"{CN}/single/senders/{sid}/transportfile"))
            if a.status == 200:
                self.sdps.append(a.body.decode(errors="replace"))
        if not self.ids["senders"] and not self.ids["receivers"]:
            raise RuntimeError("the node has no senders or receivers")

    def ips(self):
        out = []
        for i in self.self.get("interfaces", []):
            out += [i.get("name", "")]
        for rid in self.ids["receivers"] + self.ids["senders"]:
            for c in self.constraints.get(rid, []):
                for k in ("interface_ip", "source_ip"):
                    out += [v for v in c.get(k, {}).get("enum", []) if v != "auto"]
        return sorted({o for o in out if re.match(r"^\d+\.\d+\.\d+\.\d+$", o)})

    # -------------------------------------------------- oracles

    def health(self):
        """problems now: no answer, not registered, a new sanitizer report"""
        problems = []
        a = self.x(request("GET", "/x-nmos/"), timeout=3)
        if a.status != 200:
            problems.append(f"node does not answer GET /x-nmos/: {a.status} {a.error}")
        if self.registry and self.self.get("id"):
            path = f"/x-nmos/query/v1.3/nodes/{self.self['id']}"
            hp = self.registry.removeprefix("http://").split(":")
            r = exchange(hp[0], int(hp[1]), request("GET", path), 3)
            if r.status != 200:
                problems.append(f"node not in the registry: {r.status} {r.error}")
        if self.log and self.log.exists():
            with self.log.open("rb") as f:
                f.seek(self.log_at)
                new = f.read()
            self.log_at += len(new)
            if SANITIZER.search(new):
                self.reports.append(new[:8000].decode(errors="replace"))
                problems.append("sanitizer report in the node log")
        return problems

    def proc(self):
        try:
            return json.loads(self.stats.read_text()).get("proc", {})
        except (OSError, ValueError, AttributeError):
            return {}

    def applied(self):
        """{resource label: the last plan MTL accepted}, from the node log (level 2)"""
        if not self.log or not self.log.exists():
            return {}
        text = self.log.read_text(errors="replace")
        last, pending = {}, {}
        for m in re.finditer(
            r"NMOS (?:INFO|ERR|WARN|DEBUG): (\S+): (activate (?:tx|rx): .*|"
            r"activation failed.*|mute of every port.*|detach of every port.*)$",
            text,
            re.M,
        ):
            name, what = m.group(1), m.group(2)
            if what.startswith("activate"):  # the attempt before it succeeded
                if name in pending:
                    last[name] = pending.pop(name)
                pending[name] = what.split(": ", 1)[1]
            elif what.startswith("activation failed: MTL"):  # MTL refused it
                pending.pop(name, None)
            elif what.startswith("activation failed"):  # refused before MTL
                if name in pending:
                    last[name] = pending.pop(name)
            else:  # the rollback failed too: every port muted or detached
                pending.pop(name, None)
                last[name] = "forced off"
        last.update(pending)
        return last

    def consistency(self):
        """/active against what MTL was last told; [] when they match. A mismatch counts
        only if it is still there 3 s later: a request given up on may be in flight."""
        problems = self._consistency()
        if problems:
            time.sleep(IN_FLIGHT_S)
            problems = self._consistency()
        return problems

    def _consistency(self):
        """The log is read after /active: a GET of /active waits for an activation in
        flight, and a log read before it would name that attempt as applied."""
        actives = {
            rid: (tx, self.get(f"{CN}/single/{kind}/{rid}/active"))
            for kind, tx in (("senders", True), ("receivers", False))
            for rid in self.ids[kind]
        }
        applied = self.applied()
        problems = []
        for rid, (tx, active) in actives.items():
            name = self.label[rid]
            if active is None or name not in applied:
                continue
            plan = applied[name]
            want = expect_plan(active, tx)
            if plan == "forced off":
                ok = not active.get("master_enable")
            else:
                ok = plan == want
            if not ok:
                problems.append(f"{name}: /active says '{want}', MTL got '{plan}'")
        return problems


def is_multicast(ip):
    m = re.match(r"^(\d+)\.\d+\.\d+\.\d+$", ip or "")
    return bool(m) and 224 <= int(m.group(1)) <= 239


def expect_plan(active, tx):
    """the describe() text of activation.cpp for an /active endpoint"""
    me = bool(active.get("master_enable"))
    legs = active.get("transport_params", [])
    r = "enable" if me else "disable"
    for leg in legs:
        on = bool(leg.get("rtp_enabled")) and me
        if tx:
            r += f" {leg.get('destination_ip')}:{leg.get('destination_port')}"
            r += "" if on else "(mute)"
        else:
            mc, src = leg.get("multicast_ip") or "", leg.get("source_ip") or ""
            if not mc and is_multicast(src):
                mc, src = src, ""
            ip = mc or src
            if not (on and ip):
                r += " detach"
                continue
            r += f" {ip}" + (f"(src {src})" if mc and src else "")
            r += f":{leg.get('destination_port')}"
    return r


# ------------------------------------------------------------------- cases


class Fuzzer:
    def __init__(self, node, rng, schemas, only=None):
        self.n, self.rng, self.sch = node, rng, schemas
        weights = dict(WEIGHTS)
        if only:
            weights = {k: weights.get(k, 1) for k in only}
        self.kinds = list(weights)
        self.weights = [weights[k] for k in self.kinds]
        self.stats = {k: Counter() for k in CATEGORIES}
        self.lat = {k: [] for k in CATEGORIES}
        self.anomalies = []
        self.case = 0

    # -------------------------------------------------- helpers

    def pick(self, kind):
        ids = self.n.ids[kind]
        return self.rng.choice(ids) if ids else None

    def hints(self, rid):
        legs = max(1, len(self.n.constraints.get(rid, [])))
        mc = [
            f"239.{self.rng.randint(30, 35)}.{self.rng.randint(0, 3)}.{k}"
            for k in (1, 2)
        ]
        ips = self.n.ips() or ["auto"]
        # an address that the schema takes and the node must refuse with a 400
        bad = self.rng.choice(WEIRD_STRINGS[4:9])
        return {
            "legs": legs,
            "destination_ip": mc + ["auto", bad],
            "multicast_ip": mc + [None, bad],
            "source_ip": ips + ["auto", bad],
            "interface_ip": ips + ["auto"],
            "destination_port": [
                20000,
                20002,
                20004,
                "auto",
                self.rng.randint(1, 65535),
            ],
            "source_port": ["auto", 5004],
            "receiver_id": [None],
            "sender_id": [None] + self.n.ids["senders"],
            "mode": ["activate_immediate"] * 3 + ["activate_scheduled_relative", None],
            "requested_time": [None, "0:0", "0:200000000"],
            "fec_enabled": [False],
            "rtcp_enabled": [False],
        }

    def stage_body(self, kind, rid):
        """a schema-valid staged PATCH for one resource"""
        legs = len(self.n.constraints.get(rid, [])) or 1
        name = (
            "sender-stage-schema.json"
            if kind == "senders"
            else "receiver-stage-schema.json"
        )
        schema = self.sch.load(name)
        if schema:
            body = self.sch.make(self.rng, schema, self.hints(rid))
        else:
            staged = self.n.staged.get(rid, {})
            body = {
                k: v
                for k, v in staged.items()
                if k in ("master_enable", "transport_params")
            }
            body["master_enable"] = self.rng.random() < 0.8
        body.setdefault("activation", {"mode": "activate_immediate"})
        if (
            isinstance(body.get("activation"), dict)
            and body["activation"].get("mode") is None
        ):
            body["activation"].pop("requested_time", None)
        tp = body.get("transport_params")
        if isinstance(tp, list) and len(tp) != legs:
            body["transport_params"] = (tp + [{} for _ in range(legs)])[:legs]
        # the schema has FEC and RTCP parameters that the node does not stage: a PATCH
        # of any of them is refused before the activation
        have = self.n.staged.get(rid, {}).get("transport_params", [])
        for leg, keys in zip(body.get("transport_params") or [], have):
            for k in [k for k in leg if k not in keys]:
                del leg[k]
        body.pop("transport_file", None)
        if kind == "receivers" and self.n.sdps and self.rng.random() < 0.5:
            body["transport_file"] = {
                "type": "application/sdp",
                "data": self.rng.choice(self.n.sdps),
            }
            body["sender_id"] = None
        return body

    def send(
        self,
        cat,
        raw,
        expect_activation=False,
        timeout=5.0,
        chunks=None,
        note="",
        hold=False,
    ):
        """one request; hold: the request is incomplete, so no answer is right"""
        a = self.n.x(raw, timeout, chunks)
        self.case += 1
        key = a.status if a.status else a.error.split(":")[0]
        self.stats[cat]["held" if hold and a.error == "timeout" else key] += 1
        self.lat[cat].append(a.secs)
        bad = None
        if hold and a.error != "timeout":
            bad = f"answer to an incomplete request: {a.status} {a.error}"
        elif hold:
            pass
        elif a.error:
            bad = a.error
        elif a.status >= 500:
            debug = (
                (a.json() or {}).get("debug") if isinstance(a.json(), dict) else None
            )
            if not (expect_activation and debug and MTL_FAILED.match(str(debug))):
                bad = f"{a.status} {str(debug)[:200]}"
        elif a.status >= 400 and not isinstance(a.json(), dict):
            # the answer to a HEAD has no body
            if not raw.startswith(b"HEAD ") and (a.status not in (404, 405) or a.body):
                bad = f"{a.status} with a body that is not a JSON error"
        if bad:
            self.anomalies.append(
                {
                    "case": self.case,
                    "cat": cat,
                    "what": bad,
                    "note": note,
                    "secs": round(a.secs, 3),
                    "request": raw[:2048].decode("utf-8", "backslashreplace"),
                    "answer": (a.head + b"\r\n\r\n" + a.body)[:1024].decode(
                        errors="replace"
                    ),
                }
            )
        return a

    # -------------------------------------------------- categories

    def c_get(self):
        rng = self.rng
        kind = rng.choice(["senders", "receivers"])
        rid = self.pick(kind) or "x"
        node_paths = [
            "self",
            "devices/",
            "sources/",
            "flows/",
            "senders/",
            "receivers/",
        ]
        paths = [
            f"{NODE}/" + rng.choice(node_paths),
            f"{NODE}/{kind}/{rid}",
            f"{NODE}/{kind}/{rid}/",
            f"{NODE}/{kind}/{rid[:-1]}0",
            f"{NODE}/{kind}/" + "a" * rng.choice([36, 2000, 2049]),
            f"{CN}/single/{kind}/{rid}/"
            + rng.choice(
                [
                    "staged",
                    "active",
                    "constraints",
                    "transportfile",
                    "transporttype",
                    "x",
                ]
            ),
            f"{CN}/bulk/{kind}",
            f"{CN}/single/",
            "/x-nmos/node/v" + rng.choice(["1.0", "1.2", "1.4", "9", ""]) + "/self",
            "/x-nmos/"
            + rng.choice(["", "connection/", "node/", "query/v1.3/nodes", "events/"]),
            f"{NODE}/senders/?paging.limit={rng.choice(BOUNDARY_INTS)}",
            f"{NODE}/{kind}/{rid}%00",
            f"{NODE}/{kind}/%2e%2e/%2e%2e/",
            f"{NODE}/{kind}/" + rng.choice(["%", "%zz", "%c0%af", "%ff", "é", "‮"]),
            "/" * rng.choice([1, 2, 2000]),
            "*",
            "http://other/x-nmos/",
        ]
        method = rng.choice(
            ["GET"] * 6 + ["HEAD", "OPTIONS", "DELETE", "TRACE", "BREW", "get"]
        )
        self.send("get", request(method, rng.choice(paths)))

    def c_json(self):
        rng = self.rng
        bulk = rng.random() < 0.2
        kind = rng.choice(["senders", "receivers"])
        rid = self.pick(kind)
        if not rid:
            return
        valid = self.stage_body(kind, rid)
        body = (
            valid if rng.random() < 0.25 else mutate_tree(rng, valid, rng.randint(1, 3))
        )
        if bulk:
            items = [{"id": rng.choice(self.n.ids[kind]), "params": body}]
            items *= rng.choice([1, 2, 3])
            if rng.random() < 0.3:
                items = mutate_tree(rng, items, 1)
            path, method = f"{CN}/bulk/{kind}", "POST"
            body = items
        else:
            path = f"{CN}/single/{kind}/{rid}/staged"
            method = "PATCH" if rng.random() < 0.95 else rng.choice(["PUT", "POST"])
        if kind == "receivers" and rng.random() < 0.1:
            path, method = f"{NODE}/receivers/{rid}/target", "PUT"
            body = rng.choice(self.n.senders + [{}, None, [], {"id": rid}])
        a = self.send("json", request(method, path, body), expect_activation=True)
        # 200 with one result per item
        if bulk and a.status == 200 and isinstance(body, list):
            res = a.json()
            if not isinstance(res, list) or len(res) != len(body):
                self.anomalies.append(
                    {
                        "case": self.case,
                        "cat": "json",
                        "what": "bulk answer is not one result per item",
                        "request": json.dumps(body)[:2048],
                        "answer": a.body[:1024].decode(errors="replace"),
                    }
                )

    def c_syntax(self):
        rng = self.rng
        kind = rng.choice(["senders", "receivers"])
        rid = self.pick(kind)
        if not rid:
            return
        text = json.dumps(self.stage_body(kind, rid))
        raw = raw_mutations(rng, text)
        path = f"{CN}/single/{kind}/{rid}/staged"
        if rng.random() < 0.2:
            path = f"{CN}/bulk/{kind}"
        ctype = rng.choice(
            ["application/json"] * 5
            + ["text/plain", "application/json; charset=latin1", ""]
        )
        self.send(
            "syntax",
            request(
                "POST" if "bulk" in path else "PATCH",
                path,
                raw,
                [f"Content-Type: {ctype}"],
            ),
            expect_activation=True,
        )

    def c_sdp(self):
        rng = self.rng
        rid = self.pick("receivers")
        if not rid or not self.n.sdps:
            return
        sdp = mutate_sdp(rng, rng.choice(self.n.sdps))
        body = {
            "master_enable": rng.random() < 0.8,
            "activation": {"mode": "activate_immediate"},
            "transport_file": {
                "type": rng.choice(["application/sdp"] * 6 + ["text/plain", "", None]),
                "data": sdp,
            },
        }
        self.send(
            "sdp",
            request("PATCH", f"{CN}/single/receivers/{rid}/staged", body),
            expect_activation=True,
        )

    def c_head(self):
        rng = self.rng
        rid = self.pick("senders") or self.pick("receivers") or "x"
        kind = "senders" if rid in self.n.ids["senders"] else "receivers"
        path = f"{CN}/single/{kind}/{rid}/staged"
        body = json.dumps(
            {"master_enable": True, "activation": {"mode": "activate_immediate"}}
        ).encode()
        op = rng.randrange(18)
        ok_hdr = f"Content-Length: {len(body)}"
        cases = {
            0: request(
                "GET",
                "/x-nmos/node/v1.3/" + "a" * rng.choice([2000, 2048, 2049, 65536]),
            ),
            1: request(
                "GET",
                "/x-nmos/",
                headers=[f"X-H{k}: v" for k in range(rng.choice([100, 1000, 5000]))],
            ),
            2: request(
                "GET",
                "/x-nmos/",
                headers=["X-Big: " + "v" * rng.choice([8192, 65536, 1 << 20])],
            ),
            3: b"GET /x-nmos/ HTTP/1.1\nHost: x\n\n",
            4: b"GET /x-nmos/ HTTP/9.9\r\nHost: x\r\n\r\n",
            5: b"GET /x-nmos/\r\n\r\n",
            6: b"GET /x-nmos/ HTTP/1.1\r\nHost: x\r\nno colon here\r\n\r\n",
            7: b"\r\n\r\n",
            8: b"GET \xff\xfe/x-nmos/ HTTP/1.1\r\nHost: x\r\n\r\n",
            9: request(
                "PATCH", path, body, ["Content-Length: 5", ok_hdr], length=False
            ),
            10: request(
                "PATCH", path, body, [ok_hdr, "Content-Length: 99999999"], length=False
            ),
            11: request(
                "PATCH",
                path,
                body,
                [
                    "Content-Length: "
                    + rng.choice(["-1", "+2", " ", "0x10", "1e2", str(2**64)])
                ],
                length=False,
            ),
            12: request(
                "PATCH",
                path,
                body,
                ["Transfer-Encoding: " + rng.choice(["chunked", "identity", "gzip"])],
                length=False,
            ),
            13: request("GET", "/x-nmos/") * rng.choice([2, 10, 100]),
            14: request(
                "PATCH", path, body, [ok_hdr, "Expect: 100-continue"], length=False
            ),
            15: request(
                "GET", "/x-nmos/", headers=["Connection: " + "keep-alive, " * 2000]
            ),
            16: b"GET /x-nmos/ HTTP/1.1\r\nHost: x\r\nX: \xc0\xaf\xff\r\n\r\n",
            17: request("PATCH", path, body[:-3], [ok_hdr], length=False),  # short body
        }
        self.send(
            "head",
            cases[op],
            expect_activation=op in (9, 14),
            timeout=3 if op in (3, 17) else 5,
            chunks=[(cases[op], 0.1), (FILL, 0)] if op in (10, 11, 12) else None,
            note=f"head {op}",
            # the listener reads a head up to CRLF CRLF and a body to its Content-Length
            hold=op in (3, 17),
        )

    def c_race(self):
        """concurrent immediate activations of one resource; then /active vs MTL"""
        rng = self.rng
        kind = rng.choice(["senders", "receivers"])
        rid = self.pick(kind)
        if not rid:
            return
        bodies = [self.stage_body(kind, rid) for _ in range(rng.choice([4, 8]))]
        for b in bodies:
            b["activation"] = {"mode": "activate_immediate"}
        path = f"{CN}/single/{kind}/{rid}/staged"
        out = []

        def one(b):
            out.append(self.n.x(request("PATCH", path, b), 15))

        ts = [threading.Thread(target=one, args=(b,)) for b in bodies]
        for t in ts:
            t.start()
        for t in ts:
            t.join()
        self.case += 1
        for a in out:
            self.stats["race"][a.status if a.status else a.error.split(":")[0]] += 1
            self.lat["race"].append(a.secs)
            if a.error or a.status >= 500:
                self.anomalies.append(
                    {"case": self.case, "cat": "race", "what": f"{a.status} {a.error}"}
                )
        time.sleep(RACE_SETTLE_S)
        for p in self.n.consistency():
            self.anomalies.append({"case": self.case, "cat": "race", "what": p})

    def one(self):
        kind = self.rng.choices(self.kinds, self.weights)[0]
        getattr(self, f"c_{kind}")()
        return kind


def pct(xs, p):
    xs = sorted(xs)
    return round(xs[min(len(xs) - 1, int(p / 100 * len(xs)))], 4) if xs else None


def run(
    node,
    seed,
    cases=None,
    duration=None,
    schemas=None,
    only=None,
    check_every=10,
    log=print,
):
    """the fuzz run; a summary dict. Stops early when the node is unhealthy."""
    rng = random.Random(seed)  # nosec B311 # reproducible fuzz input, not a secret
    node.discover()
    fz = Fuzzer(node, rng, Schemas(schemas), only)
    problems = node.health()
    rss = [(0.0, node.proc().get("rss_kb"))]
    t0 = time.monotonic()
    i = 0
    while not problems:
        if cases is not None and i >= cases:
            break
        if duration is not None and time.monotonic() - t0 > duration:
            break
        fz.one()
        i += 1
        if i % check_every == 0:
            problems = node.health()
            if i % (check_every * 10) == 0:
                rss.append((round(time.monotonic() - t0, 1), node.proc().get("rss_kb")))
                log(f"{i} cases, {len(fz.anomalies)} anomalies, rss {rss[-1][1]} kB")
    problems += node.health()
    time.sleep(END_SETTLE_S)
    consistency = node.consistency() if not problems else []
    rss.append((round(time.monotonic() - t0, 1), node.proc().get("rss_kb")))
    return {
        "seed": seed,
        "cases": i,
        "requests": sum(sum(c.values()) for c in fz.stats.values()),
        "secs": round(time.monotonic() - t0, 1),
        "problems": problems,
        "consistency": consistency,
        "anomalies": fz.anomalies,
        "status": {k: dict(v) for k, v in fz.stats.items() if v},
        "latency_s": {
            k: {"p50": pct(v, 50), "p99": pct(v, 99), "max": pct(v, 100)}
            for k, v in fz.lat.items()
            if v
        },
        "rss_kb": rss,
        "proc_end": node.proc(),
        "sanitizer": node.reports,
    }


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument(
        "--node", required=True, help="base URL of the node, http://host:port"
    )
    ap.add_argument("--registry", help="base URL of the registry (Query API v1.3)")
    ap.add_argument(
        "--log", help="the node log, for sanitizer reports and the applied plans"
    )
    ap.add_argument("--stats", help="the stats file of mtl_nmos_test_node (RSS)")
    ap.add_argument("--schemas", help="directory of the IS-05 v1.1 JSON schemas")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--cases", type=int)
    ap.add_argument("--duration", type=float, help="seconds (the default: 300)")
    ap.add_argument("--only", help="comma list of " + ",".join(CATEGORIES))
    ap.add_argument("--out", help="directory for summary-<seed>.json")
    a = ap.parse_args()
    if a.cases is None and a.duration is None:
        a.duration = 300.0
    only = a.only.split(",") if a.only else None
    node = Node(a.node, a.registry, a.log, a.stats)
    summary = run(node, a.seed, a.cases, a.duration, a.schemas, only)
    text = json.dumps(summary, indent=1)
    if a.out:
        Path(a.out).mkdir(parents=True, exist_ok=True)
        (Path(a.out) / f"summary-{a.seed}.json").write_text(text)
    print(
        json.dumps(
            {
                k: summary[k]
                for k in (
                    "seed",
                    "cases",
                    "requests",
                    "secs",
                    "problems",
                    "consistency",
                )
            },
            indent=1,
        )
    )
    print(f"{len(summary['anomalies'])} anomalies")
    return 1 if summary["problems"] or summary["consistency"] else 0


if __name__ == "__main__":
    sys.exit(main())
