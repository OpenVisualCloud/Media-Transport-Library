# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation

"""A wire check of SMPTE ST 2110-41 fast metadata (FMD) streams in a capture.

EBU LIST does not check ST 2110-41, so this module is the oracle of the FMD
tests.  doc/tests/acceptance.md, section "ST 2110-41 wire check", gives the
rules and the model of each check:

- K1 ST 2110-41:2024 §5.1 (p5): a packet at least each 500 ms, to the end.
- K2 ST 2110-41:2024 §5.2 (p5): the marker bit is 0.
- K3 ST 2110-41:2024 §5.2 (p5): the payload type is 96-127.
- K4 ST 2110-10:2022 §6.3 (p9): a UDP size of 1460 octets or less, no fragment.
- K5 ST 2110-41:2024 §5.4 (p6-7): the payload is whole Data Item Packages.
- K6 ST 2110-41:2024 §8.5 (p9): no reserved Data Item Type.
- K7 ST 2110-41:2024 §7 (p8): CINST is never more than CMAX.
"""

from __future__ import annotations

import argparse
import ipaddress
import json
import logging
import os
import socket
import struct
import sys
from array import array
from dataclasses import dataclass, field
from fractions import Fraction
from typing import BinaryIO, Iterable, Iterator, Optional, Union

logger = logging.getLogger(__name__)

NS = 1_000_000_000
KEEPALIVE_NS = 500 * 1_000_000
PT_DYNAMIC = range(96, 128)
UDP_SIZE_LIMIT = 1460  # with the 8-octet UDP header
DIT_RESERVED = range(0x300000, 0x3FF000)
BETA = Fraction(11, 10)
DRAIN_RATE_MIN = 800  # packets/s: TDRAIN = 1 / MAX(800, Rnominal x beta)
CMAX_MIN = 4  # CMAX = MAX(4, INT(Rnominal / 43200))
CMAX_DIVISOR = 43200
RNOMINAL_MIN_NS = 10 * NS  # the average "should" be taken over 10 s or more
TIMESCALES = ("tai", "first")
PTP_PORTS = (319, 320)
LINKTYPE_ETHERNET = 1

_K1 = "K1 ST 2110-41:2024 §5.1 (p5)"
_K2 = "K2 ST 2110-41:2024 §5.2 (p5)"
_K3 = "K3 ST 2110-41:2024 §5.2 (p5)"
_K4 = "K4 ST 2110-10:2022 §6.3 (p9)"
_K5 = "K5 ST 2110-41:2024 §5.4 (p6-7)"
_K6 = "K6 ST 2110-41:2024 §8.5 (p9), §2 (p4)"
_K7 = "K7 ST 2110-41:2024 §7 (p8)"
_RTP = "RTP ST 2110-41:2024 §5.2 (p5-6)"

# Each fault that a packet can have: its clause and its text, with {n} the
# count of packets (or gaps) and {frame} the number of the first in the capture.
_FAULTS = {
    "gap": (_K1, "{n} over 500 ms between two packets, the first before frame {frame}"),
    "marker": (_K2, "marker bit 1 in {n}, the first at frame {frame}"),
    "pt": (_K3, "a payload type that is not 96-127 in {n}, the first at frame {frame}"),
    "udp_size": (_K4, "a UDP size over 1460 octets in {n}, the first at frame {frame}"),
    "fragment": (_K4, "IP fragmentation of {n}, the first at frame {frame}"),
    "not_rtp": (_RTP, "no RTP version 2 header in {n}, the first at frame {frame}"),
    "rtp_bad": (
        _RTP,
        "a CSRC list, header extension or padding that goes past the end of the "
        "packet in {n}, the first at frame {frame}",
    ),
    "ext_profile": (
        _RTP,
        "a header extension that is not RFC 8285 (profile not 0xBEDE or 0x100X) "
        "in {n}, the first at frame {frame}",
    ),
    "length0": (_K5, "a Data Item Length of 0 (p7) in {n}, the first at frame {frame}"),
    "partial": (
        _K5,
        "a partial Data Item Package (p6) in {n}, the first at frame {frame}",
    ),
    "trailing": (
        _K5,
        "1-3 bytes after the last Data Item Package (p6) in {n}, the first at frame {frame}",
    ),
    "truncated": (
        "capture",
        "the snap length cut {n}, so their RTP header and payload are not checked, "
        "the first at frame {frame}",
    ),
}


