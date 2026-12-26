# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation

"""The rounds of a perf-compare run, both builds at once, and its compliance passes."""

from __future__ import annotations

import json
import logging
import os
import re
import secrets
import time
from fractions import Fraction

from mtl_engine.execute import sh
from mtl_engine.performance_monitoring import (
    FPS_TOLERANCE_PCT,
    HUGEPAGE_FALLBACK_MARKER,
    format_cpus,
)
from mtl_engine.rxtxapp import entry_sessions, stream_groups
from mtl_engine.wire_compliance import CAPTURE_WALL_S, PHC_WAIT_S, WireCapture

from .host import RUN_DIR, Cat, runner_busy, stream
from .instance import (
    ARP_UNIT,
    LOG_SCRIPT,
    ST22P_ENV,
    ST22P_SCRIPT,
    TAIL_LINES,
    TIME_SCRIPTS,
    UNIT_PREFIX,
    ArpKeepalive,
    Instance,
    Units,
)
from .records import (
    CODEC_DEV,
    DUMP_PERIOD_S,
    LOSS_ROWS,
    WINDOWS,
    WORK_TASKLET,
    Metrics,
    Records,
)

logger = logging.getLogger(__name__)

WARMUP_S = 30

POLL_S = 5

# The compliance pass (doc/development/perf_compare.md §4.6) captures in a directory of
# its own: WireCapture empties it as it starts.
COMPLIANCE_DIR = f"{RUN_DIR}/compliance"

# A session under this share of its frames has collapsed or gets no flow, which says
# nothing of its build, far below the worst session of an overload
# (doc/development/perf_compare.md §4.4).
COLLAPSE_SHARE = 0.1
# The least share of what a TX instance sends that its RX gets or drops at its NIC, in
# each window: a clean window gets it all, a flood of the switch far less
# (doc/development/perf_compare.md §3.6).
DELIVERED_SHARE = 0.99


def _exited(insts) -> list[str]:
    return [u for i in insts for u in Units.inactive(i.host, i.units)]


def _fresh(sides) -> None:
    """Stop what an earlier round left and give each host an empty RUN_DIR."""
    for s in sides:
        Units.stop_all(s.host)
        # Its scripts run as root: no one else may write there, or own it first.
        sh(s.host, f"rm -rf {RUN_DIR} && mkdir -m 700 {RUN_DIR}")


def _launch(s, slot, label, trees, insts, cmd, config, perf=None) -> "Instance":
    """Start *cmd* of build *label* in *slot* of side *s*, in *insts* before it starts,
    so that a start that fails is stopped too."""
    inst = Instance(
        s.host,
        f"{UNIT_PREFIX}{s.role}{slot}",
        s.role,
        label,
        s.slots[slot],
        trees[label],
        f"{RUN_DIR}/{label}_{s.role}{slot}",
        s.rdt[slot] if s.rdt else None,
        perf,
    )
    insts.append(inst)
    inst.st22p = any("st22p" in e for e in config[f"{s.role}_sessions"])
    inst.start(s.mtl_path, cmd)
    return inst


def _stop_and_save(sides, insts, out_dir, log) -> None:
    """Stop every unit, each host on its own, so that one that does not answer keeps
    neither the other's units running nor the records from *out_dir*, then save each
    instance's and the companion's RUN_DIR/*log*, by its file name, as the next round
    empties RUN_DIR. Keeps the error that got here, if any."""
    for s in reversed(sides):
        units = " ".join(i.name for i in insts if i.host is s.host)
        try:
            sh(s.host, f"systemctl stop {units}", check=False)
            Units.stop_all(s.host)
        except Exception as e:
            logger.error(f"{s.host.name}: stopping the units failed: {e}")
    for i in insts:
        try:
            i.save(out_dir)
        except Exception as e:
            logger.error(f"{i.name}: saving its logs failed: {e}")
    try:
        path = f"{RUN_DIR}/{log}"
        text = stream(sides[1].host, f"[ ! -f {path} ] || cat {path}")
        os.makedirs(out_dir, exist_ok=True)
        with open(os.path.join(out_dir, os.path.basename(log)), "w") as f:
            f.write(text)
    except Exception as e:
        logger.error(f"{log}: saving it failed: {e}")


