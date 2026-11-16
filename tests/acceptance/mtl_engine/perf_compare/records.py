# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation

"""What the collectors of an instance record: its stat dumps, read into the metrics of
each window."""

from __future__ import annotations

import re
import statistics
from collections import Counter
from dataclasses import dataclass, field

from mtl_engine.application_base import ST22_CODEC_DEVICES
from mtl_engine.performance_monitoring import DUMP_END, DUMP_START, FPS_TOLERANCE_PCT

from .host import PMU_EVENTS

# The stages of an st22p frame, each between two of the pipeline's probes
# (mt_usdt_provider.d, provider st22p, alike since v26.01), (stage, from, to). Each
# starts at a probe that fires before the frame's state lets the thread of its end take
# the frame, so its end reads the time of the same pass. tx_frame_put, tx_encode_put
# and rx_decode_put fire only after that state, so they start no stage; the latter two
# end encode and decode, which so also hold the delay of the codec's put thread after
# it handed the frame on, and can exceed the stage after.
ST22P_STAGES = {
    "TX": (
        ("encode", "tx_encode_get", "tx_encode_put"),
        # until the transport takes the frame, with its slack before its slot
        ("encode to send", "tx_encode_get", "tx_frame_next"),
    ),
    "RX": (
        ("decode wait", "rx_frame_available", "rx_decode_get"),
        ("decode", "rx_decode_get", "rx_decode_put"),
        ("receive to app", "rx_frame_available", "rx_frame_get"),
    ),
}
ST22P_ALL_STAGES = [s for d in ST22P_STAGES.values() for s in d]
ST22P_BUCKET_NS = 100_000

RE_ST22P_STAT = re.compile(r"^@st22p(_n|_sum|_max)?\[(\d+)(?:, (\d+))?\]: (\d+)$", re.M)

# The name a thread takes from RxTxApp when it sets none of its own: an st22p
# plugin's, and MTL's CNI thread (mt_cni.c), which polls a few packets of the
# control plane. MTL's kernel-socket and shared-RSS threads (mt_dp_socket.c,
# mt_shared_rss.c) set none either, which the perf pair's PMD ports do not start.
CODEC_THREAD = "RxTxApp"

# The one tasklet whose calls that do not return MTL_TASKLET_ALL_DONE are its work:
# rvs_pkt_rx, when it received packets. In a paced run the TX builder builds in calls
# that return ALL_DONE, as its ring to the transmitter is full and the bulk waits in
# its inflight, and the transmitter returns pending while a packet waits for the
# pacer, so their work cannot be told from their polling.
WORK_TASKLET = "rvs_pkt_rx"
# RxTxApp's frame threads, a thread a session (tx_st20p_app.c, rx_st20p_app.c): they
# fill or read the frames, and MTL converts a frame of another pixel format on them,
# in st20p_tx_put_frame() and st20p_rx_get_frame(). st22p's (tx_st22p_app.c,
# rx_st22p_app.c) only fill or read them: its codec's threads are CODEC_THREAD.
APP_THREAD = re.compile(r"(tx|rx)_st2[02]p_\d+")
DUMP_PERIOD_S = 10  # MT_STAT_INTERVAL_S_DEFAULT

