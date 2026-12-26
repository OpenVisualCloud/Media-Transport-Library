# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation

"""The hosts of a perf-compare run: their slots, the L3 ways of each (CAT) and perf stat."""

from __future__ import annotations

import base64
import logging
import re
import shlex
from dataclasses import dataclass, field, replace

from mtl_engine.dma import bind_dma_to_vfio
from mtl_engine.performance_monitoring import parse_cpus

logger = logging.getLogger(__name__)

RUN_DIR = "/tmp/mtl-perf-compare"

RESCTRL = "/sys/fs/resctrl"
RDT_PREFIX = "mtl_perf_"
RDT_SAVE = "/run/mtl-perf-compare.schemata"
# The collectors run on an OS core, outside both slots
# (Layout.slots() leaves cores 0 and 1).
COLLECTOR_CPU = 1
# MTL gives EAL "-l 0,<lcores>", so the other OS core is every instance's main lcore.
MAIN_LCORE = 0
# The fewest CPUs of a slot: the application threads', one for MTL's system tasklets
# and one for a scheduler.
SLOT_CPUS = 3
# A slot of isolated cores worth taking over a larger one of cores that are not: enough
# for a port of 1080p59 RX without DMA (doc/development/perf_compare.md §3.1).
ISOLATED_SLOT_CPUS = 8

# perf stat's counts of a process: its CPU time, IPC and clock, and its L3 traffic.
PMU_EVENTS = "task-clock,cycles,instructions,cache-references,cache-misses"

# A count of perf stat -x, "<count>,<unit>,<event>,..."; not an error or <not counted>.
RE_PERF = re.compile(r"^([\d.]+),[^,]*,([^,]+)", re.M)


def sh(host, script: str, check: bool = True) -> str:
    """Run *script* as root on *host* and return its output."""
    res = host.connection.execute_command(
        f"sudo -n bash -c {shlex.quote(script)}",
        shell=True,
        stderr_to_stdout=True,
        expected_return_codes=None,
    )
    if check and res.return_code != 0:
        raise RuntimeError(
            f"{host.name}: rc {res.return_code} from {script!r}: {res.stdout}"
        )
    return res.stdout or ""


def stream(host, script: str) -> str:
    """Output of *script*, read while it runs.

    mfd_connect returns the output of execute_command only at the end, and the
    command stalls once that output fills the SSH channel window.
    """
    proc = host.connection.start_process(
        f"sudo -n bash -c {shlex.quote(script)}", shell=True
    )
    return "".join(proc.get_stdout_iter())


def write_file(host, path: str, text: str) -> None:
    """Write *text* to *path* on *host*, untouched by any quoting layer."""
    sh(host, f"echo {base64.b64encode(text.encode()).decode()} | base64 -d > {path}")


@dataclass
class Slot:
    """The CPUs and the ports of one slot on one host.

    The first CPU is its instance's application and EAL control threads', the
    others its --lcores: the schedulers take some, and the application threads
    also the ones they leave.
    """

    idx: int
    node: int
    cpus: list[int]
    isolated: bool
    ports: list[int] = field(default_factory=list)  # its VFs, indices into Side.vfs
    main_node: int = 0  # the NUMA node of MAIN_LCORE


@dataclass
class Side:
    """The applications of one direction: one host, and the VFs and slots of its
    instances."""

    host: object
    role: str  # "rx" or "tx"
    mtl_path: str
    vfs: list[str]
    slots: list[Slot]
    rdt: list[str]
    perf: str | None = None  # a perf that counts PMU_EVENTS, see Pmu.tool()
    # the DSA of each slot, Layout.bind_dsas()
    dma: list[str] = field(default_factory=list)


def runner_busy(host) -> bool:
    """True while a GitHub Actions job runs on *host*; the perf hosts also serve other repos."""
    return sh(host, "pgrep -x Runner.Worker", check=False).strip() != ""