def _wait_steady(insts, sessions, fps, queues=None) -> tuple[list[str], list[str]]:
    """Wait until the last dump of every instance shows all its sessions at speed, for
    as long as their TX *queues* take, a queue a session unless given, and return the
    problems and the notes: an instance with all its sessions, but not at speed then,
    is overloaded, which the round measures, or collapsed, which Round.run() refuses.

    The application threads of an instance leave its scheduler CPUs once a dump shows
    all its sessions, so that they exist: on isolated CPUs they could not reach speed
    on the one CPU they started on. Those of an st22p RX wait until every session got
    frames: its codec starts its decoder's threads at the first, which would be born
    on the one CPU of the thread that starts them, and stay there.
    """
    timeout = Round.steady_timeout(queues or sessions)
    deadline = time.monotonic() + timeout
    moved: set[str] = set()

    def steady(i, last, rate):
        return any(
            Records.is_steady(d, i.role.upper(), sessions, rate) for d in last[i.name]
        )

    def short(i, last) -> str:  # how far its last dump was from steady
        rates = [
            v for d in last[i.name] for k, v in d.fps.items() if k[0] == i.role.upper()
        ]
        if not rates:
            return f"{i.name} (no session yet)"
        return f"{i.name} ({min(rates):.1f} fps at worst, {len(rates)} of {sessions} sessions)"

    while True:
        if dead := _exited(insts):
            return [f"exited before steady state: {', '.join(dead)}"], []
        last = {i.name: Records.parse(i.records(tail=TAIL_LINES))[-1:] for i in insts}
        for i in insts:  # every session, at any rate; an st22p RX's at 1 fps
            least = 1 if i.st22p and i.role == "rx" else 0
            if (
                steady(i, last, least)
                and i.name not in moved
                and not i.pin_app_threads()
            ):
                moved.add(i.name)
        waiting = [i for i in insts if not steady(i, last, fps)]
        if not waiting:
            return [], []
        if time.monotonic() > deadline:
            behind = ", ".join(short(i, last) for i in waiting)
            if all(steady(i, last, 0) for i in waiting):
                return [], [f"under the rate after {timeout} s: {behind}"]
            return [f"not steady after {timeout} s: {behind}"], []
        time.sleep(POLL_S)