RECORD = re.compile(r"^\d+ [LT] ")
RE_SCH = re.compile(
    r"SCH\((\d+):[^)]*\): tasklets \d+, lcore \d+\(t_pid: (\d+)\), avg loop (\d+) ns"
)
RE_FPS = re.compile(r"(RX|TX)_VIDEO_SESSION\((\d+),(\d+):[^)]*\): fps ([\d.]+)")
RE_BUSY = re.compile(
    r"(RX|TX)_VIDEO_SESSION\((\d+),(\d+)\): throughput .*cpu busy ([\d.]+)"
)
RE_DEV = re.compile(
    r"DEV\((\d+)\): Avr rate, tx: ([\d.]+) Mb/s, rx: ([\d.]+) Mb/s, pkts, tx: (\d+), rx: (\d+)"
)
RE_INCOMPLETE = re.compile(r"RX_VIDEO_SESSION\(\d+,\d+\): incomplete frames (\d+)")
RE_HW_DROP = re.compile(r"DEV\(\d+\): Status: rx_hw_dropped_packets (\d+)")
# Printed only for a session that holds a DMA device.
RE_DMA = re.compile(r"RX_VIDEO_SESSION\((\d+),(\d+)\): pkts (\d+) by dma copy")
# The percentiles are newer than the rest of the line.
RE_TASKLET_TIME = re.compile(
    r"SCH\((\d+),\d+\): tasklet ([^,]+), avg (?P<avg>[\d.]+)us max (?P<max>[\d.]+)us "
    r"min (?P<min>[\d.]+)us(?:, p90 (?P<p90>[\d.]+)us p95 (?P<p95>[\d.]+)us "
    r"p99 (?P<p99>[\d.]+)us)?"
)
RE_SESSION_TIME = re.compile(
    r"(RX|TX)_VIDEO_SESSION\((\d+),(\d+)\): tasklet time avg (?P<avg>[\d.]+)us "
    r"max (?P<max>[\d.]+)us min (?P<min>[\d.]+)us"
)
# TX video counters of a frame sent late, which a dump prints when they moved: 0 in
# a healthy run. The rate limiter's warm-up re-plans are a rate, not 0.
TX_LATE = ("build timeout frames", "epoch drop", "transmitter mismatch troffset")
TX_REPLAN = "transmitter recalculate warmup"
RE_TX_PACING = re.compile(
    rf"TX_VIDEO_SESSION\(\d+,\d+\): ({'|'.join((*TX_LATE, TX_REPLAN))}) (\d+)"
)
# The st22p pipeline's dump lines, by session name, each count since the last: the
# frames an RX application got, and those the codec failed or found no free frame for.
RE_ST22P_RX = re.compile(r"RX_ST22P\(([^)]*)\), frame get try \d+ succ (\d+)")
ST22P_DROPS = {"RX": ("decode fail", "busy drop frame"), "TX": ("encode fail",)}
RE_ST22P_DROP = re.compile(
    rf"_ST22P\([^)]*\), ({'|'.join(n for d in ST22P_DROPS.values() for n in d)}) (\d+)"
)
# The fps key of an st22p RX session: (dir, name, ST22P)
ST22P = "st22p"
# The SVT-JPEG-XS plugin's devices, as st_plugin.c logs each session it gets.
CODEC_DEV = ST22_CODEC_DEVICES["JPEG-XS"]

# The frames an instance delivers, a session's share.
MEAN_FPS = "fps (mean of sessions)"

WINDOWS = ("untraced", "traced", "timed", "sessions")
RX_LOSS = ("incomplete frames", "hw dropped pkts")
LOSS_ROWS = (*RX_LOSS, *TX_LATE, *ST22P_DROPS["RX"], *ST22P_DROPS["TX"])

CALL_STATS = ("avg", "p90", "p95", "p99", "min", "max")


@dataclass
class Dump:
    """One MTL stats dump as the log_msg collector saw it."""

    ts: int
    sch: dict = field(default_factory=dict)  # idx: (avg loop ns, t_pid)
    tasklets: dict = field(default_factory=dict)  # (sch, name): [cnt, sum, wcnt, wsum]
    fps: dict = field(default_factory=dict)  # (dir, m, s) or (dir, name, ST22P): fps
    busy: dict = field(default_factory=dict)  # (dir, m, s): cpu busy
    dev: list = field(default_factory=list)  # [tx, rx Mb/s, rx, tx pkts] of all ports
    ports: dict = field(default_factory=dict)  # port: (tx Mb/s, rx Mb/s)
    counts: Counter = field(default_factory=Counter)  # LOSS_ROWS or TX_REPLAN: sum
    tasklet_times: dict = field(default_factory=dict)  # (sch, name): {stat: us}
    session_times: dict = field(default_factory=dict)  # (dir, m, s): {stat: us}
    dma: dict = field(default_factory=dict)  # (m, s): RX pkts copied by DMA


def _median(values):
    values = list(values)
    return statistics.median(values) if values else None


def _times(rows: str, times: list[dict], stats=CALL_STATS, window="timed") -> dict:
    """The *rows* of a window of call times: per stat, the median of the avg and the
    percentiles of *times*, the least min and the largest max, in us. A build older
    than the percentiles has None for them rather than no key: Scoring.compare() orders the
    rows by their first appearance, so they keep their place and read n/a."""
    out = {}
    for stat in stats:
        values = [t[stat] for t in times if stat in t]
        total = {"min": min, "max": max}.get(stat, _median)
        out[f"{rows} {stat}, {window} (us)"] = total(values) if values else None
    return out


