# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation

"""Tests of the ST 2110-41 wire check on synthetic captures.

Each fault test changes one packet of a clean stream, and expects only the
error of that fault.  Each control is a clean case at the limit of a check.
"""

import json
import logging
import socket
import struct
import subprocess  # nosec B404 # runs the checker CLI via an argv list, no shell
from fractions import Fraction
from pathlib import Path
from types import SimpleNamespace

import pytest
from mtl_engine import st2110_41_pcap as fmd
from mtl_engine.pcap_compliance import CaptureIntent, ComplianceSession
from mtl_engine.st2110_41_pcap import StreamKey, check_st2110_41

NS = 1_000_000_000
T0 = 1_766_000_000 * NS  # a TAI time; a multiple of TDRAIN
FRAME_NS = 1001 * NS // 60000  # 59.94 frames/s
TDRAIN_NS = 1_250_000  # 1 / 800 s: TDRAIN of each stream under 727 packets/s
FRAMES = 602  # 10.03 s, as Rnominal should be the average of 10 s or more
SRC, DST, DST_PORT = "192.168.17.10", "239.1.1.1", 30000
KEY = f"{DST}:{DST_PORT}"
ITEMS = FRAMES - FRAMES // 10  # the items of the clean stream


def item(dit: int = 0x000100, length: int = 2, k: int = 0, words=None) -> bytes:
    """A Data Item Package; *words* replaces its contents."""
    header = struct.pack("!I", dit << 10 | k << 9 | length)
    return header + (bytes(4 * length) if words is None else words)


TWO_ITEMS = item() + item(0x2000A1, 1, k=1)
ARP = bytes.fromhex("ffffffffffff 020000000001 0806") + bytes(46)  # not IP