class Round:
    """A round: build A and build B at once, each in a slot of both hosts."""

    @staticmethod
    def steady_timeout(queues: int) -> int:
        """Seconds an instance may take to carry all its sessions, by their TX
        queues."""
        return 120 + 3 * queues  # the E830 rate limiter takes ~2 s per TX queue

    @staticmethod
    def orders(rounds: int) -> list[tuple]:
        """The label of each slot in each of *rounds*: blocks of four rounds, ABBA or
        BAAB at random, the build in slot 0 named first, so each build takes each slot
        in half of a block, and neither the round's parity nor the time follows a
        build."""
        blocks = (secrets.choice(("ABBA", "BAAB")) for _ in range(-(-rounds // 4)))
        first = "".join(blocks)[:rounds]
        return [(x, "B" if x == "A" else "A") for x in first]

    @staticmethod
    def run(
        sides,
        trees,
        order,
        app_cmd,
        out_dir,
        sessions,
        fps,
        untraced_s,
        traced_s,
        launches,
        names,
        single_core=(),
        queues=None,
    ):
        """Run one round of every instance at once.

        *sides* is [rx side, tx side], *order[slot]* names the instance ("A" or "B")
        in that slot, *trees* maps it to its build tree and *app_cmd(side, slot,
        label)* returns its application command and the configuration to report with
        it. The logs and records of the round are copied to *out_dir*, and *launches*
        gets what each instance ran, its label, role, slot, script and configuration,
        also when the round raises. The problems and notes name the builds by *names*;
        an instance of a role in *single_core* with more than one scheduler is one.
        *queues* are the TX queues of an instance, see _wait_steady().
        Returns ({label: {role: metrics}}, problems, notes).
        """
        rx, tx = sides
        problems, notes, insts = [], [], []

        def who(i):
            return f"{i.name} ({names[i.label]})"

        clk = {id(s.host): int(sh(s.host, "getconf CLK_TCK")) for s in sides}
        _fresh(sides)
        busy = runner_busy(tx.host)

        # the keepalive's too: without it the switch floods the streams
        def dead_units():
            return _exited(insts) + Units.inactive(tx.host, [ARP_UNIT])

        try:
            # RX first: a unicast TX session waits for the ARP reply of the RX port.
            for s in sides:
                for slot in range(len(s.slots)):
                    label = order[slot]
                    cmd, config = app_cmd(s, slot, label)
                    inst = _launch(s, slot, label, trees, insts, cmd, config, s.perf)
                    inst.dma = "--dma_dev" in cmd.split()
                    launches.append(
                        {
                            "label": label,
                            "role": s.role,
                            "slot": slot,
                            "script": inst.script,
                            "config": config,
                        }
                    )
                    inst.collect("log", LOG_SCRIPT)
            # each port of each RX instance, by its VF on the companion and its own IP
            ArpKeepalive.start(
                tx.host,
                [
                    (tx.vfs[p], iface["ip"])
                    for x in launches
                    if x["role"] == "rx"
                    for p, iface in zip(
                        rx.slots[x["slot"]].ports, x["config"]["interfaces"]
                    )
                ],
            )
            waited, overloaded = _wait_steady(insts, sessions, fps, queues)
            problems += waited
            notes += overloaded
            if not problems:
                for i in insts:
                    if why := i.pin_app_threads():
                        notes.append(f"{who(i)}: app threads not moved, {why}")
                time.sleep(WARMUP_S)
                for i in insts:
                    i.pmu_start()
                snap0 = {i.name: (i.proc(), Cat.counters(i.host, i.rdt)) for i in insts}
                time.sleep(untraced_s)
                snap1 = {i.name: (i.proc(), Cat.counters(i.host, i.rdt)) for i in insts}
                pmu = {i.name: i.pmu_stop() for i in insts}
                # bpftrace lists no probe of an instance that exited
                if not (dead := dead_units()):
                    for i in insts:
                        i.trace()
                    # One dump period for the dump the tracing starts in, one for the
                    # last.
                    time.sleep(traced_s + 2 * DUMP_PERIOD_S)
                    dead = dead_units()
                for kind in TIME_SCRIPTS:
                    if dead:
                        break
                    for i in insts:
                        # An st22p instance's stage times in the timed window alone,
                        # which the verdict leaves, as two of their probes fire on the
                        # schedulers, in rvs_pkt_rx and the TX builder; the collector
                        # prints them as it stops.
                        if i.st22p and kind != "timed":
                            sh(i.host, f"systemctl stop {i.name}-st22p", check=False)
                        i.time(kind)
                        if i.st22p and kind == "timed":
                            i.collect("st22p", ST22P_SCRIPT, ST22P_ENV)
                    time.sleep(traced_s + 2 * DUMP_PERIOD_S)  # as long as the traced
                    dead = dead_units()
                if dead:
                    problems.append(f"exited during the measurement: {', '.join(dead)}")
                else:
                    # so the window ends here, not as the applications stop
                    for i in insts:
                        sh(i.host, f"systemctl stop {i.name}-{i.window}", check=False)
                    # and each prints the dump that closes it before it stops
                    time.sleep(DUMP_PERIOD_S)
        finally:
            _stop_and_save(sides, insts, out_dir, "arp.log")  # the keepalive's errors

        if busy or runner_busy(tx.host):
            notes.append(f"a CI job ran on {tx.host.name} during the round")
        # Without the rate limiter a build re-plans nothing: say so, or its -100% reads
        # as a gain. MTL logs the way at info level; a log without it compares nothing.
        paced = {}  # label: the pacing ways of its TX sessions
        for i in insts:
            if i.role == "tx":
                log = sh(i.host, f"grep -ho 'pacing way: [a-z_]*' {i.log}", check=False)
                paced[i.label] = " and ".join(
                    sorted(set(re.findall(r"way: (\w+)", log)))
                )
        if all(paced.values()) and len(set(paced.values())) > 1:
            ways = "; ".join(f"{names[x]} {way}" for x, way in sorted(paced.items()))
            notes.append(f"the builds pace TX differently: {ways}")

        results: dict = {label: {} for label in order}
        if problems:
            return results, problems, notes
        wins = {
            i.name: Records.windows(
                Records.parse(i.records()), snap0[i.name][0][0], snap1[i.name][0][0]
            )
            for i in insts
        }
        for i in insts:
            direction = i.role.upper()
            (p0, r0), (p1, r1) = snap0[i.name], snap1[i.name]
            w = wins[i.name]
            untraced, traced, timed, session_timed = w
            if (
                len(untraced) < 2
                or (i.traced and len(traced) < 2)
                or len(timed) < 2
                or len(session_timed) < 2
            ):
                problems.append(
                    f"{who(i)}: {len(untraced)} untraced, {len(traced)} traced, "
                    f"{len(timed)} timed and {len(session_timed)} session timed dumps"
                )
                continue
            if i.role == "rx":
                t = next(
                    t for t in insts if t.role == "tx" and t.slot.idx == i.slot.idx
                )
                # the windows it got or dropped less of than its TX sent; the untraced
                # lies between each host's /proc reads, with no step in it
                shares = [
                    (k, Records.delivered(r, x, k != "untraced"))
                    for k, r, x in zip(WINDOWS, w, wins[t.name])
                ]
                short = [
                    f"{100 * x:.0f}% in the {k}"
                    for k, x in shares
                    if x is not None and x < DELIVERED_SHARE
                ]
                if short:
                    problems.append(
                        f"{who(i)}: got {', '.join(short)} window of what its TX sent, and "
                        "counted no drop of the rest: lost between the hosts or in its NIC"
                    )
                    continue
            named = len({k for d in untraced for k in d.fps if k[0] == direction})
            if named != sessions:
                problems.append(f"{who(i)}: {named} of {sessions} sessions")
                continue
            m = Metrics.of(
                direction, w, p0, p1, clk[id(i.host)], r0, r1, pmu[i.name], i.st22p
            )
            if i.st22p:
                out = stream(i.host, f"[ ! -f {i.log}.st22p ] || cat {i.log}.st22p")
                if not (
                    stages := Metrics.st22p_stages(direction, Metrics.parse_st22p(out))
                ):
                    notes.append(f"{who(i)}: no st22p stage times")
                m.update(stages)
            worst = m["fps (worst session)"]
            if worst < COLLAPSE_SHARE * fps:
                problems.append(
                    f"{who(i)}: a session at {worst:.2f} fps, collapsed or no flow"
                )
                continue
            schedulers = len({s for d in untraced for s in d.sch})
            if i.role in single_core and schedulers > 1:
                problems.append(
                    f"{who(i)}: {schedulers} schedulers, single core runs one"
                )
                continue
            # MTL falls back to the CPU copy, silently, for a session it gives no DMA
            copied = len({k for d in untraced for k, n in d.dma.items() if n})
            if i.dma and copied != sessions:
                problems.append(
                    f"{who(i)}: {copied} of {sessions} sessions copied by DMA"
                )
                continue
            found = f"grep -qsF '{HUGEPAGE_FALLBACK_MARKER}' {i.log} && echo found"
            if i.role == "tx" and sh(i.host, found, check=False):
                problems.append(f"{who(i)}: its source is not in hugepages")
                continue
            # Each session on the plugin under test: MTL gives a session the first
            # device that takes its formats (st_plugin.c), so a registry that also named
            # another, as the sample plugin that claims JPEG XS and only copies the
            # frames, would give it sessions.
            got = f"grep -cs 'get one session at [0-9]* on dev {CODEC_DEV}' {i.log}"
            if i.st22p and (n := int(sh(i.host, got, check=False) or 0)) != sessions:
                problems.append(f"{who(i)}: {n} of {sessions} sessions on {CODEC_DEV}*")
                continue
            if i.perf and "IPC" not in m:
                notes.append(f"{who(i)}: perf stat did not count every event")
            if i.traced and i.role == "rx" and "RX work (ns/pkt)" not in m:
                problems.append(f"{who(i)}: no {WORK_TASKLET} work in sys:tasklet_stat")
            if worst < FPS_TOLERANCE_PCT * fps:  # overloaded: the frame rates score it
                notes.append(f"{who(i)}: a session fell to {worst:.2f} fps")
            for loss in LOSS_ROWS:
                if m.get(loss):
                    notes.append(f"{who(i)}: {m[loss]} {loss}")
            results[i.label][i.role] = m
        return results, problems, notes


class CompliancePass:
    """A build alone in slot 0, its streams multicast, captured and judged by EBU
    LIST."""

    @staticmethod
    def sdp(streams: list[str], session: dict, fps: float) -> str:
        """An SDP that names each of *streams*, address:port, a JPEG XS stream (RFC
        9134) of the st22p *session* of an RxTxApp configuration: EBU LIST detects no ST
        2110-22 stream by itself, and analyses one that an SDP names. It is judged as
        type N."""
        pt, rate = session["payload_type"], Fraction(fps).limit_denominator(1001)
        media = "".join(
            f"m=video {port} RTP/AVP {pt}\r\nc=IN IP4 {address}/64\r\n"
            f"a=rtpmap:{pt} jxsv/90000\r\na=fmtp:{pt} packetmode=0; "
            f"width={session['width']}; height={session['height']}; "
            f"exactframerate={rate}; TP=2110TPN; SSN=ST2110-22:2019\r\n"
            for address, port in (s.rsplit(":", 1) for s in streams)
        )
        return f"v=0\r\no=- 0 0 IN IP4 0.0.0.0\r\ns=perf-compare\r\nt=0 0\r\n{media}"

    @staticmethod
    def run(
        sides, trees, label, app_cmd, out_dir, sessions, fps, pps, ebu, queues=None
    ):
        """Run build *label* alone in slot 0 and have EBU LIST judge each of its
        streams.

        *app_cmd* is Round.run()'s, its sessions multicast by
        rxtxapp.multicast_groups(). A wire_compliance.WireCapture captures each group in
        turn for CAPTURE_S on the companion's PF of slot 1, which sends nothing then, on
        the CPUs of slot 1, by the clock of its NIC, which phc2sys holds to the
        CLOCK_TAI the TX paces on; LIST judges the captures once the instances stopped.
        The RX runs so that the switch keeps every group registered (IGMP snooping), as
        the captures were proven with; only the TX has to be steady. *pps* are the
        packets a second of a stream, *ebu* the EbuServer of test_config. The logs,
        phc2sys's too, and the LIST report of each group with a stream that is not
        compliant go to *out_dir*. Returns ({stream: list_verdicts()'s verdict, or
        {"why": ...} for one not judged}, problems, notes).
        """
        tx = sides[1]
        insts, problems, notes, captured = [], [], [], 0
        _fresh(sides)
        vf = tx.vfs[tx.slots[1].ports[0]]
        pf = sh(tx.host, f"ls /sys/bus/pci/devices/{vf}/physfn/net").strip()
        capture = WireCapture(
            tx.host,
            pf,
            COMPLIANCE_DIR,
            format_cpus(tx.slots[1].cpus),
            f"perf_compare_{label}_{sessions}s",
        )
        busy = runner_busy(tx.host)
        os.makedirs(out_dir, exist_ok=True)
        try:
            for s in sides:  # RX first, as in Round.run()
                cmd, config = app_cmd(s, 0, label)
                with open(
                    os.path.join(out_dir, f"{UNIT_PREFIX}{s.role}0.json"), "w"
                ) as f:
                    json.dump({"command": cmd, "config": config}, f, indent=1)
                _launch(s, 0, label, trees, insts, cmd, config).collect(
                    "log", LOG_SCRIPT
                )
            groups = stream_groups(config)  # the TX's, started last
            # phc2sys locks while the TX starts, and runs for its start and the captures
            wait = Round.steady_timeout(queues or sessions) + WARMUP_S
            why = capture.start(PHC_WAIT_S + wait + len(groups) * CAPTURE_WALL_S + 60)
            if not why:
                problems, notes = _wait_steady(insts[1:], sessions, fps, queues)
            if not why and not problems:
                if moved := insts[1].pin_app_threads():
                    notes.append(f"{insts[1].name}: app threads not moved, {moved}")
                time.sleep(WARMUP_S)
                why = capture.flooding()
                capture.begin()
            session = entry_sessions(config["tx_sessions"][0])[0]
            for address, streams in [] if problems else groups:
                if not why and (dead := _exited(insts)):
                    why = f"exited before the capture: {', '.join(dead)}"
                    problems.append(f"exited during the captures: {', '.join(dead)}")
                if why:  # the group is not judged, and says why
                    capture.note(address, streams, why)
                else:
                    sdp = (
                        CompliancePass.sdp(streams, session, fps)
                        if insts[1].st22p
                        else ""
                    )
                    capture.capture(address, streams, pps, fps, sdp)
                    captured += 1
        finally:
            try:
                capture.stop()
            finally:  # the instances stop even if phc2sys could not be stopped
                _stop_and_save(sides, insts, out_dir, "compliance/phc2sys.log")
        verdicts = capture.judge(tx.mtl_path, ebu, out_dir)
        # what phc2sys did during the captures, if any ran: else each stream says why
        # not
        if captured:
            problems += capture.problems
        if busy or runner_busy(tx.host):
            notes.append(f"a CI job ran on {tx.host.name} during the pass")
        return verdicts, problems, notes
