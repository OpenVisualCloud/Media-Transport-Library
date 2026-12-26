# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation

"""A round's instances, each in a systemd unit of its slot, and their collectors."""

from __future__ import annotations

import os
import re
import socket
from dataclasses import dataclass

from mtl_engine.const import LD_LIB_PATH_REL
from mtl_engine.execute import sh
from mtl_engine.performance_monitoring import format_cpus, parse_cpus

from .host import (
    COLLECTOR_CPU,
    MAIN_LCORE,
    PMU_EVENTS,
    RUN_DIR,
    Pmu,
    Slot,
    stream,
    write_file,
)
from .records import RECORD, ST22P_ALL_STAGES, ST22P_BUCKET_NS, Records

UNIT_PREFIX = "mtl-perf-"

# An explicit newline: BPFTRACE_STRLEN cuts a long message before its own.
LOG_SCRIPT = 'usdt::sys:log_msg { printf("%llu L %s\\n", nsecs, str(arg1)); }'

# Attached, MTL also times 1 loop in 64 of every tasklet, which the dump counts.
STAT_SCRIPT = (
    'usdt::sys:tasklet_stat { printf("%llu T %d %s %llu %llu %llu %llu\\n", '
    "nsecs, arg0, str(arg1), arg2, arg3, arg4, arg5); }"
)
# The probe of each window after the traced one, which every release has: while it is
# attached MTL times every tasklet call, or every video session inside the call of its
# tasklet, and the dump prints the times since the last one. Each has a window of its
# own, as timing the sessions would add to the times of the calls.
TIME_SCRIPTS = {
    "timed": "usdt::sys:tasklet_time_measure {}",
    "sessions": "usdt::sys:sessions_time_measure {}",
}

# Each stage's time of each frame, by its session and buffer (arg0, arg1, as each
# probe of ST22P_STAGES gives them), by its index in ST22P_ALL_STAGES: its count in 0.1 ms
# buckets, its count, sum and maximum, which bpftrace prints as its unit stops. A stage
# has a start time @t of its own, which its end deletes: bpftrace detaches its probes
# one by one as it stops, so the end of a stage whose start went first would read the
# frame's last pass, a whole buffer earlier. No END probe, which bpftrace 0.14 cannot
# attach with -p.
ST22P_SCRIPT = " ".join(
    f"usdt::st22p:{probe} {{ "
    + "".join(
        f"if (@t[{n}, arg0, arg1]) {{ $d = nsecs - @t[{n}, arg0, arg1]; "
        f"delete(@t[{n}, arg0, arg1]); @st22p[{n}, $d / {ST22P_BUCKET_NS}] = count(); "
        f"@st22p_n[{n}] = count(); @st22p_sum[{n}] = sum($d); @st22p_max[{n}] = max($d); }} "
        for n, (_, _, end) in enumerate(ST22P_ALL_STAGES)
        if end == probe
    )
    + "".join(
        f"@t[{n}, arg0, arg1] = nsecs; "
        for n, (_, start, _) in enumerate(ST22P_ALL_STAGES)
        if start == probe
    )
    + "}"
    for probe in sorted({p for _, *ends in ST22P_ALL_STAGES for p in ends})
)

# The keys of a map, which bpftrace caps at 4096 by default and drops beyond, unsaid:
# a stage that spreads over many buckets needs more.
ST22P_ENV = ["BPFTRACE_MAP_KEYS_MAX=65536"]

# An RX VF sends nothing but its ARP replies at its start, so the perf pair's switch
# forgets it 300 to 600 s later, as 802.1D aging sweeps, and floods its streams over the
# VLAN (doc/development/perf_compare.md §3.6). An ARP probe for it from the companion's
# PF of the matching port, this often, has it reply, also soon after the switch lost its
# MAC.
ARP_PERIOD_S = 10
ARP_UNIT = f"{UNIT_PREFIX}arp"
# Sends each hex frame of its arguments out of the interface before it, every period,
# until SIGINT; a frame that a link down refuses waits for the next.
ARP_SCRIPT = f"""\
import socket, sys, time
frames = []
for iface, frame in zip(sys.argv[1::2], sys.argv[2::2]):
    s = socket.socket(socket.AF_PACKET, socket.SOCK_RAW)
    s.bind((iface, 0))
    frames.append((iface, s, bytes.fromhex(frame)))
    print(iface, frame, flush=True)
try:
    while True:
        for iface, s, frame in frames:
            try:
                s.send(frame)
            except OSError as e:
                print(iface, e, flush=True)
        time.sleep({ARP_PERIOD_S})
except KeyboardInterrupt:
    pass
"""