def rtp(
    seq: int,
    ts: int,
    body: bytes = b"",
    pt: int = 100,
    marker: int = 0,
    csrc=(),
    ext=None,
    pad: int = 0,
    pad_count=None,
) -> bytes:
    """An RTP packet; *ext* is (profile, data) and *pad* the padding octets."""
    b0 = 0x80 | (0x20 if pad else 0) | (0x10 if ext else 0) | len(csrc)
    p = struct.pack("!BBHII", b0, marker << 7 | pt, seq & 0xFFFF, ts & 0xFFFFFFFF, 0x41)
    p += b"".join(struct.pack("!I", c) for c in csrc)
    if ext:
        p += struct.pack("!HH", ext[0], len(ext[1]) // 4) + ext[1]
    p += body
    if pad:
        p += bytes(pad - 1) + bytes([pad if pad_count is None else pad_count])
    return p


def eth(payload: bytes, src=SRC, dst=DST, dport=DST_PORT, vlan=None, flags=0) -> bytes:
    """An Ethernet frame with IPv4 and UDP, padded to 60 bytes as on the wire."""
    udp = struct.pack("!HHHH", 20000, dport, 8 + len(payload), 0) + payload
    ip = struct.pack(
        "!BBHHHBBH4s4s",
        0x45,
        0,
        20 + len(udp),
        0,
        flags,
        64,
        17,
        0,
        socket.inet_aton(src),
        socket.inet_aton(dst),
    )
    tag = struct.pack("!HH", 0x8100, vlan) if vlan is not None else b""
    frame = bytes.fromhex("01005e010101 020000000001") + tag + b"\x08\x00" + ip + udp
    return frame + bytes(max(0, 60 - len(frame)))


def plain_body(n: int) -> bytes:
    return b"" if n % 10 == 9 else item()  # each 10th packet holds no item


def stream(
    frames=FRAMES,
    per_frame=1,
    spacing_ns=200_000,
    offset_ns=1000,
    t0=T0,
    at=None,
    drop=(),
):
    """(time, RTP packet) of a 59.94 frames/s FMD stream.

    A burst of *per_frame* packets, *spacing_ns* apart, starts *offset_ns*
    after a drain instant of the TAI time scale.  With the default 1 us, no
    drain falls in a burst of 1 ms.  *at* maps a packet number to the rtp()
    arguments that change it, and *drop* removes packets.
    """
    pkts = []
    for f in range(frames):
        start = t0 + f * FRAME_NS
        if per_frame > 1:
            start = start // TDRAIN_NS * TDRAIN_NS + offset_ns
        ts = f * 90000 * 1001 // 60000
        for j in range(per_frame):
            n = f * per_frame + j
            kw = {"body": plain_body(n), **(at or {}).get(n, {})}
            if n not in drop:
                pkts.append((start + j * spacing_ns, rtp(n, ts, **kw)))
    return pkts


def write_pcap(path, frames, ns=True, linktype=1) -> None:
    with open(path, "wb") as f:
        magic = 0xA1B23C4D if ns else 0xA1B2C3D4
        f.write(struct.pack("<IHHiIII", magic, 2, 4, 0, 0, 65535, linktype))
        for t, data in frames:
            sec, frac = divmod(t, NS)
            frac = frac if ns else frac // 1000
            f.write(struct.pack("<IIII", sec, frac, len(data), len(data)) + data)


def _block(btype: int, body: bytes) -> bytes:
    body += bytes(-len(body) % 4)
    return (
        struct.pack("<II", btype, len(body) + 12)
        + body
        + struct.pack("<I", len(body) + 12)
    )


def write_pcapng(path, frames, tsresol=None, linktype=1) -> None:
    """A pcapng file; *tsresol* None leaves out if_tsresol (microseconds)."""
    opts = b""
    if tsresol is not None:
        opts = struct.pack("<HHB3xHH", 9, 1, tsresol, 0, 0)
    unit = 10 ** (9 - (6 if tsresol is None else tsresol))
    with open(path, "wb") as f:
        f.write(_block(0x0A0D0D0A, struct.pack("<IHHq", 0x1A2B3C4D, 1, 0, -1)))
        f.write(_block(1, struct.pack("<HHI", linktype, 0, 65535) + opts))
        for t, data in frames:
            ticks = t // unit
            epb = struct.pack(
                "<IIIII", 0, ticks >> 32, ticks & 0xFFFFFFFF, len(data), len(data)
            )
            f.write(_block(6, epb + data))


def capture(tmp_path, pkts, fmt="pcap-ns", **eth_kw):
    path = tmp_path / f"fmd.{fmt.split('-')[0]}"
    frames = [(t, eth(p, **eth_kw)) for t, p in pkts]
    if fmt.startswith("pcapng"):
        write_pcapng(path, frames, tsresol=9 if fmt == "pcapng-ns" else None)
    else:
        write_pcap(path, frames, ns=fmt == "pcap-ns")
    return path


def check(tmp_path, pkts, fmt="pcap-ns", **kw) -> fmd.StreamResult:
    results = check_st2110_41(capture(tmp_path, pkts, fmt), [KEY], **kw)
    assert list(results) == [StreamKey(DST, DST_PORT)]
    return results[StreamKey(DST, DST_PORT)]


def checks(result) -> list[str]:
    """The check name (K1 to K7, RTP, capture) of each error."""
    return [e.split(" ", 1)[0].rstrip(":") for e in result.errors]


@pytest.mark.parametrize("fmt", ["pcap-ns", "pcap-us", "pcapng-ns", "pcapng-us"])
def test_clean_stream_passes(tmp_path, fmt):
    r = check(tmp_path, stream(), fmt)

    assert r.ok, r.report()
    assert r.warnings == []
    assert r.packets == FRAMES
    assert r.items == ITEMS
    assert (r.item_len_min, r.item_len_max) == (2, 2)
    assert r.dit_counts == {0x100: r.items}
    assert r.k_counts == {0: r.items}
    assert r.payload_types == {100: FRAMES}
    assert (r.seq_gaps, r.seq_lost, r.marker_packets) == (0, 0, 0)
    assert abs(r.max_gap_ns - FRAME_NS) < 1000  # a us capture keeps us
    assert (r.head_gap_ns, r.tail_gap_ns) == (0, 0)
    assert r.udp_size_max == 8 + 12 + 12
    assert r.rnominal == pytest.approx(59.94, rel=1e-4)
    assert (r.cmax, r.cinst_max, r.cinst_violations) == (4, 1, 0)
    assert r.tdrain_ns == TDRAIN_NS
    assert r.sources == [SRC]


@pytest.mark.parametrize("fmt", ["pcap-ns", "pcapng-ns"])
def test_ns_time_stamps_keep_each_ns(tmp_path, fmt):
    r = check(tmp_path, stream(t0=T0 + 123), fmt)

    assert r.first_ns == T0 + 123
    assert r.last_ns == T0 + 123 + (FRAMES - 1) * FRAME_NS


@pytest.mark.parametrize("gap_ms, ok", [(600, False), (500, True)])
def test_keepalive_gap(tmp_path, gap_ms, ok):
    pkts = stream()
    shift = gap_ms * 1_000_000 - FRAME_NS
    pkts = pkts[:300] + [(t + shift, p) for t, p in pkts[300:]]

    r = check(tmp_path, pkts)

    assert r.max_gap_ns == gap_ms * 1_000_000
    assert checks(r) == ([] if ok else ["K1"]), r.report()
    if not ok:
        assert "600.000 ms" in r.errors[0] and "frame 301" in r.errors[0]


@pytest.mark.parametrize("tail_ms, ok", [(600, False), (500, True)])
def test_keepalive_counts_the_end_of_the_capture(tmp_path, tail_ms, ok):
    # Other packets (not IP) come 700 ms before the stream and after its end.
    # The gap at the start is information only: the sender can send before.
    pkts = [(t, eth(p)) for t, p in stream()]
    last = pkts[-1][0]
    other = [(last + ms * 1_000_000, ARP) for ms in range(100, tail_ms + 1, 100)]
    path = tmp_path / "tail.pcap"
    write_pcap(path, [(T0 - 700_000_000, ARP)] + pkts + other)

    r = check_st2110_41(path, [KEY])[StreamKey(DST, DST_PORT)]

    assert (r.head_gap_ns, r.tail_gap_ns) == (700_000_000, tail_ms * 1_000_000)
    assert r.max_gap_ns == FRAME_NS
    assert checks(r) == ([] if ok else ["K1"]), r.report()
    if not ok:
        assert "600.000 ms" in r.errors[0]


@pytest.mark.parametrize("tail_ms, ok", [(600, False), (500, True)])
def test_keepalive_counts_to_the_stop_of_the_capture(tmp_path, tail_ms, ok):
    # The capture holds this stream only, as its filter is the destination:
    # the stop time of the capture, not its last packet, ends the tail gap.
    pkts = stream()
    end = pkts[-1][0] + tail_ms * 1_000_000
    path = capture(tmp_path, pkts)

    r = check_st2110_41(path, [KEY], capture_end_ns=end)[StreamKey(DST, DST_PORT)]

    assert r.tail_gap_ns == tail_ms * 1_000_000
    assert checks(r) == ([] if ok else ["K1"]), r.report()
    # Without the stop time the tail gap is 0, and K1 cannot see the stop.
    assert check(tmp_path, pkts).tail_gap_ns == 0
    out = fmd.main([str(path), "--dst", KEY, "--capture-end-ns", str(end)])
    assert out == (0 if ok else 1)


@pytest.mark.parametrize(
    "change, error, expect",
    [
        pytest.param({"marker": 1}, "K2", {"marker_packets": 1}, id="marker-1"),
        pytest.param({"pt": 95}, "K3", {}, id="pt-95"),
        pytest.param({"pt": 96}, None, {}, id="pt-96"),
        pytest.param({"pt": 127}, None, {}, id="pt-127"),
        pytest.param(
            {"body": item(length=358), "pad": 5},
            "K4",
            {"udp_size_max": 1461},  # with the 8-octet UDP header
            id="udp-1461",
        ),
        pytest.param(
            {"body": item(length=358), "pad": 4},
            None,
            {"udp_size_max": 1460},
            id="udp-1460",
        ),
        pytest.param({"body": item(length=0, words=b"")}, "K5", {}, id="length-0"),
        pytest.param(
            {"body": item(length=3, words=bytes(8))}, "K5", {}, id="partial-item"
        ),
        pytest.param({"body": item() + b"\0\0"}, "K5", {}, id="trailing-bytes"),
        pytest.param(
            {"body": TWO_ITEMS},
            None,
            {
                "items": ITEMS + 1,
                "dit_counts": {0x100: ITEMS, 0x2000A1: 1},
                "k_counts": {0: ITEMS, 1: 1},
                "item_len_min": 1,
            },
            id="two-items",
        ),
        pytest.param({"csrc": (7, 8)}, None, {}, id="csrc"),
        pytest.param(
            {"ext": (0xBEDE, b"\x11\xab\xcd\x00")}, None, {}, id="rfc8285-one-byte"
        ),
        pytest.param(
            {"ext": (0x1000, b"\x01\x02\xab\xcd")}, None, {}, id="rfc8285-two-byte"
        ),
        pytest.param({"ext": (0x1234, bytes(4))}, "RTP", {}, id="not-rfc8285"),
        pytest.param(
            {"csrc": (7,), "ext": (0xBEDE, bytes(4)), "pad": 4}, None, {}, id="padding"
        ),
        pytest.param({"pad": 4, "pad_count": 40}, "RTP", {}, id="padding-too-long"),
    ],
)
def test_one_packet_changed(tmp_path, change, error, expect):
    r = check(tmp_path, stream(at={5: change}))

    assert checks(r) == ([error] if error else []), r.report()
    assert r.warnings == []
    if error:
        assert "the first at frame 6" in r.errors[0]
    else:  # no header or padding read as an item
        assert set(r.dit_counts) <= {0x100, 0x2000A1}, r.dit_counts
    for name, value in expect.items():
        assert getattr(r, name) == value, name


@pytest.mark.parametrize(
    "dit, reserved",
    [(0x300000, True), (0x3FEFFF, True), (0x2FFFFF, False), (0x3FF000, False)],
)
def test_reserved_data_item_type_is_an_error(tmp_path, dit, reserved):
    r = check(tmp_path, stream(at={5: {"body": item(dit)}}))

    assert checks(r) == (["K6"] if reserved else []), r.report()
    assert r.warnings == []
    if reserved:
        assert f"0x{dit:06X} x1" in r.errors[0]


@pytest.mark.parametrize("timescale", ["tai", "first"])
def test_burst_of_5_in_1_ms_breaks_cmax(tmp_path, timescale):
    r = check(tmp_path, stream(per_frame=5), timescale=timescale)

    assert checks(r) == ["K7"], r.report()
    assert (r.cmax, r.cinst_max) == (4, 5)
    assert r.tdrain_ns == TDRAIN_NS
    assert r.cinst_first_violation_ns == T0 + 1000 + 4 * 200_000
    assert "frame 5" in r.errors[0]


@pytest.mark.parametrize("timescale, cinst", [("tai", 4), ("first", 5)])
def test_drain_instants_follow_the_timescale(tmp_path, timescale, cinst):
    # Each burst starts 1 ms after a TAI drain instant, so a drain falls in it.
    # "first" puts a drain at the start of each burst.
    r = check(tmp_path, stream(per_frame=5, offset_ns=1_000_000), timescale=timescale)

    assert r.cinst_max == cinst
    assert checks(r) == ([] if cinst == 4 else ["K7"]), r.report()


def test_utc_timescale_is_refused(tmp_path):
    with pytest.raises(ValueError, match="timescale"):
        check_st2110_41(capture(tmp_path, stream(frames=2)), [KEY], timescale="utc")


def test_burst_of_4_passes(tmp_path):
    r = check(tmp_path, stream(per_frame=4))

    assert r.ok, r.report()
    assert (r.cmax, r.cinst_max) == (4, 4)


def test_network_model_values():
    assert fmd.network_model(Fraction(300)) == (800, 4)
    assert fmd.network_model(Fraction(1000)) == (1100, 4)
    assert fmd.network_model(Fraction(5 * 43200 - 1)) == (
        Fraction(11 * (5 * 43200 - 1), 10),
        4,
    )
    assert fmd.network_model(Fraction(5 * 43200)) == (237600, 5)


def test_leaky_bucket_drains_before_an_arrival_at_the_same_instant():
    rate = Fraction(800)

    assert fmd.leaky_bucket([0, 0, 0], 0, rate, 4) == (3, None, 0)
    # one drain instant between the packets 2 and 3 lowers the peak by one
    times = [1000 * i for i in range(5)]
    assert fmd.leaky_bucket(times, 0, rate, 4) == (5, 4, 1)
    assert fmd.leaky_bucket(times, 1500 - TDRAIN_NS, rate, 4) == (4, None, 0)


def test_short_capture_is_a_warning(tmp_path):
    r = check(tmp_path, stream(frames=120))

    assert r.ok, r.report()
    assert len(r.warnings) == 1 and "at least 10 s" in r.warnings[0]


def test_a_result_with_warnings_logs_a_warning(tmp_path, caplog):
    caplog.set_level(logging.INFO, logger=fmd.__name__)

    check(tmp_path, stream(frames=120))  # it passes, with a warning: 2 s
    check(tmp_path, stream())

    levels = [rec.levelno for rec in caplog.records if rec.name == fmd.__name__]
    assert levels == [logging.WARNING, logging.INFO]


def test_sequence_gap_is_a_warning(tmp_path):
    r = check(tmp_path, stream(drop={300, 301}))

    assert r.ok, r.report()
    assert (r.seq_gaps, r.seq_lost) == (1, 2)
    assert len(r.warnings) == 1 and "2 lost" in r.warnings[0]


def test_selection_by_destination_and_source(tmp_path):
    fmd_frames = [(t, eth(p, vlan=100)) for t, p in stream()]
    video = [
        (t + 5000, eth(rtp(i, 0, bytes(1200), marker=1), dst="239.1.1.2"))
        for i, (t, _) in enumerate(stream())
    ]
    ptp = [(T0 + 7, eth(bytes(44), dport=319))]
    path = tmp_path / "mix.pcap"
    write_pcap(path, sorted(fmd_frames + video + ptp))

    picked = check_st2110_41(path, [KEY, StreamKey("239.1.1.9", 30000)])
    found = check_st2110_41(path)

    assert picked[StreamKey(DST, DST_PORT)].ok
    assert picked[StreamKey("239.1.1.9", 30000)].errors == [
        "the capture holds no packet of the stream"
    ]
    assert list(found) == [
        StreamKey(DST, DST_PORT, SRC),
        StreamKey("239.1.1.2", DST_PORT, SRC),
    ]
    assert found[StreamKey(DST, DST_PORT, SRC)].ok
    assert "K2" in checks(found[StreamKey("239.1.1.2", DST_PORT, SRC)])
    assert (
        check_st2110_41(path, [StreamKey(DST, DST_PORT, "10.0.0.1")])[
            StreamKey(DST, DST_PORT, "10.0.0.1")
        ].packets
        == 0
    )


def test_two_sources_on_one_destination_need_the_source(tmp_path):
    frames = [(t, eth(p)) for t, p in stream()] + [
        (t + 9, eth(p, src="192.168.17.11")) for t, p in stream()
    ]
    path = tmp_path / "two.pcap"
    write_pcap(path, sorted(frames))

    r = check_st2110_41(path, [KEY])[StreamKey(DST, DST_PORT)]

    assert "2 sources send to" in r.errors[0]
    assert (
        check_st2110_41(path, [StreamKey(DST, DST_PORT, SRC)])[
            StreamKey(DST, DST_PORT, SRC)
        ].packets
        == FRAMES
    )


def test_ip_fragment_is_a_k4_error(tmp_path):
    frames = [
        (t, eth(p, flags=0x2000 if i == 5 else 0)) for i, (t, p) in enumerate(stream())
    ]
    path = tmp_path / "frag.pcap"
    write_pcap(path, frames)

    r = check_st2110_41(path, [KEY])[StreamKey(DST, DST_PORT)]

    assert checks(r) == ["K4"] and "IP fragmentation of 1 packet" in r.errors[0]
    assert (r.warnings, r.seq_gaps) == ([], 0)  # its RTP header gives the sequence


@pytest.mark.parametrize("length", [50, 56], ids=["no-rtp-header", "rtp-header"])
def test_cut_packet_is_not_checked(tmp_path, length):
    frames = [(t, eth(p)) for t, p in stream()]
    frames[5] = (frames[5][0], frames[5][1][:length])
    path = tmp_path / "cut.pcap"
    write_pcap(path, frames)

    r = check_st2110_41(path, [KEY])[StreamKey(DST, DST_PORT)]

    assert checks(r) == ["capture"]
    assert (r.warnings, r.seq_gaps) == ([], 0)


@pytest.mark.parametrize("fmt", ["pcap", "pcapng"])
def test_capture_that_is_not_ethernet_is_refused(tmp_path, fmt):
    path = tmp_path / "sll2.cap"
    (write_pcap if fmt == "pcap" else write_pcapng)(path, [], linktype=276)

    with pytest.raises(ValueError, match="link type 276"):
        check_st2110_41(path, [KEY])


def test_command_line(tmp_path, capsys):
    good = capture(tmp_path, stream())
    bad = tmp_path / "bad.pcap"
    write_pcap(bad, [(t, eth(p)) for t, p in stream(at={5: {"marker": 1}})])

    assert fmd.main([str(good), "--dst", KEY, "--json"]) == 0
    out = json.loads(capsys.readouterr().out)
    assert out[0]["ok"] is True and out[0]["stream"] == KEY
    assert out[0]["dit_counts"] == {"0x000100": ITEMS}
    assert fmd.main([str(bad), "--dst", KEY, "--src", SRC]) == 1
    assert "error: K2" in capsys.readouterr().out


def test_rtp_timestamps_give_each_change_of_each_stream(tmp_path):
    audio = 30002
    frames = [
        (T0 + i * NS // 1000, eth(rtp(i, 48 * i), dport=audio)) for i in range(40)
    ]
    frames += [(t, eth(p)) for t, p in stream(frames=3, per_frame=2)]
    frames.append((T0, ARP))
    path = tmp_path / "mixed.pcap"
    write_pcap(path, sorted(frames, key=lambda f: f[0]))

    found = fmd.rtp_timestamps(path, [KEY, f"{DST}:{audio}", f"{DST}:9"])

    # Two packets of each frame share one timestamp: one entry for each frame.
    assert [ts for _, ts in found[StreamKey(DST, DST_PORT)]] == [0, 1501, 3003]
    assert (
        found[StreamKey(DST, DST_PORT)][1][0]
        == T0 + FRAME_NS // TDRAIN_NS * TDRAIN_NS + 1000
    )
    assert [ts for _, ts in found[StreamKey(DST, audio)]] == [48 * i for i in range(40)]
    assert found[StreamKey(DST, 9)] == []


def test_command_line_rtp_timestamps(tmp_path, capsys):
    path = capture(tmp_path, stream(frames=2))

    assert fmd.main([str(path), "--dst", KEY, "--rtp-timestamps"]) == 0
    out = json.loads(capsys.readouterr().out)
    assert out == [{"stream": KEY, "timestamps": [[T0, 0], [T0 + FRAME_NS, 1501]]}]
    with pytest.raises(SystemExit):
        fmd.main([str(path), "--rtp-timestamps"])


class _LocalHost:
    """The capture host: runs each command here, as root runs it there."""

    def __init__(self):
        self.connection = self

    def execute_command(self, cmd, cwd=None, **_):
        cmd = cmd.removeprefix("sudo ")
        res = subprocess.run(cmd, shell=True, cwd=cwd, capture_output=True, text=True)
        return SimpleNamespace(
            return_code=res.returncode, stdout=res.stdout, stderr=res.stderr
        )


LAST = object()  # _session(): the capture stopped at its last packet


def _session(path, end_ns=LAST, packets_capture=None) -> ComplianceSession:
    """The session of a timed capture (packets_capture None) that stopped at
    *end_ns*, or of a capture of *packets_capture* packets."""
    if end_ns is LAST:
        end_ns = max(t for _, t, _ in fmd.read_capture(path))
    recorder = SimpleNamespace(
        host=_LocalHost(),
        pcap_file=str(path),
        stop=lambda: None,
        end_ns=end_ns,
        packets_capture=packets_capture,
    )
    tree = Path(__file__).resolve().parents[4]
    return ComplianceSession(recorder, ebu_server={}, mtl_path=tree, node_id="fmd")


FMD_INTENT = CaptureIntent(
    dst_ips=(DST,), capture_time=10, fast_metadata_streams=(KEY,)
)


def test_capture_of_fast_metadata_gets_the_wire_check_not_ebu_list(tmp_path):
    path = capture(tmp_path, stream())
    session = _session(path)

    # No ebu_server: EBU LIST does not parse ST 2110-41, so it is not asked.
    assert session.evaluate(FMD_INTENT, fail_on_error=False)
    result = session.fast_metadata_results[KEY]
    assert result["ok"] and result["items"] == ITEMS
    assert result["dit_counts"] == {"0x000100": ITEMS}
    # The capture stays for the RTP timestamps of the test, until close().
    assert session.rtp_timestamps([KEY])[KEY][:2] == [[T0, 0], [T0 + FRAME_NS, 1501]]
    session.close()
    assert not path.exists()


def test_capture_of_fast_metadata_fails_on_a_wire_check_error(tmp_path):
    session = _session(capture(tmp_path, stream(at={5: {"marker": 1}})))

    assert not session.evaluate(FMD_INTENT, fail_on_error=False)
    assert session.fast_metadata_results[KEY]["errors"][0].startswith("K2")


def test_capture_on_a_clock_that_is_not_tai_counts_from_the_first_packet(tmp_path):
    # As test_drain_instants_follow_the_timescale: CMAX holds on the TAI drain
    # instants, and not on drain instants from the first packet.
    path = capture(tmp_path, stream(per_frame=5, offset_ns=1_000_000))
    on_tai, not_on_tai = _session(path), _session(path)
    not_on_tai.capture_on_tai = False

    assert on_tai.evaluate(FMD_INTENT, fail_on_error=False)
    assert not not_on_tai.evaluate(FMD_INTENT, fail_on_error=False)


def test_wire_check_counts_the_tail_gap_to_the_stop_of_the_capture(tmp_path):
    pkts = stream()
    path = capture(tmp_path, pkts)
    late = _session(path, end_ns=pkts[-1][0] + 600_000_000)

    assert _session(path, end_ns=pkts[-1][0] + 400_000_000).evaluate(
        FMD_INTENT, fail_on_error=False
    )
    assert not late.evaluate(FMD_INTENT, fail_on_error=False)
    assert late.fast_metadata_results[KEY]["errors"][0].startswith("K1")


def test_recorder_reads_the_stop_time_on_the_capture_clock():
    from create_pcap_file.netsniff import NetsniffRecorder

    out = "phc_ctl[1847971.864]: clock time is 1797634209.414898975 or Fri Dec 18"
    recorder = object.__new__(NetsniffRecorder)
    recorder.interface = "eth0"
    recorder.host = SimpleNamespace(
        connection=SimpleNamespace(
            execute_command=lambda cmd, **_: SimpleNamespace(stdout=out, return_code=0)
        )
    )
    assert recorder._clock_ns() == 1797634209414898975
    recorder.host.connection.execute_command = lambda cmd, **_: SimpleNamespace(
        stdout="phc_ctl: no such device", return_code=255
    )
    assert recorder._clock_ns() is None


def test_timed_capture_with_no_stop_time_fails_k1(tmp_path):
    # The PHC read failed: K1 cannot see the tail of a one-stream capture.
    path = capture(tmp_path, stream())
    blind = _session(path, end_ns=None)

    assert not blind.evaluate(FMD_INTENT, fail_on_error=False)
    # A capture of a packet count stops at its last packet: no stop time needed.
    assert _session(path, end_ns=None, packets_capture=FRAMES).evaluate(
        FMD_INTENT, fail_on_error=False
    )


def test_recorder_stops_the_capture_when_the_clock_read_fails(monkeypatch):
    from create_pcap_file import netsniff
    from create_pcap_file.netsniff import NetsniffRecorder

    def fail(cmd, **_):
        raise RuntimeError("ssh lost")

    recorder = object.__new__(NetsniffRecorder)
    recorder.interface, recorder.packets_capture, recorder.capture_time = (
        "eth0",
        None,
        1,
    )
    recorder.host = SimpleNamespace(connection=SimpleNamespace(execute_command=fail))
    stopped = []
    monkeypatch.setattr(recorder, "start", lambda: True)
    monkeypatch.setattr(recorder, "stop", lambda: stopped.append(True))
    monkeypatch.setattr(netsniff, "sleep", lambda s: None)

    recorder.capture()

    assert stopped == [True] and recorder.end_ns is None


def _lip_sync_capture(tmp_path, audio_from_ns=0, drop_audio=()):
    """10 frames of fast metadata, ANC and video (56 ticks later), and 1 ms
    audio packets from *audio_from_ns* after the first frame, as one sender
    stamps them on one clock."""
    frames, ports = [], {"fmd": 41000, "anc": 41100, "video": 20000, "audio": 30000}
    for f in range(10):
        t = T0 + f * FRAME_NS
        ts = (T0 * 90000 // NS + f * 90000 * 1001 // 60000) % 2**32
        frames.append((t, eth(rtp(f, ts, item()), dport=ports["fmd"])))
        frames.append((t, eth(rtp(f, ts, item()), dport=ports["anc"])))
        frames.append((t + 600_000, eth(rtp(f, ts + 56), dport=ports["video"])))
    for n in range(-(-audio_from_ns // 1_000_000), 10 * FRAME_NS // 1_000_000):
        if n not in drop_audio:
            t = T0 + n * 1_000_000
            ts = (t * 48000 // NS) % 2**32
            frames.append((t, eth(rtp(n, ts), dport=ports["audio"])))
    path = tmp_path / "lip.pcap"
    write_pcap(path, sorted(frames, key=lambda f: f[0]))
    found = fmd.rtp_timestamps(path, [f"{DST}:{p}" for p in ports.values()])
    return [[list(e) for e in found[StreamKey(DST, p)]] for p in ports.values()]


def test_lip_sync_leaves_out_the_frames_before_the_audio_of_the_capture(tmp_path):
    # The capture starts 0.5 ms after the audio packet of the first instant.
    errors, offsets = fmd.lip_sync_errors(*_lip_sync_capture(tmp_path, 500_000))
    assert errors == [] and offsets == {56}


def test_lip_sync_needs_the_audio_of_each_instant(tmp_path):
    # The audio packet that holds the sample of frame 5 is lost.
    lost = 5 * FRAME_NS // 1_000_000
    errors, _ = fmd.lip_sync_errors(*_lip_sync_capture(tmp_path, drop_audio=(lost,)))
    assert len(errors) == 1 and "48 kHz" in errors[0]
