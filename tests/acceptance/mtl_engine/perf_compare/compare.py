# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation

"""A perf-compare case: its options, its RxTxApp instances, its rounds and its report."""

from __future__ import annotations

import json
import logging
import os
import re
import shlex

import pytest
from common.host_setup import ensure_pf_up
from common.nicctl import Nicctl
from mtl_engine import ip_pools
from mtl_engine.const import LOG_FOLDER, RXTXAPP_PATH
from mtl_engine.pcap_compliance import UNPARSABLE_HEIGHT
from mtl_engine.performance_monitoring import format_cpus
from mtl_engine.rxtxapp import RxTxApp, add_port, multicast_groups
from mtl_engine.wire_compliance import (
    CAPTURE_PPS,
    CAPTURE_S,
    CAPTURE_WALL_S,
    PHC_WAIT_S,
    EbuServer,
    frame_packets,
)

from .host import Cat, Layout, Pmu, Side, Slot, sh
from .instance import Units
from .load import Load
from .records import DUMP_PERIOD_S
from .report import Report
from .rounds import WARMUP_S, CompliancePass, Round
from .scoring import Scoring

logger = logging.getLogger(__name__)

FPS = {25: 25.0, 29: 30000 / 1001, 50: 50.0, 59: 60000 / 1001}
ROLES = ("rx", "tx")
# --perf_compare_single_core_<role>: its instances on one scheduler, with the largest
# quota RxTxApp takes, perf-pytest's too
SINGLE_CORE_QUOTA = 99
# The most video sessions of one direction an MTL scheduler takes.
SCH_MAX_SESSIONS = 60
# The RX queues of a port, as perf-pytest asks for, or one a session of the busiest
# port: a count stops RxTxApp from sizing them (rxtx_app.c).
RX_QUEUES = 64
# The extra arguments go into a root shell script and into the report as they are.
ARGS = re.compile(r"[A-Za-z0-9_ ./:=,+-]*")
# RxTxApp takes a long option with one dash too, and by a prefix no other one has:
# the shortest such prefix, in any release, of each option the case sets itself or
# refuses.
SHORTEST = {
    "tasklet_time": "tasklet_ti",
    "dma_dev": "dm",
    "dma_auto": "dma_a",
    "lcores": "lc",
    "sch_session_quota": "sch_s",
    "sch_data_quota": "sch_d",
    "dedicated_sys_lcore": "de",
    "rx_separate_lcore": "rx_se",
}
# the options that would give a single core instance more schedulers
SCHEDULING = (
    "sch_session_quota",
    "sch_data_quota",
    "dedicated_sys_lcore",
    "rx_separate_lcore",
)
# --perf_compare_nics redundant: perf-pytest's quotas of its redundant multi-core
# cases, as MTL charges a redundant session on both ports, so that the mode measures
# what perf-pytest does
REDUNDANT_QUOTA = {"tx": 36, "rx": 21, "rx dma": 18}
# --perf_compare_dma: the builds whose RX instances copy with a DSA
DMA = {"none": "", "A": "A", "B": "B", "both": "AB"}
# --perf_compare_pixel_format: the applications' frames, which MTL converts from on
# TX and to on RX (st_convert.c); none keeps them in the format on the wire
PIXEL_FORMATS = {
    "none": None,
    "yuv422p10le": "YUV422PLANAR10LE",
    "v210": "V210",
    "y210": "Y210",
}
# --perf_compare_codec: the codec of the st22p sessions, as RxTxApp names it; none runs
# st20p, uncompressed
CODECS = {"none": None, "jpegxs": "JPEG-XS"}
# --perf_compare_nics, doc/development/perf_compare.md: all but single give each build a
# NIC, and so a socket, of its own
NICS = {
    "single": "NIC 0 only, A on port 0 and B on port 1",
    "split": "A on NIC 0 and B on NIC 1, port 0 each, so each build has a CPU socket to itself",
    "redundant": "ST 2022-7, A on NIC 0 and B on NIC 1, each with its primary stream "
    "on port 0 and its redundant stream on port 1",
    "whole": "a whole NIC a build, A on both ports of NIC 0 and B on both of NIC 1, a "
    "CPU socket each",
}