# Enough lines of a collector log to hold the last complete dump of 64 sessions.
TAIL_LINES = 3000
# Prints the Cpus_allowed_list of the /proc status file it is given.
CPUS_ALLOWED = "awk '/^Cpus_allowed_list/ {print $2}'"


@dataclass
class Instance:
    """One application of one instance: a TX or an RX process on one host."""

    host: object
    name: str
    role: str
    label: str
    slot: Slot
    tree: str
    log: str
    rdt: str | None = None
    perf: str | None = None
    pid: int = 0
    traced: bool = False  # the build has the traced window's probes
    window: str = ""  # the kind of the probes attached beside the log's, if any
    script: str = ""  # the command its unit ran, see start()
    dma: bool = False  # its command gives it a DMA device
    st22p: bool = False  # its sessions are st22p, a codec plugin's

    @property
    def units(self) -> list[str]:
        window = [f"{self.name}-{self.window}"] if self.window else []
        return [self.name, f"{self.name}-log", *window]

    def start(self, mtl_path: str, app_cmd: str) -> None:
        """Start *app_cmd* in its slot's cpuset, with its own tree at <mtl>/.local_install.

        MTL gives EAL MAIN_LCORE as the main lcore, so the cpuset has it and its
        node's memory too: DPDK allocates on the main lcore's node for a thread that
        is no lcore and asks for no node, and its dmadev data only there.

        An st22p instance gets no realtime policy: SVT-JPEG-XS gives its threads
        SCHED_FIFO 99 as root (SvtThreads.c), which only warns when refused, and they
        would starve the application threads on the CPUs they share, which CFS
        schedules. MTL takes none.
        """
        libs = ":".join(f"{mtl_path}/{p}" for p in LD_LIB_PATH_REL.split(":"))
        join_rdt = f"echo $$ > {self.rdt}/tasks && " if self.rdt else ""
        self.script = (
            f"mount --bind {self.tree} {mtl_path}/.local_install && "
            "mkdir -p /var/run/imtl && mount -t tmpfs tmpfs /var/run/imtl && "
            f"{join_rdt}cd {mtl_path} && exec env LD_LIBRARY_PATH={libs} {app_cmd}"
        )
        write_file(self.host, f"{self.log}.sh", self.script + "\n")
        self.pid = Units.start(
            self.host,
            self.name,
            f"unshare --mount --ipc --propagation private sh {self.log}.sh",
            [
                f"AllowedCPUs={format_cpus({MAIN_LCORE, *self.slot.cpus})}",
                f"AllowedMemoryNodes={format_cpus({self.slot.main_node, self.slot.node})}",
                "Nice=-20",
                *(["RestrictRealtime=yes"] if self.st22p else []),
            ],
            self.log,
        )
        # Until the unit's shell execs the application, bpftrace -p finds no probes.
        sh(
            self.host,
            f"timeout 30 sh -c 'until grep -qs libmtl /proc/{self.pid}/maps; "
            "do sleep 0.1; done'",
            check=False,
        )

    def collect(self, kind: str, script: str, env=()) -> None:
        write_file(self.host, f"{self.log}.{kind}.bt", script + "\n")
        Units.start(
            self.host,
            f"{self.name}-{kind}",
            f"bpftrace -p {self.pid} {self.log}.{kind}.bt",
            [f"AllowedCPUs={COLLECTOR_CPU}"],
            f"{self.log}.{kind}",
            env=["BPFTRACE_STRLEN=200", *env],
        )

    def trace(self) -> None:
        """Attach sys:tasklet_stat, if the build has it; one without it has no traced
        window."""
        out = sh(self.host, f"bpftrace -l 'usdt:*:sys:*' -p {self.pid}", check=False)
        probes = set(re.findall(r"sys:(\w+)", out))
        if "log_msg" not in probes:  # attached since the start, so the listing failed
            raise RuntimeError(f"{self.name}: bpftrace lists no sys probes: {out}")
        self.traced = "tasklet_stat" in probes
        if self.traced:
            self.collect("trace", STAT_SCRIPT)
            self.window = "trace"

    def time(self, kind: str) -> None:
        """Attach TIME_SCRIPTS[*kind*] in place of the probes of the window before.

        Each window has its probes alone: full timing would add to the sampled
        counters, and timing the sessions to the call times.
        """
        if self.window:
            sh(self.host, f"systemctl stop {self.name}-{self.window}", check=False)
        self.collect(kind, TIME_SCRIPTS[kind])
        self.window = kind

    def pmu_start(self) -> None:
        """Count PMU_EVENTS of the process with perf stat, until pmu_stop()."""
        if self.perf:
            Units.start(
                self.host,
                f"{self.name}-pmu",
                f"{self.perf} stat -x, -e {PMU_EVENTS} -p {self.pid}",
                [f"AllowedCPUs={COLLECTOR_CPU}"],
                f"{self.log}.pmu",
            )

    def pmu_stop(self) -> dict[str, float]:
        """Stop the perf stat of pmu_start(): on SIGINT it writes its counts to its log."""
        if not self.perf:
            return {}
        sh(self.host, f"systemctl stop {self.name}-pmu", check=False)
        return Pmu.parse(sh(self.host, f"cat {self.log}.pmu", check=False))

    def records(self, tail: int = 0) -> list[str]:
        """The collector lines of all kinds in time order, or the last *tail* of each."""
        cut = f" | tail -n {tail}" if tail else ""
        out = stream(
            self.host,
            f"for f in {self.log}.log {self.log}.trace; do "
            f"[ ! -f $f ] || cat $f{cut}; done",
        )
        lines = [line for line in out.split("\n") if RECORD.match(line)]
        return sorted(lines, key=lambda line: int(line.split(" ", 1)[0]))

    def pin_app_threads(self) -> str:
        """Move the threads that may run on more than one CPU off the scheduler CPUs.

        EAL pins each thread it starts to one CPU; CFS would move one that the
        main thread started, as the application's, onto a CPU that a scheduler
        polls. Each gets one of the free CPUs in turn: the kernel
        balances no task across isolated CPUs, so threads that shared a mask
        would all stay on the CPU they started on. Returns why it could not, or "".
        """
        dumps = Records.parse(self.records(tail=TAIL_LINES))
        tids = [tid for _, tid in dumps[-1].sch.values()] if dumps else []
        if 0 in tids:  # a dump from before mtl_start(): t_pid 0
            return "the schedulers have not started"
        out = sh(
            self.host,
            f"for t in {' '.join(map(str, tids))}; do "
            f"{CPUS_ALLOWED} /proc/{self.pid}/task/$t/status 2>/dev/null; done",
            check=False,
        )
        busy = parse_cpus(",".join(out.split()))
        if not busy:
            return "no scheduler thread found"
        free = [c for c in self.slot.cpus if c not in busy]
        if not free:
            return "the schedulers use every CPU of the slot"
        sh(
            self.host,
            f"cpus=({' '.join(map(str, free))}); n=0; "
            f"for t in /proc/{self.pid}/task/*; do "
            f"case $({CPUS_ALLOWED} $t/status) in *[,-]*) ;; *) continue ;; esac; "
            "taskset -pc ${cpus[n++ % ${#cpus[@]}]} ${t##*/} >/dev/null; "
            "done",
            check=False,
        )
        return ""

    def proc(self) -> tuple[int, dict[int, tuple[int, int, str, int, int]]]:
        """(CLOCK_MONOTONIC ns, {tid: (cpu ticks, involuntary switches, name, cpu,
        run ns)}), cpu the CPU the thread last ran on, run ns its time on a CPU from
        schedstat, which counts a run shorter than a tick.

        CLOCK_MONOTONIC is the clock of the bpftrace timestamps.
        """
        out = sh(
            self.host,
            f"grep -m1 'now at' /proc/timer_list; for t in /proc/{self.pid}/task/*; do "
            "s=$(cat $t/stat) && r=$(cat $t/schedstat) && "
            "n=$(grep ^nonvoluntary_ctxt_switches $t/status) && "
            "c=${s#*(} && c=${c%)*} && c=${c//[[:space:]]/_} && "
            'echo "${t##*/} ${c:-_} ${s##*) } ${r%% *} ${n##*[[:space:]]}" || :; '
            "done 2>/dev/null",
        ).split("\n")
        threads = {}
        for line in filter(None, out[1:]):
            f = line.split()
            # f[2] is field 3 of /proc/<pid>/stat, so utime and stime are f[13] and f[14],
            # processor f[38].
            threads[int(f[0])] = (
                int(f[13]) + int(f[14]),
                int(f[-1]),
                f[1],
                int(f[38]),
                int(f[-2]),
            )
        return int(out[0].split()[2]), threads

    def save(self, out_dir: str) -> None:
        """Copy the application log and the collector records to *out_dir*."""
        os.makedirs(out_dir, exist_ok=True)
        st22p = (".st22p",) if self.st22p else ()
        for suffix in ("", ".log", ".trace", ".pmu", *st22p):
            path = f"{self.log}{suffix}"
            with open(os.path.join(out_dir, os.path.basename(path)), "w") as f:
                f.write(stream(self.host, f"[ ! -f {path} ] || cat {path}"))