def _count(n: int, word: str) -> str:
    return f"{n} {word}" if n == 1 else f"{n} {word}s"


@dataclass(frozen=True)
class StreamKey:
    """One stream: its destination IP and UDP port, and its source IP if known."""

    dst_ip: str
    dst_port: int
    src_ip: Optional[str] = None

    @classmethod
    def parse(cls, text: str, src_ip: Optional[str] = None) -> StreamKey:
        """A key from "IP:PORT", for example "239.1.1.1:30000"."""
        ip, sep, port = text.rpartition(":")
        if not sep or not ip or not port.isdigit():
            raise ValueError(f"not IP:PORT: {text!r}")
        src = str(ipaddress.IPv4Address(src_ip)) if src_ip else None
        return cls(str(ipaddress.IPv4Address(ip)), int(port), src)

    def matches(self, dst_ip: str, dst_port: int, src_ip: str) -> bool:
        return (
            self.dst_ip == dst_ip
            and self.dst_port == dst_port
            and self.src_ip in (None, src_ip)
        )

    def __str__(self) -> str:
        text = f"{self.dst_ip}:{self.dst_port}"
        return f"{text} from {self.src_ip}" if self.src_ip else text


@dataclass
class StreamResult:
    """The result of one stream.  The stream is compliant when it has no error.

    The times are capture times in ns.  head_gap_ns is information only: the
    sender can send before the capture starts.  item_len_min and item_len_max
    are Data Item Length values: 32-bit words of contents, without the header.
    """

    key: StreamKey
    errors: list[str] = field(default_factory=list)
    warnings: list[str] = field(default_factory=list)
    packets: int = 0
    sources: list[str] = field(default_factory=list)
    first_ns: Optional[int] = None
    last_ns: Optional[int] = None
    head_gap_ns: Optional[int] = None  # from the start of the capture
    tail_gap_ns: Optional[int] = None  # K1: to the end of the capture
    max_gap_ns: Optional[int] = None  # K1: between two packets
    marker_packets: int = 0  # K2
    payload_types: dict[int, int] = field(default_factory=dict)  # K3
    udp_size_max: int = 0  # K4
    items: int = 0  # K5
    item_len_min: Optional[int] = None
    item_len_max: Optional[int] = None
    dit_counts: dict[int, int] = field(default_factory=dict)  # K6
    k_counts: dict[int, int] = field(default_factory=dict)
    seq_gaps: int = 0  # each sequence number that is not the last one plus 1
    seq_lost: int = 0  # the sequence numbers that the forward gaps skip
    rnominal: Optional[float] = None  # K7, packets/s
    tdrain_ns: Optional[float] = None
    cmax: Optional[int] = None
    cinst_max: Optional[int] = None
    cinst_violations: int = 0  # packets that put CINST over CMAX
    cinst_first_violation_ns: Optional[int] = None

    @property
    def ok(self) -> bool:
        return not self.errors

    def summary(self) -> str:
        """One line: the verdict and the main measurements."""
        verdict = "PASS" if self.ok else f"FAIL ({_count(len(self.errors), 'error')})"
        text = f"{self.key}: {verdict}, {_count(self.packets, 'packet')}, {_count(self.items, 'item')}"
        if self.max_gap_ns is not None:
            text += f", max gap {self.max_gap_ns / 1e6:.3f} ms"
        if self.cinst_max is not None:
            text += f", CINST max {self.cinst_max} of CMAX {self.cmax}"
        if self.warnings:
            text += f", {_count(len(self.warnings), 'warning')}"
        return text

    def report(self) -> str:
        """The summary, then one line for each error and each warning."""
        lines = [self.summary()]
        lines += [f"  error: {e}" for e in self.errors]
        lines += [f"  warning: {w}" for w in self.warnings]
        return "\n".join(lines)

    def to_dict(self) -> dict:
        """The result as JSON data.  A Data Item Type is a hex string."""
        data = {k: v for k, v in self.__dict__.items() if k != "key"}
        data["dit_counts"] = {f"0x{d:06X}": n for d, n in self.dit_counts.items()}
        return {"stream": str(self.key), "ok": self.ok, **data}