class Options:
    """The case's --perf_compare_* options, which it refuses before it starts anything."""

    @staticmethod
    def given(options: list[str], name: str) -> bool:
        """Whether *options* hold RxTxApp's --*name*, by any prefix it takes."""
        return any(
            (m := re.fullmatch(r"--?(\w+)", t))
            and m[1].startswith(SHORTEST[name])
            and name.startswith(m[1])
            for t in options
        )

    @staticmethod
    def of(config) -> dict:
        """The options of pytest's *config*; the case fails on one it refuses."""
        get = config.getoption
        trees = get("--perf_compare_slots").split(",")
        labels = get("--perf_compare_labels").split(",")
        if len(trees) != 2 or len(labels) != 2:
            pytest.fail(
                "--perf_compare_slots and --perf_compare_labels take two values each"
            )
        opts = {
            "trees": dict(zip("AB", trees)),
            "labels": dict(zip("AB", labels)),
            "args": {
                "A": get("--perf_compare_args_a"),
                "B": get("--perf_compare_args_b"),
            },
            "sessions": get("--perf_compare_sessions"),
            "rounds": get("--perf_compare_rounds"),
            "single_core": tuple(
                r for r in ROLES if get(f"--perf_compare_single_core_{r}")
            ),
            "dma": DMA.get(get("--perf_compare_dma")),
            "nics": get("--perf_compare_nics"),
            "pixel_format": get("--perf_compare_pixel_format"),
            "codec": get("--perf_compare_codec"),
            "compliance": get("--perf_compare_compliance"),
        }
        if not all(ARGS.fullmatch(a) for a in opts["args"].values()):
            pytest.fail(
                "--perf_compare_args_a/b take letters, digits, spaces and _./:=,+-"
            )
        options = [t.split("=")[0] for a in opts["args"].values() for t in a.split()]
        if Options.given(options, "tasklet_time"):
            pytest.fail(
                "--tasklet_time would time every window; the timed window is the case's"
            )
        if Options.given(options, "dma_dev"):
            pytest.fail(
                "--dma_dev would give one DSA to both slots and hosts; --perf_compare_dma "
                "gives each RX instance its own"
            )
        if Options.given(options, "dma_auto"):
            pytest.fail(
                "--dma_auto would let one slot's instance take the other's DSA; "
                "--perf_compare_dma gives each RX instance its own"
            )
        if Options.given(options, "lcores"):
            pytest.fail(
                "--lcores would replace the CPUs of the slot, which the case gives"
            )
        if opts["dma"] is None:
            pytest.fail(f"--perf_compare_dma is one of {', '.join(DMA)}")
        if opts["nics"] not in NICS:
            pytest.fail(f"--perf_compare_nics is one of {', '.join(NICS)}")
        if opts["pixel_format"] not in PIXEL_FORMATS:
            pytest.fail(
                f"--perf_compare_pixel_format is one of {', '.join(PIXEL_FORMATS)}"
            )
        if opts["codec"] not in CODECS:
            pytest.fail(f"--perf_compare_codec is one of {', '.join(CODECS)}")
        if opts["sessions"] < 1 or opts["rounds"] < 1:
            pytest.fail("--perf_compare_sessions and --perf_compare_rounds start at 1")
        given = [n for n in SCHEDULING if Options.given(options, n)]
        if opts["single_core"] and given:
            pytest.fail(
                f"--{given[0]} would give a single core instance more schedulers"
            )
        if opts["single_core"] and opts["sessions"] > SCH_MAX_SESSIONS:
            pytest.fail(
                f"single core takes up to {SCH_MAX_SESSIONS} sessions, as many as an MTL "
                "scheduler"
            )
        # st22p: what its plugin, MTL's st22 or its clip refuse
        if CODECS[opts["codec"]]:
            refused = (
                (
                    opts["sessions"] > SCH_MAX_SESSIONS,
                    f"up to {SCH_MAX_SESSIONS} sessions: MTL puts a TX instance's st22 "
                    "sessions on one scheduler, as their quota counts bytes, not bits",
                ),
                (opts["dma"], "no DMA: MTL's st22 RX copies with none"),
                (
                    opts["pixel_format"] not in ("none", "yuv422p10le"),
                    "pixel_format none or yuv422p10le: its encoder takes the planar clip "
                    "as it is, and st22p converts nothing",
                ),
            )
            if why := [w for bad, w in refused if bad]:
                pytest.fail(
                    f"--perf_compare_codec {opts['codec']} takes {'; '.join(why)}"
                )
        return opts