class Units:
    """The transient systemd units of a host's instances and collectors."""

    @staticmethod
    def stop_all(host) -> None:
        sh(
            host,
            f"systemctl stop '{UNIT_PREFIX}*' 2>/dev/null; "
            f"systemctl reset-failed '{UNIT_PREFIX}*' 2>/dev/null; true",
        )

    @staticmethod
    def start(host, name: str, cmd: str, props: list[str], log: str, env=()) -> int:
        """Start *cmd* as the transient service *name* and return its main PID.

        systemd expands $ in ExecStart=, so *cmd* carries no script text: the
        callers put that in a file.
        """
        props = [
            *props,
            "KillSignal=SIGINT",
            "TimeoutStopSec=60",
            f"StandardOutput=file:{log}",
        ]
        sh(
            host,
            f"systemctl reset-failed {name} 2>/dev/null; systemd-run --unit={name} --quiet "
            + " ".join(f"-p {p}" for p in props)
            + "".join(f" -E {e}" for e in env)
            + f" -- {cmd}",
        )
        return int(sh(host, f"systemctl show -p MainPID --value {name}"))

    @staticmethod
    def inactive(host, names: list[str]) -> list[str]:
        """The units of *names* that do not run."""
        states = sh(host, f"systemctl is-active {' '.join(names)}", check=False).split()
        return [n for n, state in zip(names, states) if state != "active"]