class Layout:
    """Where a host's slots are: their CPUs and ports, the speed of their links and their
    DSAs."""

    @staticmethod
    def slots(host, pf: str, count: int = 2) -> list[Slot]:
        """Split the physical cores of *pf*'s NUMA node into *count* equal slots, a
        hardware thread a core, so no slot owns an SMT sibling of another's, after the
        node's first two cores, which stay with the OS: of its isolated cores when they
        give each ISOLATED_SLOT_CPUS or are at least as many as the others, else of the
        others, so all slots are alike."""
        lines = sh(
            host,
            f"n=$(cat /sys/bus/pci/devices/{pf}/numa_node); [ $n -ge 0 ] || n=0; "
            f"echo $n /sys/devices/system/cpu/cpu{MAIN_LCORE}/node*; "
            "cat /sys/devices/system/node/node$n/cpulist /sys/devices/system/cpu/isolated "
            "/sys/devices/system/cpu/cpu[0-9]*/topology/thread_siblings_list",
        ).split("\n")
        nic_node, main_node = lines[0].split()
        node, node_cpus, isolated = (
            int(nic_node),
            parse_cpus(lines[1]),
            set(parse_cpus(lines[2])),
        )
        first_threads = {min(parse_cpus(line)) for line in lines[3:] if line.strip()}
        pool = sorted(c for c in node_cpus if c in first_threads)[2:]
        iso = [c for c in pool if c in isolated]
        others = [c for c in pool if c not in isolated]
        enough = min(count * ISOLATED_SLOT_CPUS, len(others))
        picked = iso if len(iso) >= enough else others
        cores = len(picked) // count
        if cores < SLOT_CPUS:
            raise RuntimeError(
                f"{host.name}: NUMA node {node} has {len(iso)} isolated free cores and "
                f"{len(others)} others, not {count * SLOT_CPUS} of either"
            )
        return [
            Slot(
                i,
                node,
                picked[i * cores : (i + 1) * cores],
                set(picked) <= isolated,
                [i],
                main_node=int(main_node.rsplit("node", 1)[1]),
            )
            for i in range(count)
        ]

    @staticmethod
    def nic_slots(nics: str, nic0: Slot, nic1: Slot) -> list[Slot]:
        """The slots of a host from Layout.slots()'s slot of each NIC's node, a socket
        each, both of as many CPUs as the smaller has: for split, slot 0 has port 0 of
        NIC 0 and slot 1 that of NIC 1; for redundant and whole, both ports of either
        NIC."""
        cores = min(len(nic0.cpus), len(nic1.cpus))
        # redundant: ST 2022-7, port 0 the primary and port 1 the redundant leg
        ports = ([0], [2]) if nics == "split" else ([0, 1], [2, 3])
        return [
            replace(s, idx=i, cpus=s.cpus[:cores], ports=p)
            for i, (s, p) in enumerate(zip((nic0, nic1), ports))
        ]

    @staticmethod
    def two_cards(pfs: list[str]) -> bool:
        """Whether *pfs* are the two ports of one card, then the two of another."""
        cards = [pf.rsplit(".", 1)[0] for pf in pfs]
        return len(cards) == 4 and cards[0] == cards[1] != cards[2] == cards[3]

    @staticmethod
    def speeds(host, pfs: list[str]) -> list[int]:
        """The speed in Mb/s of each PF of *pfs*, 0 without a link, once it has a
        carrier or 20 s on."""
        result = host.connection.execute_command(
            f"for pf in {' '.join(pfs)}; do i=$(ls /sys/bus/pci/devices/$pf/net); "
            'for n in $(seq 20); do [ "$(cat /sys/class/net/$i/carrier)" = 1 ] && break; '
            'sleep 1; done; echo "$(cat /sys/class/net/$i/speed)"; done 2>/dev/null',
            shell=True,
            expected_return_codes=None,
        )
        out = (result.stdout or "").splitlines()
        return [
            int(s) if s.isdigit() else 0 for s in out + [""] * (len(pfs) - len(out))
        ]

    @staticmethod
    def slow_port(pf: str, speed: int, bps: float) -> str | None:
        """Why *pf*, at *speed* Mb/s, carries less than *bps*, if it does."""
        if bps <= speed * 10**6:
            return None
        return f"{pf} links at {speed / 1000:g} Gb/s" if speed else f"{pf} has no link"

    @staticmethod
    def bind_dsas(host, slots: list[Slot]) -> list[str]:
        """Bind a DSA on each slot's NUMA node to vfio-pci and return their PCI
        addresses.

        MTL gives a session only a DMA device on its port's node, and vfio gives one to
        a single process, so each slot of a node takes a DSA of its own: the i-th slot
        on a node its i-th DSA by address. host_dma_devices has lifted vfio-pci's
        denylist on DSA for the session; lifting it here would reload vfio-pci and
        unbind the VFs.
        """
        out = sh(
            host,
            "cat /sys/module/vfio_pci/parameters/disable_denylist; "
            "for d in /sys/bus/pci/devices/*; do "
            '[ "$(cat $d/vendor):$(cat $d/device)" = 0x8086:0x0b25 ] && '
            "echo ${d##*/} $(cat $d/numa_node); done",
            check=False,
        ).split("\n")
        if out[0].strip() != "Y":
            raise RuntimeError(
                f"{host.name}: vfio-pci still refuses DSA (its denylist)"
            )
        by_node: dict = {}
        for bdf, node in sorted(line.split() for line in out[1:] if line.strip()):
            by_node.setdefault(int(node), []).append(bdf)
        picked = []
        for slot in slots:
            nth = [s.idx for s in slots if s.node == slot.node].index(slot.idx)
            dsa = by_node.get(slot.node, [])
            if nth >= len(dsa):
                raise RuntimeError(
                    f"{host.name}: NUMA node {slot.node} has {len(dsa)} DSA, its slots "
                    f"need {nth + 1}"
                )
            if not bind_dma_to_vfio(host, dsa[nth]):
                raise RuntimeError(f"{host.name}: DSA {dsa[nth]} is not on vfio-pci")
            picked.append(dsa[nth])
        return picked