def _subnet(ip: str, by: int) -> str:
    a, b, c, d = ip.split(".")
    if not 0 < int(c) + by < 256:
        raise ValueError(f"no subnet {by} above {ip}")
    return f"{a}.{b}.{int(c) + by}.{d}"


def _app_cmd(opts, media_config, media_path, fps, test_time, shares, per_group=0):
    """Return app_cmd(side, slot, label) for Round.run(): the RxTxApp of one instance,
    with *shares* of its sessions on each port of its slot, and with *per_group* its
    sessions multicast, that many to a group, for CompliancePass.run().

    It returns the command and the RxTxApp configuration it runs with.
    """
    # Each port has a subnet of its own: port 1 the redundant pools', and NIC 1's
    # ports those 100 above NIC 0's.
    pools = [(ip_pools.tx[0], ip_pools.rx[0]), (ip_pools.tx_r[0], ip_pools.rx_r[0])]
    if opts["nics"] != "single":
        pools += [(_subnet(tx, 100), _subnet(rx, 100)) for tx, rx in pools]

    redundant = opts["nics"] == "redundant"

    def app_cmd(side, slot, label):
        first, *more = side.slots[slot].ports
        tx_ip, rx_ip = pools[first]
        app = RxTxApp(
            RXTXAPP_PATH, config_file_path=f"tests/perf_compare_{side.role}{slot}.json"
        )
        extra = (
            {"input_file": media_path}
            if side.role == "tx"
            else {"rx_queues_cnt": max(RX_QUEUES, *shares)}
        )
        if side.dma and label in opts["dma"]:  # the RX side's DSA of the slot
            extra["dma_dev"] = side.dma[slot]
        if codec := CODECS[opts["codec"]]:
            extra["codec"] = codec
        if side.role in opts["single_core"]:  # the system tasklets on it too
            extra["sch_session_quota"] = SINGLE_CORE_QUOTA
        else:
            extra["dedicated_sys_lcore"] = True
            if redundant:
                key = "rx dma" if "dma_dev" in extra else side.role
                extra["sch_session_quota"] = REDUNDANT_QUOTA[key]
        if redundant:  # the slot's second port carries the redundant leg
            tx_r, rx_r = pools[more[0]]
            extra.update(
                redundant=True,
                nic_port_r=side.vfs[more[0]],
                source_ip_r=tx_r,
                destination_ip_r=rx_r,
            )
        app.create_command(
            session_type="st22p" if codec else "st20p",
            direction=side.role,
            test_mode="unicast",
            transport_format=media_config["format"],
            pixel_format=PIXEL_FORMATS[opts["pixel_format"]]
            or media_config["file_format"],
            width=media_config["width"],
            height=media_config["height"],
            framerate=f"p{fps}",
            port=5004,
            payload_type=96,
            pacing="narrow",
            packing="GPM",
            replicas=shares[0],
            nic_port=side.vfs[first],
            lcores=format_cpus(side.slots[slot].cpus[1:]),  # see Slot
            disable_migrate=True,
            test_time=test_time,
            source_ip=tx_ip,
            destination_ip=rx_ip,
            **extra,
        )
        if not redundant:  # whole: the second port, unless the first took all
            for port, n in zip(more, shares[1:]):
                if n:
                    add_port(app.config, side.role, side.vfs[port], *pools[port], n)
        if per_group:
            multicast_groups(app.config, side.role, per_group)
        app.prepare_execution(build=side.mtl_path, host=side.host)
        return f"{app.command} {opts['args'][label]}".strip(), app.config

    return app_cmd


