# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation

"""The most sessions that MTL carries: start a sender and a receiver one time, and add
sessions to them while they run.

RxTxApp takes ``standby_replicas`` in a st20p entry of its configuration. SIGUSR1 starts
the next of them, SIGUSR2 stops the newest one. A port takes sessions up to its line
rate, and the next session goes to the next port.
"""

import logging
import re
import shlex
import statistics
import time
from dataclasses import dataclass, field

from .const import NIC_FAMILY_BY_DEVICE_ID
from .execute import read_remote_log, sh
from .performance_monitoring import (
    DUMP_END,
    FPS_TOLERANCE_PCT,
    HUGEPAGE_FALLBACK_MARKER,
    data_cores,
    dump_fps,
    loop_time,
    port_rates,
    tx_vrx,
)

logger = logging.getLogger(__name__)

# What a card forwards over all its ports, in Mb/s: two ports of 100 Gb/s of an E810 share
# 100 Gb/s. A card that is not here has no limit but its links.
CARD_MBS = {"e810": 100_000, "e830": 200_000, "e835": 200_000}
# The part of a line rate that the charges of the sessions can fill. Their unit has no
# packet headers: 36 sessions of 1080p59 fill 100 Gb/s.
LINE_SHARE = 0.937

STEP = 4  # sessions to add at a time; after a failure they go one by one
# MTL dumps its statistics each 10 s. The dump in which the sessions change and the one
# after it do not count, and the next ones give the result.
SKIPPED_DUMPS = 2
JUDGED_DUMPS = 3
DUMP_S = 10
SESSION_START_S = 10  # the most that one session needs: an E830 sets a rate in 2 to 3 s
BUDGET_S = 1800  # of the ramp of one case
SERVED = "app_serve_session_requests, "
RUNNING = re.compile(SERVED + r"\w+ \d+: session (-?\d+), running (\d+)")
LAUNCHED = "app lunch succ"

LINE_RATE = "line rate"
ENDED = "an app ended, or printed no statistics"
UNKNOWN = "not known"  # the network or MTL lost packets, and no log says which