def network_model(rnominal: Fraction) -> tuple[Fraction, int]:
    """The drain rate (1/TDRAIN, packets/s) and CMAX of ST 2110-41:2024 §7 (p8)."""
    drain_rate = max(Fraction(DRAIN_RATE_MIN), rnominal * BETA)
    return drain_rate, max(CMAX_MIN, int(rnominal / CMAX_DIVISOR))


def leaky_bucket(
    times_ns: Iterable[int], origin_ns: int, drain_rate: Fraction, cmax: int
) -> tuple[int, Optional[int], int]:
    """Put each packet into the bucket of ST 2110-41:2024 §7 (p8) at its time.

    The bucket drains one packet, if it holds one, at each instant
    origin_ns + N / drain_rate.  A drain at the instant of an arrival comes
    before the arrival.  Returns the largest CINST, the index of the first
    packet that puts CINST over *cmax* (or None), and the count of such packets.
    """
    scale = drain_rate.denominator * NS
    rate = drain_rate.numerator
    level, peak, first, over = 0, 0, None, 0
    last_drain = None
    for i, t in enumerate(times_ns):
        drain = (t - origin_ns) * rate // scale  # the last drain instant at or before t
        if last_drain is not None:
            level = max(0, level - (drain - last_drain))
        last_drain = drain
        level += 1
        peak = max(peak, level)
        if level > cmax:
            over += 1
            if first is None:
                first = i
    return peak, first, over


# --- capture files ----------------------------------------------------------

_PCAP_MAGIC = {  # the first 4 bytes: byte order, ns per unit of the fraction
    b"\xd4\xc3\xb2\xa1": ("<", 1000),
    b"\x4d\x3c\xb2\xa1": ("<", 1),
    b"\xa1\xb2\xc3\xd4": (">", 1000),
    b"\xa1\xb2\x3c\x4d": (">", 1),
}
_PCAPNG_SHB = b"\x0a\x0d\x0d\x0a"
_PCAPNG_BOM = {b"\x4d\x3c\x2b\x1a": "<", b"\x1a\x2b\x3c\x4d": ">"}

# (frame number, capture time in ns, the bytes of the Ethernet frame)
CapturedPacket = tuple[int, int, bytes]


def _ethernet(linktype: int) -> None:
    if linktype != LINKTYPE_ETHERNET:
        raise ValueError(f"link type {linktype} is not Ethernet ({LINKTYPE_ETHERNET})")


def read_capture(path: Union[str, os.PathLike]) -> Iterator[CapturedPacket]:
    """Each Ethernet frame of a pcap or pcapng file, with its time in integer ns.

    It reads a pcap file in us or ns, and the Enhanced Packet Blocks of a pcapng
    file: what netsniff-ng and the --pcapng_dump of MTL write.
    """
    with open(path, "rb") as f:
        magic = f.read(4)
        f.seek(0)
        if magic == _PCAPNG_SHB:
            yield from _read_pcapng(f)
        elif magic in _PCAP_MAGIC:
            yield from _read_pcap(f)
        else:
            raise ValueError(f"{path}: not a pcap or pcapng file")


def _read_pcap(f: BinaryIO) -> Iterator[CapturedPacket]:
    head = f.read(24)
    order, unit_ns = _PCAP_MAGIC[head[:4]]
    _ethernet(struct.unpack(order + "I", head[20:24])[0] & 0xFFFF)
    record = struct.Struct(order + "IIII")
    frame = 0
    while len(h := f.read(16)) == 16:
        sec, frac, caplen, _ = record.unpack(h)
        data = f.read(caplen)
        if len(data) < caplen:
            logger.warning("the capture file ends in the middle of a packet")
            return
        frame += 1
        yield frame, sec * NS + frac * unit_ns, data