class Metrics:
    """The metrics of an instance in a round, in report order."""

    @staticmethod
    def parse_st22p(text: str) -> dict[str, dict]:
        """ST22P_SCRIPT's output: each stage's 0.1 ms buckets, count, sum and maximum
        (ns)."""
        stages: dict = {}
        for kind, index, bucket, n in RE_ST22P_STAT.findall(text):
            stage = ST22P_ALL_STAGES[int(index)][0]
            s = stages.setdefault(
                stage, {"buckets": Counter(), "n": 0, "sum": 0, "max": 0}
            )
            if kind:
                s[kind[1:]] = int(n)
            else:
                s["buckets"][int(bucket)] = int(n)
        return stages

    @staticmethod
    def st22p_stages(direction: str, stages: dict) -> dict:
        """The rows of each st22p stage of *direction* that Metrics.parse_st22p() has:
        its average and maximum, and, when its buckets hold all its frames, its median
        and 99th percentile, linear in their bucket, the last of which ends at the
        maximum, as Prometheus' histogram_quantile() reads a histogram."""
        m = {}
        for stage, *_ in ST22P_STAGES[direction]:
            s = stages.get(stage)
            if not (s and (n := s["n"]) and s["sum"] and s["max"]):
                continue  # a collector cut short prints part of its maps
            rows = f"st22p {stage}"
            m[f"{rows} avg, timed (ms)"] = s["sum"] / n / 1e6
            for p in (50, 99) if sum(s["buckets"].values()) == n else ():
                rank, seen = n * p / 100, 0
                for bucket, count in sorted(s["buckets"].items()):
                    if seen + count >= rank:
                        break
                    seen += count
                low = bucket * ST22P_BUCKET_NS
                high = min(low + ST22P_BUCKET_NS, s["max"])
                m[f"{rows} p{p}, timed (ms)"] = (
                    low + (high - low) * (rank - seen) / count
                ) / 1e6
            m[f"{rows} max, timed (ms)"] = s["max"] / 1e6
        return m

    @staticmethod
    def of(
        direction, dumps, proc0, proc1, clk_tck, rdt0, rdt1, pmu=None, st22p=False
    ) -> dict:
        """The metrics of one instance in one round, in report order; *dumps* as
        Records.windows() returns them; with *st22p*, its codec's threads apart and its
        drops too."""
        untraced, traced, timed, session_timed = dumps
        m: dict = {}
        for idx in sorted({i for d in untraced for i in d.sch}):
            m[f"sch_{idx} avg loop (ns)"] = _median(
                d.sch[idx][0] for d in untraced if idx in d.sch
            )
        m["video cpu busy (%)"] = _median(
            statistics.mean(v for k, v in d.busy.items() if k[0] == direction)
            for d in untraced
            if any(k[0] == direction for k in d.busy)
        )
        dt = (proc1[0] - proc0[0]) / 1e9
        sch_tids = {d.sch[i][1] for d in untraced for i in d.sch}
        both = proc0[1].keys() & proc1[1].keys()
        ticks = {t: proc1[1][t][0] - proc0[1][t][0] for t in both}
        app_tids = {t for t in both if APP_THREAD.fullmatch(proc1[1][t][2])} - sch_tids
        codec = {t for t in both if proc1[1][t][2] == CODEC_THREAD} if st22p else set()
        codec_tids = codec - sch_tids
        # A thread that slept through the window, as EAL's of an lcore that no scheduler
        # takes, holds no CPU; one that ran, for however short, last ran on its own CPU.
        ran = {t for t in both if proc1[1][t][4] > proc0[1][t][4]}
        # each kind of thread from its own threads, so a kind without any reads 0 CPUs
        cores = {}
        kinds = {
            "scheduler": both & sch_tids,
            "application": app_tids,
            **({"codec": codec_tids} if st22p else {}),
            "other": both - sch_tids - app_tids - codec_tids,
            "all": both,
        }
        for stage, tids in kinds.items():
            cores[stage] = sum(ticks[t] for t in tids) / clk_tck / dt
            cpus = len({proc1[1][t][3] for t in tids & ran})
            m[f"{stage} threads (CPUs)"] = cpus
            m[f"{stage} threads utilization (%)"] = (
                100 * cores[stage] / cpus if cpus else None
            )
        m["sch preemptions (/s)"] = (
            sum(proc1[1][t][1] - proc0[1][t][1] for t in both & sch_tids) / dt
        )
        if rdt0 and rdt1:
            m["memory bandwidth (MB/s)"] = (rdt1[0] - rdt0[0]) / 1e6 / dt
            m["LLC occupancy (MB)"] = rdt1[1] / 1e6
        if pmu and all(pmu.get(e) for e in PMU_EVENTS.split(",")):
            refs, misses = pmu["cache-references"], pmu["cache-misses"]
            m["IPC"] = pmu["instructions"] / pmu["cycles"]
            m["core clock (GHz)"] = pmu["cycles"] / pmu["task-clock"] / 1e6  # ms
            # Over the /proc window: perf's duration_time sums the threads of a -p
            # process. perf counts about 1 s more, the reads, for A and B alike.
            m["LLC hits (M/s)"] = (refs - misses) / 1e6 / dt
            m["LLC misses (M/s)"] = misses / 1e6 / dt
            m["LLC miss ratio (%)"] = 100 * misses / refs
        sessions = {k for d in untraced for k in d.fps if k[0] == direction}
        # The median of each session, so one dump that lost packets does not void
        # the round; the loss counters below report it.
        fps = [_median(d.fps.get(k, 0.0) for d in untraced) for k in sessions]
        m["fps (worst session)"] = min(fps)
        m[MEAN_FPS] = sum(fps) / len(fps)
        if frames := sum(fps):
            for stage, c in cores.items():
                m[f"{stage} threads per frame (ms)"] = c * 1e3 / frames
        # the rate of each port when the instance has two, then of the instance
        rate = 1 if direction == "RX" else 0
        ports = sorted({p for d in untraced for p in d.ports})
        mbps = {
            f", port {p}": [d.ports[p][rate] for d in untraced if p in d.ports]
            for p in (ports if len(ports) > 1 else ())
        }
        mbps[""] = [d.dev[rate] for d in untraced if d.dev]
        for port, values in mbps.items():
            mid = _median(values)
            m[f"{direction} rate{port} (Gb/s)"] = None if mid is None else mid / 1000
        counts = sum((d.counts for d in untraced), Counter())
        for name in RX_LOSS if direction == "RX" else TX_LATE:
            m[name] = counts[name]
        for name in ST22P_DROPS[direction] if st22p else ():
            m[name] = counts[name]
        if direction == "TX":
            m[f"{TX_REPLAN} (/s)"] = counts[TX_REPLAN] / (len(untraced) * DUMP_PERIOD_S)

        base, traced = traced[:1], traced[1:]
        # The loop time MTL always measures, now with the timing cost in it.
        for idx in sorted({i for d in traced for i in d.sch}):
            m[f"sch_{idx} avg loop, traced (ns)"] = _median(
                d.sch[idx][0] for d in traced if idx in d.sch
            )
        if traced:
            per_name: dict = {}
            first, last = base[0], traced[-1]
            dt_ns = last.ts - first.ts
            for key, vals in last.tasklets.items():
                delta = [
                    b - a for a, b in zip(first.tasklets.get(key, [0, 0, 0, 0]), vals)
                ]
                acc = per_name.setdefault(key[1], [0, 0, 0, 0])
                for i, v in enumerate(delta):
                    acc[i] += v
            for name, (cnt, tsum, wcnt, wsum) in sorted(per_name.items()):
                if cnt:
                    m[f"{name} avg (ns/call)"] = tsum / cnt
                if wcnt and name == WORK_TASKLET:
                    m[f"{name} work (ns/call)"] = wsum / wcnt
                    m[f"{name} work (% of a core)"] = 100 * wsum / dt_ns
            pkts = sum(d.dev[2] for d in traced if d.dev)
            work = per_name.get(WORK_TASKLET, [0, 0, 0, 0])[3]
            if pkts and work:
                m["RX work (ns/pkt)"] = work / pkts
        for key in sorted({k for d in timed for k in d.tasklet_times}):
            times = [d.tasklet_times[key] for d in timed if key in d.tasklet_times]
            m.update(_times(f"sch_{key[0]} {key[1]}", times))
        # The video sessions of a scheduler are those of its manager, whose index is
        # its.
        by_sch: dict = {}
        for d in session_timed:
            for (role, idx, _), times in d.session_times.items():
                if role == direction:
                    by_sch.setdefault(idx, []).append(times)
        for idx, times in sorted(by_sch.items()):
            rows = f"sch_{idx} {direction} video session"
            m.update(_times(rows, times, ("avg", "min", "max"), "session timed"))
        return m