def capacity(ports: list[dict], charge: int, redundant: bool = False) -> list[int]:
    """How many sessions of *charge* Mb/s each of *ports* takes. A port has "speed" in
    Mb/s, "family" and "card", the address of its card. A *redundant* session needs all
    ports at once, so the result is one number."""
    if redundant:
        cards = [port["card"] for port in ports]
        return [
            min(
                int(
                    min(
                        port["speed"],
                        CARD_MBS.get(port["family"], float("inf"))
                        / cards.count(port["card"]),
                    )
                    * LINE_SHARE
                    // charge
                )
                for port in ports
            )
        ]
    left = {}
    result = []
    for port in ports:
        card = left.setdefault(
            port["card"], CARD_MBS.get(port["family"], float("inf")) * LINE_SHARE
        )
        sessions = int(min(port["speed"] * LINE_SHARE, card) // charge)
        left[port["card"]] = card - sessions * charge
        result.append(sessions)
    return result


def read_ports(host, vfs: list[str]) -> list[dict]:
    """The ports of capacity() behind *vfs*."""
    ports = []
    for vf in vfs:
        out = sh(
            host,
            f"pf=$(readlink -f /sys/bus/pci/devices/{vf}/physfn) && basename $pf && "
            "cat $pf/device && { cat $pf/net/*/speed 2>/dev/null || echo 0; }",
        ).split()
        address, device, speed = out[:3]
        ports.append(
            {
                "card": address.rsplit(".", 1)[0],
                "family": NIC_FAMILY_BY_DEVICE_ID.get(device.removeprefix("0x"), ""),
                "speed": max(0, int(speed)),  # 0 or -1: no link
            }
        )
    return ports


def spread(config: dict, role: str, sessions: int, ports: list[int], second: dict):
    """Give the one st20p entry of *config* its *sessions*, and put the other sessions that
    *ports* take on standby. *ports* has the capacity of each port, or one number when
    each session uses all ports. *second* is the interface of the next port and "peer", the
    address that its sessions send to or receive from."""
    entries = config[f"{role}_sessions"]
    now = min(sessions, ports[0])
    entries[0]["st20p"][0] |= {"replicas": now, "standby_replicas": ports[0] - now}
    if len(ports) == 1:
        return
    config["interfaces"].append({k: v for k, v in second.items() if k != "peer"})
    entries.append(
        {
            ("dip" if role == "tx" else "ip"): [second["peer"]],
            "interface": [1],
            "st20p": [
                {
                    **entries[0]["st20p"][0],
                    "replicas": sessions - now,
                    "standby_replicas": ports[1] - (sessions - now),
                }
            ],
        }
    )


@dataclass
class App:
    """One RxTxApp that runs in the background of *host*."""

    host: object
    role: str  # "tx" or "rx"
    command: str
    cwd: str
    log: str
    pid: str = ""
    lines: list[str] = field(default_factory=list)
    before: list[str] = field(default_factory=list)  # the log of the starts before
    _dumps: int = 0

    def start(self) -> None:
        self.before += self.lines
        self.lines, self._dumps, self.pid = [], 0, ""
        # The PID is that of RxTxApp also when the command has a prefix with a ";".
        self.host.connection.start_process(
            f"mkdir -p $(dirname {self.log}); rm -f {self.log} {self.log}.pid; "
            f"{self.command} > {self.log} 2>&1 & echo $! > {self.log}.pid; wait $!",
            cwd=self.cwd,
            shell=True,
        )

    def launched(self, timeout: float) -> str:
        """Wait until all first sessions exist. Returns why they do not, or ""."""
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            time.sleep(2)
            self.pid = sh(self.host, f"cat {self.log}.pid", check=False).strip()
            if any(LAUNCHED in line for line in self.read()):
                return ""
            if self.pid.isdigit() and not self.alive():
                return f"the {self.role.upper()} app ended before its sessions started"
        return (
            f"the {self.role.upper()} app did not start its sessions in {timeout:.0f} s"
        )

    def alive(self) -> bool:
        return "yes" in sh(
            self.host, f"[ -d /proc/{self.pid} ] && echo yes", check=False
        )

    def read(self) -> list[str]:
        # Not in the log of the test: it is long, and the test reads it many times.
        lines = read_remote_log(self.host, self.log, skip_logging=True)
        if len(lines) >= len(self.lines):  # else the read failed
            self.lines = lines
        return self.lines

    def change(self, count: int, signal: str) -> str:
        """Start (USR1) or stop (USR2) *count* sessions, one signal at a time, because
        pending signals merge. Returns why it did not work, or ""."""
        mark = f"grep -c '{SERVED}' {self.log}"
        script = (
            f"for i in $(seq {count}); do n=$({mark}); kill -{signal} {self.pid} || exit; "
            f"for t in $(seq {SESSION_START_S * 5}); do "
            f"[ $({mark}) -gt $n ] && continue 2; sleep 0.2; done; "
            "echo no answer; exit; done"
        )
        out = sh(self.host, script, check=False).strip()
        served = [m for line in self.read() if (m := RUNNING.search(line))][-count:]
        bad = next((m for m in served if int(m[1]) < 0), None)
        if out or len(served) < count:
            return f"the {self.role.upper()} app did not serve the signal: {out}"
        if bad:
            return f"the {self.role.upper()} app got error {bad[1]} from a session"
        return ""

    def dumps(self) -> int:
        """How many statistics dumps are complete."""
        out = sh(self.host, f"grep -c '{DUMP_END}' {self.log}", check=False).strip()
        self._dumps = max(self._dumps, int(out) if out.isdigit() else 0)
        return self._dumps

    def window(self, first: int) -> list[str]:
        """The lines of the complete dumps after the first *first* ones."""
        ends = [i for i, line in enumerate(self.lines) if DUMP_END in line]
        return self.lines[ends[first - 1] + 1 if first else 0 : ends[-1] + 1]

    def stop(self) -> None:
        if self.pid.isdigit():
            sh(
                self.host,
                f"kill -INT {self.pid}; for t in $(seq 60); do "
                f"[ -d /proc/{self.pid} ] || exit 0; sleep 0.5; done",
                check=False,
            )


def judge(
    tx_lines: list[str],
    rx_lines: list[str],
    *,
    sut: str,
    sessions: int,
    fps: float,
    max_cores: int | None,
    system_sch: int | None,
    drop_markers: tuple[str, ...],
    missed,
) -> dict:
    """The result of one load, as a run of the performance results holds it, from the
    lines of the judged dumps. *sut* is the role of the measured app."""
    lines = tx_lines if sut == "tx" else rx_lines
    bar = fps * FPS_TOLERANCE_PCT

    def at_rate(side: str, log: list[str]) -> int:
        history: dict[int, list[float]] = {}
        for sample in dump_fps(log, side).values():
            for session, value in sample.items():
                history.setdefault(session, []).append(value)
        return sum(statistics.mean(values) >= bar for values in history.values())

    count = at_rate(sut, lines)
    window = list(dump_fps(lines, sut))
    cores = len(data_cores(lines, window, system_sch))
    detail = f"{count}/{sessions} sessions at {fps:.2f} fps"
    decided_by = "" if count >= sessions else "MTL"
    if sut == "rx" and decided_by:
        sending = at_rate("tx", tx_lines)
        if sending < sessions:
            decided_by = "sender"
            detail += f", the sender kept only {sending} sessions at the rate"
        elif any(missed.search(line) for line in lines) and not any(
            marker in line
            for line in lines
            for marker in (*drop_markers, "outside OFO window")
        ):
            decided_by = UNKNOWN
            detail += ", packets were missing, and the receiver logged no drop"
    frames, late, flagged, worst = tx_vrx(tx_lines, list(dump_fps(tx_lines, "tx")))
    if frames or late:
        decided_by = "MTL" if sut == "tx" else "sender"
        detail += (
            f", {'' if sut == 'tx' else 'sender '}VRX may break: {frames} frames in "
            f"{flagged} sessions, up to {worst:.0f} us past the target, {late} started late"
        )
    if max_cores and cores > max_cores:
        decided_by = "MTL"
        detail += f", spread over {cores} cores in place of {max_cores}"
    rates = [rate for rate in port_rates(lines, window, sut) if rate > 1]
    return {
        "sessions": sessions,
        "cores": max_cores or cores,
        "passed": not decided_by,
        "decided_by": decided_by,
        "detail": detail,
        "cores_used": cores,
        "loop_ns": loop_time(lines, window, system_sch),
        "mbps": round(statistics.mean(rates)) if rates else 0,
        "ports_mbps": [round(rate) for rate in rates],
    }


def climb(first: int, most: int, change, judged, out_of_time=lambda: False) -> dict:
    """Search the most sessions from *first* up to *most*. *change(count)* adds sessions,
    or removes them when it is negative, and returns why that failed, or "".
    *judged(sessions)* returns the result of a load.

    Returns "sessions", 0 when not even *first* passed, "limit", what stopped it, and
    "steps", each result."""
    steps = []

    def passes(sessions: int) -> bool:
        steps.append(judged(sessions))
        return steps[-1]["passed"]

    def end(sessions: int, limit: str) -> dict:
        return {"sessions": sessions, "limit": limit, "steps": steps}

    if not passes(first):
        return end(0, steps[-1]["decided_by"])
    best = now = first
    while now < most:
        if out_of_time():
            return end(best, "time")
        why = ""
        for _ in range(min(STEP, most - now)):
            if why := change(1):
                break
            now += 1
        if now == best:
            return end(best, why)
        if passes(now):
            best = now
            if why:
                return end(best, why)
            continue
        limit = steps[-1]["decided_by"]
        while now - 1 > best:
            if change(-1):
                return end(best, limit)
            now -= 1
            if passes(now):
                return end(now, limit)
            limit = steps[-1]["decided_by"]
        return end(best, limit)
    return end(best, LINE_RATE)


def run_ramp(
    tx: App,
    rx: App,
    *,
    first: int,
    most: int,
    save,
    no_dma=lambda lines, sessions: False,
    **rules,
) -> dict:
    """climb() with the apps *tx* and *rx*. *save(step)* gets each result as it comes.
    *no_dma(lines, sessions)* tells that the receiver copies without its DMA.
    *rules* are those of judge()."""
    started = time.monotonic()
    sut, other = (tx, rx) if rules["sut"] == "tx" else (rx, tx)

    def change(count: int) -> str:
        # A receiver exists as long as its sender sends.
        order = (rx, tx) if count > 0 else (tx, rx)
        signal = "USR1" if count > 0 else "USR2"
        for app in order:
            if why := app.change(abs(count), signal):
                logger.warning(f"in flight: {why}")
                if not sut.alive():
                    return "MTL"
                if app is tx and count > 0:
                    rx.change(count, "USR2")  # its sessions have no sender
                return why
        return ""

    def start(sessions: int) -> str:
        """Start both apps with *sessions*. Returns why it did not work, or ""."""
        for app in (rx, tx):
            app.start()
            if why := app.launched(60 + first * SESSION_START_S):
                return why
        return change(sessions - first) if sessions > first else ""

    def judged(sessions: int) -> dict:
        begin = [app.dumps() + SKIPPED_DUMPS for app in (tx, rx)]
        # A second look at a failure: the start of a session disturbs the others. And a
        # third one when MTL did not decide it.
        for tries in range(3):
            need = [n + JUDGED_DUMPS for n in begin]
            end = time.monotonic() + (SKIPPED_DUMPS + JUDGED_DUMPS + 3) * DUMP_S
            while any(app.dumps() < n for app, n in zip((tx, rx), need)):
                if time.monotonic() > end or not (tx.alive() and rx.alive()):
                    step = {
                        "sessions": sessions,
                        "cores": rules["max_cores"] or 0,
                        "passed": False,
                        "decided_by": (
                            "MTL"
                            if not sut.alive()
                            else (
                                {"tx": "sender", "rx": "receiver"}[other.role]
                                if not other.alive()
                                else "host"
                            )
                        ),
                        "detail": ENDED,
                    }
                    save(step)
                    return step
                time.sleep(2)
            tx.read(), rx.read()
            step = judge(
                tx.window(begin[0]), rx.window(begin[1]), sessions=sessions, **rules
            )
            if step["passed"] or (tries and step["decided_by"] == "MTL"):
                break
            begin = need
            if step["decided_by"] == UNKNOWN and tries < 2:
                # A receiver of unicast sends nothing, so a switch can forget its address
                # after some minutes, and then limits the traffic. A new start repairs it.
                logger.info(f"  {step['detail']}: start both apps again")
                for app in (tx, rx):
                    app.stop()
                if why := start(sessions):
                    step["detail"] += f", and no new start: {why}"
                    break
                begin = [app.dumps() + SKIPPED_DUMPS for app in (tx, rx)]
        if any(HUGEPAGE_FALLBACK_MARKER in line for line in tx.lines):
            step |= {"passed": False, "decided_by": "host"}
            step["detail"] += ", hugepage source fallback"
        if no_dma(rx.lines, sessions):
            step |= {"passed": False, "decided_by": "host"}
            step["detail"] += ", no session got a DMA channel"
        logger.info(
            f"  {'✓' if step['passed'] else '✗'} in flight: {sessions} sessions "
            f"({step['detail']})"
        )
        save(step)
        return step

    try:
        if why := start(first):
            return {"sessions": 0, "limit": why, "steps": []}
        return climb(
            first,
            most,
            change,
            judged,
            lambda: time.monotonic() - started > BUDGET_S,
        )
    finally:
        for app in (tx, rx):
            app.stop()


def supported(host, app: str) -> bool:
    """Whether the RxTxApp *app* on *host* knows standby_replicas."""
    return "yes" in sh(
        host, f"grep -q standby_replicas {shlex.quote(app)} && echo yes", check=False
    )