def _ticks_ns(ticks: int, tsresol: int) -> int:
    """pcapng time stamp ticks in ns, for the if_tsresol option value."""
    if tsresol & 0x80:
        return (ticks * NS) >> (tsresol & 0x7F)
    if tsresol <= 9:
        return ticks * 10 ** (9 - tsresol)
    return ticks // 10 ** (tsresol - 9)


def _options(buf: bytes, order: str) -> Iterator[tuple[int, bytes]]:
    pos = 0
    while pos + 4 <= len(buf):
        code, length = struct.unpack_from(order + "HH", buf, pos)
        if code == 0:
            return
        yield code, buf[pos + 4 : pos + 4 + length]
        pos += 4 + (length + 3) // 4 * 4


def _read_pcapng(f: BinaryIO) -> Iterator[CapturedPacket]:
    order = "<"
    interfaces: list[tuple[int, int]] = []  # if_tsresol, if_tsoffset
    frame = 0
    while len(h := f.read(8)) == 8:
        if h[:4] == _PCAPNG_SHB:  # a new section: its byte order and interfaces
            bom = f.read(4)
            if bom not in _PCAPNG_BOM:
                raise ValueError("pcapng section with no byte-order magic")
            order = _PCAPNG_BOM[bom]
            f.read(struct.unpack(order + "I", h[4:])[0] - 12)
            interfaces = []
            continue
        btype, total = struct.unpack(order + "II", h)
        if total < 12 or total % 4:
            raise ValueError(f"pcapng block of length {total} after frame {frame}")
        body = f.read(total - 8)
        if len(body) < total - 8:
            logger.warning("the capture file ends in the middle of a block")
            return
        if btype == 1:  # Interface Description Block
            _ethernet(struct.unpack_from(order + "H", body)[0])
            tsresol, tsoffset = 6, 0
            for code, value in _options(body[8:-4], order):
                if code == 9 and value:
                    tsresol = value[0]
                elif code == 14 and len(value) == 8:
                    tsoffset = struct.unpack(order + "q", value)[0]
            interfaces.append((tsresol, tsoffset))
        elif btype == 6:  # Enhanced Packet Block
            iface, high, low, caplen, _ = struct.unpack_from(order + "IIIII", body)
            tsresol, tsoffset = interfaces[iface]
            frame += 1
            ts = _ticks_ns(high << 32 | low, tsresol) + tsoffset * NS
            yield frame, ts, body[20 : 20 + caplen]


# --- packets ----------------------------------------------------------------


@dataclass
class _Udp:
    src_ip: str
    dst_ip: str
    dst_port: int
    size: int  # the UDP length field: header and data
    payload: bytes
    fragment: bool
    truncated: bool


def _udp(data: bytes) -> Optional[_Udp]:
    """The IPv4 UDP datagram of an Ethernet frame (with VLAN tags), or None."""
    off = 12
    while len(data) >= off + 2 and data[off : off + 2] in (b"\x81\x00", b"\x88\xa8"):
        off += 4
    if data[off : off + 2] != b"\x08\x00":
        return None
    off += 2
    if len(data) < off + 20 or data[off] >> 4 != 4:
        return None
    flags_frag = struct.unpack_from("!H", data, off + 6)[0]
    if data[off + 9] != 17 or flags_frag & 0x1FFF:  # not UDP, or no UDP header
        return None
    udp = off + (data[off] & 0xF) * 4
    if len(data) < udp + 8:
        return None
    dst_port, size = struct.unpack_from("!HH", data, udp + 2)
    return _Udp(
        src_ip=socket.inet_ntoa(data[off + 12 : off + 16]),
        dst_ip=socket.inet_ntoa(data[off + 16 : off + 20]),
        dst_port=dst_port,
        size=size,
        # the UDP length, not the frame, ends the payload: Ethernet pads a short frame
        payload=data[udp + 8 : udp + size],
        fragment=bool(flags_frag & 0x2000),
        truncated=len(data) < udp + size,
    )


def _rtp_seq(p: bytes) -> Optional[int]:
    """The RTP sequence number of *p*, or None when it has no RTP header."""
    return (
        struct.unpack_from("!H", p, 2)[0] if len(p) >= 12 and p[0] >> 6 == 2 else None
    )