def _ports(host, mtl_path: str, nics: str) -> tuple[list[str], list[str]]:
    """The PFs and the VFs of *host* in port order: those of NIC 0, then those of NIC 1
    when *nics* uses both, whose VFs are made here as nic_port_list makes NIC 0's."""
    vfs = [(getattr(host, a, None) or [None])[0] for a in ("vfs", "vfs_r")]
    if None in vfs:
        pytest.fail(f"{host.name} needs a VF on each of two PFs")
    ports = host.network_interfaces[: 2 if nics == "single" else 4]
    pfs = [port.pci_address.lspci for port in ports]
    if nics == "single":
        return pfs, vfs
    if not Layout.two_cards(pfs):
        pytest.fail(
            f"{host.name}: --perf_compare_nics {nics} takes two ports of each of two "
            f"NICs, the topology has {', '.join(pfs)}"
        )
    nicctl = Nicctl(mtl_path, host)
    for pf in pfs[2:]:  # create_vfs() keeps the VFs a PF has
        vfs.append(nicctl.create_vfs(pf, num_of_vfs=1)[0])
        ensure_pf_up(host, pf)
    return pfs, vfs


def _slots(host, vfs: list[str], nics: str) -> list[Slot]:
    """Layout.slots()'s two slots of NIC 0's node, or with both NICs one slot of each
    NIC's node, so its cores are a build's alone."""
    if nics == "single":
        return Layout.slots(host, vfs[0])
    (nic0,), (nic1,) = (Layout.slots(host, vf, 1) for vf in (vfs[0], vfs[2]))
    if nic0.node == nic1.node:
        pytest.fail(f"{host.name}: both NICs are on NUMA node {nic0.node}")
    return Layout.nic_slots(nics, nic0, nic1)


def _platform(out_dir, host) -> dict:
    """The platform_config.json the session collected for *host*, {} without one."""
    try:
        with open(os.path.join(out_dir, f"{host.name}_platform_config.json")) as f:
            return json.load(f)
    except (OSError, ValueError):
        return {}