class ArpKeepalive:
    """The companion's ARP probes for each RX VF, whose replies keep the switch
    learning its MAC."""

    @staticmethod
    def probe(mac: str, ip: str) -> bytes:
        """A broadcast ARP probe (RFC 5227) from *mac* asking for *ip*: its sender IP is
        0, so no host caches it."""
        sha = bytes.fromhex(mac.replace(":", ""))
        arp = bytes.fromhex("0001080006040001") + sha + bytes(10) + socket.inet_aton(ip)
        return b"\xff" * 6 + sha + b"\x08\x06" + arp

    @staticmethod
    def start(host, pairs: list[tuple[str, str]]) -> None:
        """Probe for each (VF, IP) of *pairs* from the PF of the VF every ARP_PERIOD_S,
        in the unit ARP_UNIT until Units.stop_all()."""
        out = sh(
            host,
            "; ".join(
                f"n=$(ls /sys/bus/pci/devices/{vf}/physfn/net) && "
                "echo $n $(cat /sys/class/net/$n/address)"
                for vf, _ in pairs
            ),
        ).split()
        if len(out) != 2 * len(pairs):
            raise RuntimeError(
                f"{host.name}: no PF and MAC of each VF of {pairs}: {out}"
            )
        args = [
            f"{pf} {ArpKeepalive.probe(mac, ip).hex()}"
            for (pf, mac), (_, ip) in zip(zip(out[::2], out[1::2]), pairs)
        ]
        write_file(host, f"{RUN_DIR}/arp.py", ARP_SCRIPT)
        Units.start(
            host,
            ARP_UNIT,
            f"python3 -I {RUN_DIR}/arp.py {' '.join(args)}",
            [f"AllowedCPUs={COLLECTOR_CPU}"],
            f"{RUN_DIR}/arp.log",
        )