class _Stream:
    """The measurements of one stream while the capture is read."""

    def __init__(self, key: StreamKey):
        self.r = StreamResult(key)
        self.times = array("q")
        self.frames = array("q")
        self.faults: dict[str, list[int]] = {}  # name: [count, first frame]
        self.reserved: dict[int, int] = {}
        self.prev_seq: Optional[int] = None

    def _fault(self, name: str, frame: int) -> None:
        self.faults.setdefault(name, [0, frame])[0] += 1

    def add(self, frame: int, t: int, udp: _Udp) -> None:
        r = self.r
        if self.times:
            gap = t - self.times[-1]
            r.max_gap_ns = gap if r.max_gap_ns is None else max(r.max_gap_ns, gap)
            if gap > KEEPALIVE_NS:
                self._fault("gap", frame)
        self.times.append(t)
        self.frames.append(frame)
        r.packets += 1
        if udp.src_ip not in r.sources:
            r.sources.append(udp.src_ip)
        r.udp_size_max = max(r.udp_size_max, udp.size)
        if udp.size > UDP_SIZE_LIMIT:
            self._fault("udp_size", frame)
        if udp.fragment or udp.truncated:
            self._fault("fragment" if udp.fragment else "truncated", frame)
            self._sequence(_rtp_seq(udp.payload))
        else:
            self._rtp(frame, udp.payload)

    def _sequence(self, seq: Optional[int]) -> None:
        """Count the gaps in the sequence.  None: a packet with no RTP header."""
        if seq is not None and self.prev_seq is not None:
            step = (seq - self.prev_seq) & 0xFFFF
            if step != 1:
                self.r.seq_gaps += 1
                if step < 0x8000:
                    self.r.seq_lost += max(0, step - 1)
        self.prev_seq = seq

    def _rtp(self, frame: int, p: bytes) -> None:
        r = self.r
        seq = _rtp_seq(p)
        self._sequence(seq)
        if seq is None:
            self._fault("not_rtp", frame)
            return
        b0, b1 = p[0], p[1]
        pt = b1 & 0x7F
        r.payload_types[pt] = r.payload_types.get(pt, 0) + 1
        if b1 & 0x80:
            r.marker_packets += 1
            self._fault("marker", frame)
        if pt not in PT_DYNAMIC:
            self._fault("pt", frame)

        # The payload starts after the CSRCs and the extension, and ends before
        # the padding.  start > end marks a header that goes past the end.
        start, end = 12 + 4 * (b0 & 0xF), len(p)
        if b0 & 0x10:  # X: an RFC 8285 extension after the CSRCs
            if start + 4 <= end:
                profile, words = struct.unpack_from("!HH", p, start)
                if profile != 0xBEDE and profile & 0xFFF0 != 0x1000:
                    self._fault("ext_profile", frame)
                start += 4 + 4 * words
            else:
                start = end + 1
        if b0 & 0x20:  # P: the last octet counts the padding octets, itself too
            end = end - p[-1] if p[-1] else -1
        if start > end:
            self._fault("rtp_bad", frame)
            return
        self._items(frame, p, start, end)

    def _items(self, frame: int, p: bytes, pos: int, end: int) -> None:
        r = self.r
        while pos < end:
            if end - pos < 4:
                self._fault("trailing", frame)
                return
            header = struct.unpack_from("!I", p, pos)[0]
            dit, k, length = header >> 10, (header >> 9) & 1, header & 0x1FF
            if length == 0:
                self._fault("length0", frame)
                return
            if pos + 4 + 4 * length > end:
                self._fault("partial", frame)
                return
            r.items += 1
            r.dit_counts[dit] = r.dit_counts.get(dit, 0) + 1
            r.k_counts[k] = r.k_counts.get(k, 0) + 1
            r.item_len_min = min(length, r.item_len_min or length)
            r.item_len_max = max(length, r.item_len_max or length)
            if dit in DIT_RESERVED:
                self.reserved[dit] = self.reserved.get(dit, 0) + 1
            pos += 4 + 4 * length

    def finish(self, start_ns: int, end_ns: int, timescale: str) -> StreamResult:
        """The result, for a capture from *start_ns* to *end_ns* (any packet)."""
        r = self.r
        if not r.packets:
            r.errors.append("the capture holds no packet of the stream")
            return r
        r.first_ns, r.last_ns = self.times[0], self.times[-1]
        r.head_gap_ns, r.tail_gap_ns = r.first_ns - start_ns, end_ns - r.last_ns
        if len(r.sources) > 1:
            r.errors.append(
                f"{len(r.sources)} sources send to {r.key}: give the source of the stream"
            )
        if r.tail_gap_ns > KEEPALIVE_NS:
            r.errors.append(
                f"{_K1}: no packet in the last {r.tail_gap_ns / 1e6:.3f} ms of the "
                "capture, over 500 ms"
            )
        largest = f", the largest {r.max_gap_ns / 1e6:.3f} ms" if r.max_gap_ns else ""
        for name, (clause, text) in _FAULTS.items():
            if name in self.faults:
                n, frame = self.faults[name]
                text = text.format(
                    n=_count(n, "gap" if name == "gap" else "packet"), frame=frame
                )
                r.errors.append(f"{clause}: {text}{largest if name == 'gap' else ''}")
        if self.reserved:
            dits = ", ".join(
                f"0x{d:06X} x{n}" for d, n in sorted(self.reserved.items())
            )
            r.errors.append(
                f"{_K6}: a reserved Data Item Type (0x300000-0x3FEFFF), which shall "
                f"not be used, in {_count(sum(self.reserved.values()), 'item')}: {dits}"
            )
        if r.seq_gaps:
            r.warnings.append(
                f"{_count(r.seq_gaps, 'gap')} in the RTP sequence numbers ({r.seq_lost} lost): "
                "the capture lost packets or the sender skipped numbers, so K1 and "
                "K7 can show the capture, not the sender"
            )
        self._model(timescale)
        return r

    def _model(self, timescale: str) -> None:
        r = self.r
        span = r.last_ns - r.first_ns
        if r.packets < 2 or span <= 0:
            r.warnings.append(
                f"{_K7}: not checked, as Rnominal needs 2 packets at 2 times"
            )
            return
        if span < RNOMINAL_MIN_NS:
            r.warnings.append(
                f"{_K7}: Rnominal is the average of {span / NS:.3f} s, "
                "and the average should be taken over at least 10 s"
            )
        rnominal = Fraction((r.packets - 1) * NS, span)
        drain_rate, r.cmax = network_model(rnominal)
        r.rnominal = float(rnominal)
        r.tdrain_ns = float(NS / drain_rate)
        origin = r.first_ns if timescale == "first" else 0  # 0: the PTP epoch
        r.cinst_max, first, r.cinst_violations = leaky_bucket(
            self.times, origin, drain_rate, r.cmax
        )
        if first is not None:
            r.cinst_first_violation_ns = self.times[first]
            r.errors.append(
                f"{_K7}: CINST {r.cinst_max} > CMAX {r.cmax} "
                f"(Rnominal {r.rnominal:.3f}/s, TDRAIN {r.tdrain_ns / 1e3:.3f} us) "
                f"at {_count(r.cinst_violations, 'packet')}, the first at frame "
                f"{self.frames[first]}, {(self.times[first] - r.first_ns) / NS:.6f} s "
                "after the first packet"
            )