class Records:
    """The stat dumps of an instance: read, steady or not, and cut into the windows."""

    @staticmethod
    def parse(records: list[str]) -> list[Dump]:
        dumps: list[Dump] = []
        cur = None
        # an st22p RX session: when it last printed its frames
        st22p_rx: dict[str, int] = {}
        for rec in records:
            ts, kind, msg = rec.split(" ", 2)
            if kind == "T":
                if cur:
                    sch, name, *vals = msg.split()
                    acc = cur.tasklets.setdefault((int(sch), name), [0, 0, 0, 0])
                    for i, v in enumerate(vals):
                        acc[i] += int(v)
                continue
            if DUMP_START in msg:
                cur = Dump(int(ts))
                continue
            if not cur:
                continue
            if DUMP_END in msg:
                dumps.append(cur)
                cur = None
            elif m := RE_SCH.search(msg):
                cur.sch[int(m[1])] = (int(m[3]), int(m[2]))
            elif m := RE_FPS.search(msg):
                cur.fps[(m[1], m[2], m[3])] = float(m[4])
            elif m := RE_BUSY.search(msg):
                cur.busy[(m[1], m[2], m[3])] = float(m[4])
            elif m := RE_DEV.search(msg):
                vals = [float(m[2]), float(m[3]), int(m[5]), int(m[4])]
                cur.ports[int(m[1])] = tuple(vals[:2])
                cur.dev = [a + b for a, b in zip(cur.dev, vals)] if cur.dev else vals
            elif m := RE_INCOMPLETE.search(msg):
                cur.counts["incomplete frames"] += int(m[1])
            elif m := RE_HW_DROP.search(msg):
                cur.counts["hw dropped pkts"] += int(m[1])
            elif m := RE_DMA.search(msg):
                cur.dma[(m[1], m[2])] = int(m[3])
            elif m := RE_TX_PACING.search(msg):
                cur.counts[m[1]] += int(m[2])
            elif m := RE_ST22P_RX.search(msg):
                # its frames since it last printed them, which a dump that skipped its
                # items (mt_stat.c) did not
                if m[1] in st22p_rx:
                    span = (int(ts) - st22p_rx[m[1]]) / 1e9
                    cur.fps[("RX", m[1], ST22P)] = int(m[2]) / span
                st22p_rx[m[1]] = int(ts)
            elif m := RE_ST22P_DROP.search(msg):
                cur.counts[m[1]] += int(m[2])
            elif m := RE_TASKLET_TIME.search(msg):
                times = {k: float(v) for k, v in m.groupdict().items() if v is not None}
                cur.tasklet_times[(int(m[1]), m[2])] = times
            elif m := RE_SESSION_TIME.search(msg):
                times = {k: float(v) for k, v in m.groupdict().items()}
                cur.session_times[(m[1], int(m[2]), int(m[3]))] = times
        if st22p_rx:  # an st22 RX session counts no frames: its own line reads fps 0
            for d in dumps:
                d.fps = {k: v for k, v in d.fps.items() if k[2] == ST22P}
        return dumps

    @staticmethod
    def is_steady(dump: Dump, direction: str, sessions: int, fps: float) -> bool:
        rates = [v for k, v in dump.fps.items() if k[0] == direction]
        return len(rates) == sessions and min(rates) >= FPS_TOLERANCE_PCT * fps

    @staticmethod
    def windows(dumps: list[Dump], t0: int, t1: int) -> tuple[list, list, list, list]:
        """(untraced, traced, timed, sessions) dumps of one run.

        The untraced dumps are those whose whole period lies between the /proc reads
        at *t0* and *t1*, the same span for every instance of the round. traced[0]
        is the dump the tracing started in: only the base of the cumulative
        counters, as its own period was partly untraced; the last is dropped when
        the tracing stopped within it, short of some schedulers. The timed dumps
        hold MTL's call times and the sessions dumps its session times, each but for
        the first, whose period was partly untimed. The last dump of the run is
        dropped, as the application was stopping.
        """
        dumps = dumps[:-1]
        first = t0 + DUMP_PERIOD_S * 10**9
        untraced = [d for d in dumps if first <= d.ts <= t1]
        traced = [d for d in dumps if d.tasklets]
        if len(traced) > 1 and len(traced[-1].tasklets) < len(traced[-2].tasklets):
            traced = traced[:-1]
        timed = [d for d in dumps if d.tasklet_times][1:]
        sessions = [d for d in dumps if d.session_times][1:]
        return untraced, traced, timed, sessions

    @staticmethod
    def delivered(rx: list[Dump], tx: list[Dump], trim: bool = False) -> float | None:
        """The share of what a dump of *tx* sent that a dump of *rx* got or dropped at
        its NIC, as the means of a window's dumps; None for a window without dumps, or
        whose TX sent nothing.

        With *trim*, a window of more than two dumps leaves its first and last out: the
        hosts start and end a window that a probe starts seconds apart, and print their
        dumps at their own times, so a rate that steps at its edge would read as a loss.
        """
        if trim and len(rx) > 2 and len(tx) > 2:
            rx, tx = rx[1:-1], tx[1:-1]
        sent = [d.dev[3] for d in tx if d.dev]
        got = [d.dev[2] + d.counts["hw dropped pkts"] for d in rx if d.dev]
        if not sent or not got or not statistics.mean(sent):
            return None
        return statistics.mean(got) / statistics.mean(sent)