class PerfCompare:
    """Build A and build B at once, each a TX and an RX instance, and how B differs.

    The case takes the three steps a test takes with an Application:
    create_command() fixes the workload and how each instance's RxTxApp command is
    made, execute_test() prepares both hosts and runs the rounds and the compliance
    passes, writing the report after each, and validate_results() fails the case on a
    problem of any of them. cleanup() stops the units and removes the CAT groups that
    the run leaves on both hosts.

    It is no Application, which is one process that its execute_test() starts and
    waits for: a round starts four, each in a systemd unit of its slot, and each launch
    makes its command and config anew through RxTxApp, as each round puts the other
    build in a slot.
    """

    def __init__(self, config, test_config: dict, hosts: dict, mtl_paths: dict):
        """*hosts* and *mtl_paths* by role, "rx" the SUT and "tx" the companion."""
        self.config = config
        self.opts = Options.of(config)
        self.test_config = test_config
        self.hosts = hosts
        self.mtl_paths = mtl_paths
        self.out_dir = os.path.join(
            os.environ.get("MTL_LOG_FOLDER", LOG_FOLDER), "latest"
        )
        self.sides, self.rounds, self.pfs, self.passes = [], [], {}, []
        self.hostnames = {}

    def create_command(self, media_file, fps: int, test_time: int) -> None:
        """Fix the workload of *media_file*'s clip at *fps*: how each instance's command
        is made for the rounds and for the compliance passes, and what the report says
        of them."""
        opts = self.opts
        media_config, media_path = media_file
        codec = CODECS[opts["codec"]]
        if not media_config:
            pytest.fail(
                f"--perf_compare_codec {opts['codec']} runs 1080p: no other resolution "
                "has a planar clip short enough for each TX session's hugepages"
            )
        video = f"{media_config['height']}p{fps}"
        ebu = EbuServer.of(self.test_config.get("ebu_server"))
        if opts["compliance"]:
            if not (ebu and ebu.user and ebu.password):
                pytest.fail("--perf_compare_compliance needs ebu_server in test_config")
            if media_config["height"] >= UNPARSABLE_HEIGHT:
                pytest.fail(
                    "EBU LIST cannot judge 8K: --perf_compare_compliance refuses it"
                )
        sessions = opts["sessions"]
        # a TX queue a port of each session: redundant sessions take two
        queues = sessions * (2 if opts["nics"] == "redundant" else 1)
        bps = Load.codestream_bps if codec else Load.stream_bps
        rate = bps(media_config["width"], media_config["height"], FPS[fps])
        # the sessions on each port of a slot: whole fills the first before the second,
        # or with st22p gives each half, as filling would leave the second idle;
        # redundant sends each on both
        if opts["nics"] == "whole" and codec:
            shares = [-(-sessions // 2), sessions // 2]
        elif opts["nics"] == "whole":
            shares = Load.port_sessions(sessions, 2, rate)
        else:
            shares = [sessions] * (2 if opts["nics"] == "redundant" else 1)
        traced_s = test_time // 2
        # the traced, the timed and the sessions window each take a dump period more at
        # both ends, and the last a period for the dump that closes it
        windows_s = test_time + 3 * (traced_s + 2 * DUMP_PERIOD_S) + DUMP_PERIOD_S
        app_time = Round.steady_timeout(queues) + WARMUP_S + windows_s + 100
        app_cmd = _app_cmd(opts, media_config, media_path, fps, app_time, shares)
        # the compliance pass: a group of streams a capture, as many as a capture takes
        packets = Load.codestream_packets if codec else frame_packets
        pps = packets(media_config["width"], media_config["height"]) * FPS[fps]
        per_group = max(1, int(CAPTURE_PPS // pps))
        groups = sum(-(-n // per_group) for n in shares)  # redundant: a leg each share
        # LIST judges the captures after the instances stopped
        comply_time = (
            PHC_WAIT_S
            + Round.steady_timeout(queues)
            + WARMUP_S
            + CAPTURE_WALL_S * groups
            + 100
        )
        comply_cmd = _app_cmd(
            opts, media_config, media_path, fps, comply_time, shares, per_group
        )
        # a build's sessions and their ports
        spread = (
            f", {shares[0]} on its first port and {shares[1]} on its second"
            if opts["nics"] == "whole"
            else ""
        )
        # every input of the run, as perf-compare.yml names it, under the builds
        get = self.config.getoption
        inputs = [
            ("ref_a", opts["labels"]["A"]),
            ("ref_b", opts["labels"]["B"]),
            ("args_a", opts["args"]["A"] or "-"),
            ("args_b", opts["args"]["B"] or "-"),
            ("video", video),
            ("pixel_format", opts["pixel_format"]),
            ("codec", opts["codec"]),
            ("sessions", f"{sessions} per build{spread}"),
            ("nics", f"{opts['nics']}: {NICS[opts['nics']]}"),
            ("dma", get("--perf_compare_dma")),
            *(
                (f"single_core_{r}", "yes" if r in opts["single_core"] else "no")
                for r in ROLES
            ),
            ("test_time", test_time),
            ("rounds", opts["rounds"]),
            ("compliance", "yes" if opts["compliance"] else "no"),
        ]
        details = [
            ("pytest", shlex.join(["pytest", *self.config.invocation_params.args])),
            (
                "Workload",
                f"{sessions} {'st22p' if codec else 'st20p'} sessions per build{spread}"
                + (", ST 2022-7 on two ports" if opts["nics"] == "redundant" else "")
                + ", RxTxApp, unicast",
            ),
            (
                "Video",
                (
                    f"{video}: {media_config['width']}x{media_config['height']} {codec} "
                    f"by each build's SVT-JPEG-XS plugin, of the "
                    f"{media_config['file_format']} clip, 3 bits a pixel as RxTxApp "
                    "codes it, its threads Codec in CPU by stage, with no realtime "
                    "policy; RFC 9134 codestream packets, which MTL paces in software "
                    "(TSC)"
                    if codec
                    else f"{video}: {media_config['width']}x{media_config['height']} "
                    f"{media_config['format']}, GPM, narrow pacing"
                    + (
                        f"; the applications' frames "
                        f"{PIXEL_FORMATS[opts['pixel_format']]}, which MTL converts "
                        "from on TX and to on RX"
                        if PIXEL_FORMATS[opts["pixel_format"]]
                        else ""
                    )
                ),
            ),
            *([("NICs", NICS[opts["nics"]])] if opts["nics"] != "single" else []),
            (
                "CPUs",
                "a slot's, as many as its node allows (Placement): MTL's schedulers poll "
                "one each of its --lcores, all but its first CPU; the application "
                "threads, which convert and copy the frames, and MTL's other threads "
                "share the first and the lcores the schedulers leave (CPU by stage)",
            ),
            (
                "Rounds",
                f"{opts['rounds']}, in blocks of four, ABBA or BAAB at random: each "
                "build in each slot in half of a block",
            ),
            ("Warm-up", f"{WARMUP_S} s after every session is steady"),
            ("Untraced window", f"{test_time} s: the primary rows"),
            (
                "Traced window",
                f"{traced_s} s: the tasklet and work rows, 1 loop in 64 timed",
            ),
            ("Timed window", f"{traced_s} s: the tasklet call times, every call timed"),
            (
                "Sessions window",
                f"{traced_s} s: the video session call times, every session timed",
            ),
            *(
                [
                    (
                        "Compliance",
                        f"after the rounds, each build alone in slot 0, its sessions "
                        f"multicast, {per_group} to a group: EBU LIST judges each, "
                        f"captured {CAPTURE_S} s a group on the companion's PF of slot "
                        "1",
                    )
                ]
                if opts["compliance"]
                else []
            ),
        ]
        self.fps, self.test_time, self.traced_s, self.video = (
            fps,
            test_time,
            traced_s,
            video,
        )
        self.ebu, self.queues, self.shares, self.rate = ebu, queues, shares, rate
        self.pps, self.app_cmd, self.comply_cmd = pps, app_cmd, comply_cmd
        self.inputs, self.details = inputs, details

    def _prepare(self, role: str, host) -> None:
        """Give *host* its side: its ports and slots, refused if a port's link cannot
        carry its sessions, with its CAT, perf and, on RX, its DSAs."""
        opts = self.opts
        self.pfs[role], vfs = _ports(host, self.mtl_paths[role], opts["nics"])
        speeds = Layout.speeds(host, self.pfs[role])
        slots = _slots(host, vfs, opts["nics"])
        # the ports with sessions: split uses 2 of 4, whole may leave one
        loads = {p: n for s in slots for p, n in zip(s.ports, self.shares) if n}
        for p, n in sorted(loads.items()):
            if slow := Layout.slow_port(self.pfs[role][p], speeds[p], n * self.rate):
                pytest.fail(
                    f"{host.name}: {n} x {self.video} on a port take "
                    f"{n * self.rate / 1e9:.1f} Gb/s, and {slow} "
                    "(--perf_compare_sessions counts a build's, which whole puts "
                    "on two ports, the first filled first, or with a codec half on "
                    "each)"
                )
        if opts["nics"] != "single" and slots[0].isolated != slots[1].isolated:
            pytest.fail(
                f"{host.name}: {opts['nics']} takes the cores of both NICs' nodes "
                "isolated alike, as each round puts a build in each slot"
            )
        self.sides.append(Side(host, role, self.mtl_paths[role], vfs, slots, []))
        self.sides[-1].rdt = Cat.setup(host, slots, opts["nics"] == "single")
        self.sides[-1].perf = Pmu.tool(host)
        if role == "rx" and opts["dma"]:  # MTL has no TX DMA
            self.sides[-1].dma = Layout.bind_dsas(host, slots)

    def execute_test(self) -> None:
        """Prepare both hosts, then run the rounds and, with compliance, a pass of each
        build; the report is written after each."""
        opts = self.opts
        for role in ("rx", "tx"):
            self._prepare(role, self.hosts[role])
        self.hostnames = {s.role: sh(s.host, "hostname").strip() for s in self.sides}
        orders = Round.orders(opts["rounds"])
        logger.info(f"Slot 0 of each round: {''.join(x for x, _ in orders)}")
        for n, order in enumerate(orders):
            launches, failed = [], False
            try:
                results, problems, notes = Round.run(
                    self.sides,
                    opts["trees"],
                    order,
                    self.app_cmd,
                    os.path.join(self.out_dir, "perf_compare", f"round{n + 1}"),
                    opts["sessions"],
                    FPS[self.fps],
                    self.test_time,
                    self.traced_s,
                    launches,
                    Scoring.build_names(opts["labels"]),
                    opts["single_core"],
                    self.queues,
                )
            except Exception as e:  # keep the rounds so far for the report
                logger.exception(f"Round {n + 1} {order} failed")
                # the first line: the rest is the log's, not the table's
                problems = [f"failed: {(str(e) or repr(e)).splitlines()[0]}"]
                results, notes = {"A": {}, "B": {}}, []
                failed = True
            else:
                logger.info(f"Round {n + 1} {order}: {problems or 'valid'} {notes}")
            self.rounds.append(
                {
                    "order": order,
                    "metrics": results,
                    "problems": problems,
                    "notes": notes,
                    "launches": launches,
                }
            )
            # after each round: a job that times out keeps what it measured
            self._write_report()
            if failed:
                break
        for label in "AB" if opts["compliance"] and not failed else ():
            try:
                verdicts, problems, notes = CompliancePass.run(
                    self.sides,
                    opts["trees"],
                    label,
                    self.comply_cmd,
                    os.path.join(self.out_dir, "perf_compare", f"compliance_{label}"),
                    opts["sessions"],
                    FPS[self.fps],
                    self.pps,
                    self.ebu,
                    self.queues,
                )
            except Exception as e:  # the passes so far stay in the report
                logger.exception(f"The compliance pass of {label} failed")
                verdicts, notes = {}, []
                problems = [f"failed: {(str(e) or repr(e)).splitlines()[0]}"]
            if not problems and all("why" in v for v in verdicts.values()):
                whys = dict.fromkeys(v["why"] for v in verdicts.values())
                problems = ["LIST judged no stream", *whys]
            self.passes.append(
                {
                    "label": label,
                    "verdicts": verdicts,
                    "problems": problems,
                    "notes": notes,
                }
            )
            self._write_report()

    def validate_results(self) -> None:
        """Fail the case on a problem of any round or compliance pass."""
        problems = [p for r in self.rounds for p in r["problems"]]
        names = Scoring.build_names(self.opts["labels"])
        problems += [
            f"compliance of {names[p['label']]}: {q}"
            for p in self.passes
            for q in p["problems"]
        ]
        if problems:
            pytest.fail("; ".join(problems))

    def cleanup(self) -> None:
        """Stop the units and remove the CAT groups of each host that has a side."""
        for s in self.sides:
            try:  # each host on its own, so one that does not answer keeps the other's
                Units.stop_all(s.host)
                Cat.teardown(s.host)
            except Exception:
                logger.exception(f"{s.host.name}: the teardown failed")

    def _write_report(self) -> None:
        opts = self.opts
        slots = [
            {
                "host": self.hostnames[s.role],
                "role": s.role,
                "slot": slot.idx,
                "cpus": format_cpus(slot.cpus),
                "isolated": slot.isolated,
                # else RDT only monitors
                "cat": bool(s.rdt) and opts["nics"] == "single",
                "perf": bool(s.perf),
                **({"dsa": s.dma[slot.idx]} if s.dma else {}),
                **(
                    {"pfs": ", ".join(self.pfs[s.role][p] for p in slot.ports)}
                    if opts["nics"] != "single"
                    else {}
                ),
            }
            for s in self.sides
            for slot in s.slots
        ]
        platforms = [
            (
                f"{self.hostnames[s.role]} ({s.role.upper()})",
                _platform(self.out_dir, s.host),
            )
            for s in self.sides
        ]
        single, one_nic = opts["single_core"], opts["nics"] == "single"
        labels, args = opts["labels"], opts["args"]
        rounds, passes, inputs = self.rounds, self.passes, self.inputs
        report = Report.html(
            labels,
            args,
            self.details,
            slots,
            rounds,
            platforms,
            single,
            inputs,
            passes,
            one_nic,
        )
        summary = Report.summary(
            labels, args, slots, rounds, single, inputs, passes, one_nic
        )
        os.makedirs(self.out_dir, exist_ok=True)
        for name, page in (("perf_compare", report), ("perf_compare_summary", summary)):
            with open(os.path.join(self.out_dir, f"{name}.html"), "w") as f:
                f.write(page)