Selector = Union[StreamKey, str, tuple]


def _selector(s: Selector) -> StreamKey:
    if isinstance(s, StreamKey):
        return s
    if isinstance(s, str):
        return StreamKey.parse(s)
    return StreamKey(*s)


def check_st2110_41(
    pcap_path: Union[str, os.PathLike],
    streams: Optional[Iterable[Selector]] = None,
    *,
    timescale: str = "tai",
    capture_end_ns: Optional[int] = None,
) -> dict[StreamKey, StreamResult]:
    """Check each ST 2110-41 stream of the capture *pcap_path*.

    *streams* selects the streams: a StreamKey, "IP:PORT", or a tuple
    (dst_ip, dst_port[, src_ip]).  The result has one entry for each selector,
    also when the capture holds no packet of it (that is an error).  Without
    *streams*, the check takes each UDP stream whose first packet is RTP
    version 2, except PTP, and its key holds the source.  Give *streams* when
    the capture holds other media.

    *timescale* sets the drain instants of K7: "tai" counts them from the PTP
    epoch, as the capture times are TAI; "first" counts them from the first
    packet of the stream, for a capture clock that is not PTP.

    *capture_end_ns* is the time, on the capture clock, when the capture
    stopped.  K1 counts the tail gap to it.  Without it the newest packet of
    the capture ends the tail gap, and a capture that holds this stream only
    (a filter on its destination) cannot show a stream that stopped.
    """
    if timescale not in TIMESCALES:
        raise ValueError(f"timescale {timescale!r} is not one of {TIMESCALES}")
    selectors = None if streams is None else [_selector(s) for s in streams]
    acc = {s: _Stream(s) for s in selectors or []}
    other: set[StreamKey] = set()
    start_ns = end_ns = None
    for frame, t, data in read_capture(pcap_path):
        start_ns = t if start_ns is None else min(start_ns, t)
        end_ns = t if end_ns is None else max(end_ns, t)
        udp = _udp(data)
        if udp is None:
            continue
        if selectors is not None:
            key = next(
                (
                    s
                    for s in selectors
                    if s.matches(udp.dst_ip, udp.dst_port, udp.src_ip)
                ),
                None,
            )
            if key is None:
                continue
        else:
            key = StreamKey(udp.dst_ip, udp.dst_port, udp.src_ip)
            if key in other:
                continue
            if key not in acc:
                if udp.dst_port in PTP_PORTS or _rtp_seq(udp.payload) is None:
                    other.add(key)
                    continue
                acc[key] = _Stream(key)
        acc[key].add(frame, t, udp)
    if capture_end_ns is not None and end_ns is not None:
        end_ns = max(end_ns, capture_end_ns)
    results = {k: s.finish(start_ns, end_ns, timescale) for k, s in acc.items()}
    for r in results.values():
        if r.ok and not r.warnings:
            logger.info(r.report())
        else:
            logger.warning(r.report())
    return results