class Cat:
    """The L3 ways of each slot (CAT), and the RDT counters of a slot's group."""

    @staticmethod
    def teardown(host) -> None:
        """Remove the slot groups and give the default group its saved L3 ways back."""
        sh(
            host,
            f"for g in {RESCTRL}/{RDT_PREFIX}*; do [ ! -d $g ] || rmdir $g; done; "
            f"[ ! -f {RDT_SAVE} ] || {{ cat {RDT_SAVE} > {RESCTRL}/schemata && rm {RDT_SAVE}; }}",
        )

    @staticmethod
    def setup(host, slots: list[Slot], partition: bool = True) -> list[str]:
        """Give each of the two *slots* an equal, exclusive share of the L3 ways in the
        L3 domain of their CPUs, and the rest of the host the other ways there; or all
        the ways without *partition*, for slots that share no L3: their groups only
        monitor.

        Returns a group path per slot, or [] when the host has no L3 allocation or
        another user owns resctrl.
        """
        Cat.teardown(host)
        cpus = " ".join(f"cpu{s.cpus[0]}" for s in slots)
        out = sh(
            host,
            f"grep -qw cat_l3 /proc/cpuinfo || exit 0; "
            f"[ -d {RESCTRL}/info ] || mount -t resctrl resctrl {RESCTRL} || exit 0; "
            f"[ -d {RESCTRL}/info/L3 ] || {{ echo no-L3; exit 0; }}; "
            f"cat {RESCTRL}/info/L3/cbm_mask {RESCTRL}/info/L3/min_cbm_bits "
            f"{RESCTRL}/info/L3/shareable_bits; grep '^ *L3:' {RESCTRL}/schemata; "
            f"echo l3=$(for c in {cpus}; do cat /sys/devices/system/cpu/$c/cache/index3/id; "
            "done | sort -u | paste -sd,); "
            f"find {RESCTRL} -mindepth 1 -maxdepth 1 -type d -printf '%f\\n'",
            check=False,
        ).split()
        if out == ["no-L3"]:
            logger.warning(f"{host.name}: resctrl has no L3 allocation (CDP?); no CAT")
        if len(out) < 5:
            return []
        others = set(out[5:]) - {"info", "mon_data", "mon_groups"}
        if others:
            logger.warning(
                f"{host.name}: resctrl groups {sorted(others)} exist; no CAT"
            )
            return []
        full, min_bits, shared = int(out[0], 16), int(out[1]), int(out[2], 16)
        domains = [d.split("=")[0] for d in out[3].split(":", 1)[1].split(";")]
        paths = [f"{RESCTRL}/{RDT_PREFIX}{i}" for i in (0, 1)]
        if not partition:
            line = "L3:" + ";".join(f"{d}={full:x}" for d in domains)
            sh(
                host,
                " && ".join(
                    f"mkdir {p} && echo '{line}' > {p}/schemata" for p in paths
                ),
            )
            logger.info(
                f"{host.name}: no CAT, the slots share no L3; RDT monitors them"
            )
            return paths
        # the L3 domains of the slots' CPUs, which their cache ids name
        own = [d for d in domains if d in out[4].removeprefix("l3=").split(",")]
        if not own:
            logger.warning(
                f"{host.name}: no L3 domain of the slots' CPUs {cpus}; no CAT"
            )
            return []
        ways = bin(full).count("1")
        share = ways // 3
        # A CBM must be contiguous, so the slots take one end of it and the rest of the
        # host the other; the end without the ways the NIC writes into (DDIO, the
        # shareable bits), so neither slot shares them.
        block = (1 << 2 * share) - 1
        ends = [off for off in (0, ways - 2 * share) if not (block << off) & shared]
        if share < min_bits or not ends:
            logger.warning(f"{host.name}: cannot split {ways} L3 ways equally; no CAT")
            return []
        slot0 = ((1 << share) - 1) << ends[0]
        masks = [full & ~(slot0 | slot0 << share), slot0, slot0 << share]
        # a line for some domains leaves the others as they were
        lines = ["L3:" + ";".join(f"{d}={m:x}" for d in own) for m in masks]
        sh(
            host,
            f"grep '^ *L3:' {RESCTRL}/schemata > {RDT_SAVE} && "
            f"echo '{lines[0]}' > {RESCTRL}/schemata && "
            + " && ".join(
                f"mkdir {p} && echo '{line}' > {p}/schemata"
                for p, line in zip(paths, lines[1:])
            ),
        )
        logger.info(f"{host.name}: CAT {share} of {ways} L3 ways per slot")
        return paths

    @staticmethod
    def counters(host, group: str | None) -> tuple[int, int] | None:
        """(mbm_total_bytes, llc_occupancy) of *group* summed over its L3 domains."""
        if not group:
            return None
        out = sh(
            host,
            f"cat {group}/mon_data/mon_L3_*/mbm_total_bytes; echo -; "
            f"cat {group}/mon_data/mon_L3_*/llc_occupancy",
            check=False,
        )
        total, _, occupancy = out.partition("-")
        try:
            return sum(map(int, total.split())), sum(map(int, occupancy.split()))
        except ValueError:
            return None


class Pmu:
    """perf stat on a host: a perf that counts PMU_EVENTS, and what it counted."""

    @staticmethod
    def tool(host) -> str | None:
        """A perf on *host* that counts every event of PMU_EVENTS, or None.

        Ubuntu's /usr/bin/perf refuses to run without the linux-tools of the running
        kernel; the perf of another installed version counts these events. perf exits
        0 on an event it cannot count, so its counts decide.
        """
        found = sh(
            host,
            "ls -d /usr/bin/perf 2>/dev/null; "
            "ls -d /usr/lib/linux-tools/*/perf 2>/dev/null | sort -rV",
            check=False,
        )
        for perf in found.split():
            out = sh(host, f"{perf} stat -x, -e {PMU_EVENTS} -- true", check=False)
            if Pmu.parse(out).keys() >= set(PMU_EVENTS.split(",")):
                return perf
        return None

    @staticmethod
    def parse(text: str) -> dict[str, float]:
        """{event: count} of perf stat -x, output, without what perf could not count."""
        return {event: float(count) for count, event in RE_PERF.findall(text)}