def rtp_timestamps(
    pcap_path: Union[str, os.PathLike], streams: Iterable[Selector]
) -> dict[StreamKey, list[tuple[int, int]]]:
    """(capture time in ns, RTP timestamp) at each change of the RTP timestamp.

    It reads the streams of any media type, for example to compare the RTP
    timestamps of the streams that a sender stamps from one clock
    (ST 2110-10:2022 §7.1 (p9), §7.5 (p11)).  A video frame gives one entry:
    its first packet in the capture.  A packet that is not RTP is left out.
    """
    selectors = [_selector(s) for s in streams]
    found: dict[StreamKey, list[tuple[int, int]]] = {s: [] for s in selectors}
    for _, t, data in read_capture(pcap_path):
        udp = _udp(data)
        if udp is None or len(udp.payload) < 12 or udp.payload[0] >> 6 != 2:
            continue
        key = next(
            (s for s in selectors if s.matches(udp.dst_ip, udp.dst_port, udp.src_ip)),
            None,
        )
        if key is None:
            continue
        ts = struct.unpack_from("!I", udp.payload, 4)[0]
        if not found[key] or found[key][-1][1] != ts:
            found[key].append((t, ts))
    return found


RtpTimes = list[list[int]]  # [capture ns, RTP timestamp], as rtp_timestamps() gives
VIDEO_FRAME_TICKS = 1502  # the longer frame period of 59.94 Hz at 90 kHz


def lip_sync_errors(
    fmd: RtpTimes,
    anc: RtpTimes,
    video: RtpTimes,
    audio: RtpTimes,
    audio_rate: int = 48000,
    audio_packet_ticks: int = 48,
) -> tuple[list[str], set[int]]:
    """Why the 90 kHz fast metadata, ANC and video and the audio of one capture
    do not carry one time for each instant; and the video offsets in ticks.

    - Each fast metadata packet has the RTP time of an ANC packet.
    - The nearest video frame is at one offset from each (to the 1 tick of
      the truncation of ST 2110-10:2022 §7.6.1 (p11)), at most one frame
      period away (§7.6.3 (p11)).
    - An audio packet (*audio_packet_ticks* of *audio_rate*) holds the sample
      of the instant.

    A fast metadata packet less than 1 ms after the first audio packet of the
    capture is left out: the audio packet of its instant can leave 0-1 ms
    before it, before the capture started.
    """
    errors: list[str] = []
    if not audio or not video:
        return ["the capture holds no audio or no video packet"], set()
    start = audio[0][0] + 1_000_000
    checked = [(t, ts) for t, ts in fmd if t >= start]
    if len(checked) < 2:
        return [f"{len(checked)} fast metadata packets after the first audio"], set()
    anc_ts = {ts for _, ts in anc}
    video_ts = [ts for _, ts in video]
    audio_ts = [ts for _, ts in audio]
    offsets = set()
    for cap_ns, t90 in checked:
        if t90 not in anc_ts:
            errors.append(f"fast metadata RTP time {t90} is no ANC RTP time")
        # The signed 32-bit difference to the nearest video frame.
        offsets.add(min(((v - t90 + 2**31) % 2**32 - 2**31 for v in video_ts), key=abs))
        # The instant: the 90 kHz time, with its 32-bit wraps from the capture time.
        wraps = round((cap_ns * 90000 // NS - t90) / 2**32)
        t_audio = (wraps * 2**32 + t90) * audio_rate // 90000 % 2**32
        if not any((t_audio - a) % 2**32 < audio_packet_ticks for a in audio_ts):
            errors.append(
                f"no audio packet holds {audio_rate // 1000} kHz time {t_audio} of "
                f"RTP time {t90}"
            )
    if max(offsets) - min(offsets) > 1 or max(map(abs, offsets)) > VIDEO_FRAME_TICKS:
        errors.append(f"the video is {sorted(offsets)} ticks from the fast metadata")
    return errors, offsets


def main(argv: Optional[list[str]] = None) -> int:
    """The command line.  Exit 0 when each stream passes, 1 when not."""
    ap = argparse.ArgumentParser(
        prog="python3 -m mtl_engine.st2110_41_pcap",
        description="Check the ST 2110-41 (fast metadata) streams of a pcap or pcapng file.",
    )
    ap.add_argument("pcap", help="the capture file")
    ap.add_argument(
        "--dst",
        action="append",
        metavar="IP:PORT",
        help="a stream to check; give it again for more streams (default: each RTP stream)",
    )
    ap.add_argument("--src", metavar="IP", help="the source IP of each --dst stream")
    ap.add_argument(
        "--timescale",
        choices=TIMESCALES,
        default="tai",
        help="tai: the capture times are TAI (default); first: the clock is not PTP",
    )
    ap.add_argument(
        "--capture-end-ns",
        type=int,
        metavar="NS",
        help="the stop time of the capture on its clock: the end of the K1 tail gap",
    )
    ap.add_argument("--json", action="store_true", help="write the results as JSON")
    ap.add_argument(
        "--rtp-timestamps",
        action="store_true",
        help="write [capture ns, RTP timestamp] at each timestamp change of each "
        "--dst stream as JSON, of any media type, and do no check",
    )
    args = ap.parse_args(argv)
    if (args.src or args.rtp_timestamps) and not args.dst:
        ap.error("--src and --rtp-timestamps need --dst")
    try:
        streams = [StreamKey.parse(d, args.src) for d in args.dst] if args.dst else None
    except ValueError as e:
        ap.error(str(e))
    if args.rtp_timestamps:
        found = rtp_timestamps(args.pcap, streams)
        print(
            json.dumps([{"stream": str(k), "timestamps": v} for k, v in found.items()])
        )
        return 0
    results = check_st2110_41(
        args.pcap, streams, timescale=args.timescale, capture_end_ns=args.capture_end_ns
    )
    if args.json:
        data = [r.to_dict() for r in results.values()]
        print(json.dumps(data, indent=1, ensure_ascii=False))
    else:
        print("\n".join(r.report() for r in results.values()) or "no RTP stream")
    return 0 if results and all(r.ok for r in results.values()) else 1


if __name__ == "__main__":
    logging.basicConfig(level=logging.ERROR)
    sys.exit(main())
