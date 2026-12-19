# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation
"""ST 2110-41 fast metadata workflows: bit patterns, large objects, sparse events,
lip sync, failover.

Each RX gives back the bytes of the file that its TX sends, in order
(RxTxApp compares each data item with its reference file; FFmpeg and
GStreamer record, and st40p_recording_errors() compares). With the
pcap_capture fixture, the ST 2110-41 wire check of mtl_engine/st2110_41_pcap.py
(K1-K7, doc/tests/acceptance.md) checks each stream on the wire, and the test
compares the Data Item Type, K-bit and Data Item Length of the stream with
the values that TX sets (ST 2110-41:2024 §5.4 (p6-7)).
"""

import logging
import math
import os

import pytest
from common.nicctl import InterfaceSetup
from mtl_engine import ip_pools
from mtl_engine.csv_report import update_compliance_result
from mtl_engine.media_files import (
    anc_files,
    audio_files,
    parse_fps_to_pformat,
    yuv_files,
)
from mtl_engine.st2110_41_pcap import lip_sync_errors
from tests.xfail import add_issue

pytestmark = pytest.mark.nightly
logger = logging.getLogger(__name__)

FMD_PORT = 41000
FMD_PT = 115
# The edges of the Data Item Type ranges of ST 2110-41:2024 §8.2-8.6 (p9).
DIT_EDGES = (0x0FFFFF, 0x100000, 0x1FFFFF, 0x200000, 0x2FFFFF, 0x3FF000, 0x3FFFFF)
# One payload for each DIT edge: (name, shell command that writes it to "$f",
# Data Item Length of the items that RxTxApp cuts from it, in 32-bit words).
# RxTxApp cuts 1024-byte items, the last item of the file shorter.
PATTERNS = (
    # Length 255: bit 8 of the 9-bit Length is 0, next to the K-bit.
    ("length_255", "head -c 1020 /dev/urandom", (255, 255)),
    # Length 256: bit 8 is 1. Each content bit is 1.
    ("all_ones", "head -c 1024 /dev/zero | tr '\\0' '\\377'", (256, 256)),
    ("all_zeros", "head -c 1024 /dev/zero", (256, 256)),
    # Contents equal to a valid item header of the stream, see _item_headers().
    ("item_headers", None, (256, 256)),
    # A last item of 1, 2 or 3 bytes, with 3, 2 or 1 bytes of zero padding.
    ("pad_3", "head -c 1025 /dev/urandom", (1, 256)),
    ("pad_2", "head -c 1026 /dev/urandom", (1, 256)),
    ("pad_1", "head -c 1027 /dev/urandom", (1, 256)),
)
# GStreamer cuts the items of the size that the test sets, up to 1436 bytes:
# a UDP size of 1460 octets (ST 2110-41:2024 §5.4 (p6), ST 2110-10:2022 §6.3 (p9)).
GST_MAX_ITEM = 1436
MIB = 1024 * 1024
FPS_FAST = "p120"
FPS_FAST_HZ = 119.88  # the lowest rate that RX accepts for p120 is 5 % below 120
# Sparse events: one each 60 frames of p59, 1.001 s. A run of 60 s or more keeps the
# rate that RxTxApp RX measures, from the first event to the end, within its 5 %.
EVERY = 60
SPARSE_TEST_TIME = 60
KEEPALIVE_NS = 500_000_000  # ST 2110-41:2024 §5.1 (p5)


def _make(host, path: str, cmd: str) -> str:
    host.connection.execute_command(f"f={path}; {cmd} > $f", shell=True)
    return path


def _item_headers(dit: int, k_bit: int) -> str:
    """1024 bytes of item headers of the stream (Length 1), as printf escapes."""
    word = (dit << 10 | k_bit << 9 | 1).to_bytes(4, "big")
    escapes = "".join(f"\\x{b:02x}" for b in word)
    return f"for i in $(seq 256); do printf '{escapes}'; done"


def _key(port: int) -> str:
    """The stream of a multicast TX session: its group and UDP port."""
    return f"{ip_pools.rx_multicast[0]}:{port}"


def _assert_on_wire(pcap_capture, port: int, dit: int, k_bit: int, lengths) -> None:
    """The stream on the wire has only the DIT, K-bit and Lengths that TX sets.

    No-op without a capture. The verdict of the capture already holds K1-K7.
    """
    if not pcap_capture.enabled:
        return
    r = pcap_capture.fast_metadata_results[_key(port)]
    seen = (r["dit_counts"], r["k_counts"], (r["item_len_min"], r["item_len_max"]))
    sent = ({f"0x{dit:06X}": r["items"]}, {str(k_bit): r["items"]}, tuple(lengths))
    assert seen == sent, f"{_key(port)}: on the wire {seen}, TX sent {sent}"


def test_fast_metadata_bit_patterns(
    app_factory,
    hosts,
    mtl_path,
    setup_interfaces: InterfaceSetup,
    test_time,
    test_config,
    media_file,
    output_files,
    pcap_capture,
):
    """Data items with bit patterns that show a bit error reach RX unchanged.

    One RxTxApp run sends 14 streams: each DIT edge of §8 with K-bit 0 and
    1, and each payload of PATTERNS for one DIT edge. The payloads give a
    Data Item Length of 255, 256 (bit 8 of the Length, next to the K-bit) and
    1 (a last item with 1, 2 or 3 padding bytes), and contents of all 0, all
    1, and of item headers of the stream (§5.4 (p6-7)). RxTxApp RX compares
    each item, its padding, DIT and K-bit with what TX sent. The capture
    shows the same DIT, K-bit and Length on the wire.
    """
    _, ramdisk = media_file
    host = list(hosts.values())[0]
    interfaces = setup_interfaces.get_interfaces_list_single(
        test_config.get("interface_type", "VF")
    )
    app = app_factory("rxtxapp")
    test_time = app.fmd_test_time(test_time, pcap_capture)
    sessions, streams = [], []
    for i, dit in enumerate(DIT_EDGES):
        name, cmd, lengths = PATTERNS[i]
        for k_bit in (0, 1):
            port = FMD_PORT + 2 * len(sessions)
            path = output_files.register(
                os.path.join(ramdisk, f"fmd_{name}_k{k_bit}.bin")
            )
            _make(host, path, cmd or _item_headers(dit, k_bit))
            sessions.append(
                dict(
                    session_type="st40p",
                    fast_metadata=True,
                    input_file=path,
                    port=port,
                    payload_type=FMD_PT,
                    framerate="p59",
                    fastmetadata_data_item_type=dit,
                    fastmetadata_k_bit=k_bit,
                )
            )
            streams.append((port, dit, k_bit, lengths))
    app.create_command(
        nic_port_list=interfaces,
        test_mode="multicast",
        test_time=test_time,
        sessions=sessions,
    )
    app.execute_test(
        build=mtl_path, test_time=test_time, host=host, compliance=pcap_capture
    )
    for stream in streams:
        _assert_on_wire(pcap_capture, *stream)


def test_fast_metadata_long_items(
    app_factory,
    hosts,
    mtl_path,
    setup_interfaces: InterfaceSetup,
    test_time,
    test_config,
    media_file,
    output_files,
    pcap_capture,
):
    """Data items of Length 359, the largest, and 257 reach RX unchanged.

    Only the GStreamer TX sends items larger than 1024 bytes: its source reads
    the input in blocks of fastmetadata_item_bytes, one item each, and
    mtl_st40p_tx takes up to 1436; RxTxApp and FFmpeg cut 1024. The file is 63
    items of 1436 bytes of 1 bits and one of 1028 random bytes: bit 8 of each
    Length is 1, next to the K-bit 1 (§5.4 (p6-7)). 64 items in a copy of the
    file keep the concat of filesrc copies short: with 2 items a run of 60 s
    needs about 1800 copies, and the command passes the 128 KiB limit of one
    argument.
    """
    _, ramdisk = media_file
    host = list(hosts.values())[0]
    interfaces = setup_interfaces.get_interfaces_list_single(
        test_config.get("interface_type", "VF")
    )
    path = output_files.register(os.path.join(ramdisk, "fmd_long_items.bin"))
    _make(
        host,
        path,
        f"{{ head -c {63 * GST_MAX_ITEM} /dev/zero | tr '\\0' '\\377'; "
        "head -c 1028 /dev/urandom; }",
    )
    dit, k_bit = DIT_EDGES[0], 1
    app = app_factory("gstreamer")
    test_time = app.create_fast_metadata_command(
        test_time,
        pcap_capture,
        nic_port_list=interfaces,
        input_file=path,
        port=FMD_PORT,
        fastmetadata_data_item_type=dit,
        fastmetadata_k_bit=k_bit,
        fastmetadata_item_bytes=GST_MAX_ITEM,
    )
    app.execute_test(
        build=mtl_path, test_time=test_time, host=host, compliance=pcap_capture
    )
    _assert_on_wire(pcap_capture, FMD_PORT, dit, k_bit, (257, 359))


@pytest.mark.parametrize("application", ["rxtxapp", "gstreamer"])
def test_fast_metadata_large_object(
    application,
    app_factory,
    hosts,
    mtl_path,
    setup_interfaces: InterfaceSetup,
    test_time,
    test_config,
    media_file,
    output_files,
):
    """An object of 1 MiB of random bytes reaches RX byte exact, as data items.

    TX cuts the object into items, at 119.88 items a second: 1024 bytes with
    RxTxApp; with GStreamer its source reads blocks of 1436 bytes
    (fastmetadata_item_bytes). The run is long enough for one pass over the
    object, so RX gets each item of it, in order. The items are not the
    Simple Object Segmentation Method of ST 2110-41:2024 Annex A (p12-13): it
    puts a Segment Data Offset in each item and sets the K-bit 1 on the last
    segment only. That is the work of the application, and the apps here do
    not do it, so this case does not test it.

    1 MiB only: the GStreamer source holds whole copies of the input, so its
    TX can run one copy past the run (97 s for 16 MiB), longer than the 60 s
    that the run waits for it (BOUNDED_WALL_CLOCK_WAIT_S). A larger object
    goes the same way as 1 MiB in RxTxApp, at 137 s a pass for 16 MiB.
    """
    _, ramdisk = media_file
    host = list(hosts.values())[0]
    interfaces = setup_interfaces.get_interfaces_list_single(
        test_config.get("interface_type", "VF")
    )
    path = output_files.register(os.path.join(ramdisk, "fmd_1mib.bin"))
    _make(host, path, f"head -c {MIB} /dev/urandom")
    item_bytes = GST_MAX_ITEM if application == "gstreamer" else 1024
    items = math.ceil(MIB / item_bytes)
    # One pass, and the time that RX and TX take to start.
    app = app_factory(application)
    test_time = app.create_fast_metadata_command(
        max(test_time, math.ceil(items / FPS_FAST_HZ) + 20),
        nic_port_list=interfaces,
        input_file=path,
        framerate=FPS_FAST,
        fastmetadata_item_bytes=item_bytes,
    )
    app.execute_test(build=mtl_path, test_time=test_time, host=host)
    if application == "rxtxapp":
        received = app.rx_frames_received("st40p")
        assert (
            received and received[0] >= items
        ), f"RX got {received} data items, the object is {items}"


@pytest.mark.parametrize("keep_alive", [True, False], ids=["keep_alive", "k1_control"])
def test_fast_metadata_sparse_events(
    keep_alive,
    app_factory,
    hosts,
    mtl_path,
    setup_interfaces: InterfaceSetup,
    test_time,
    test_config,
    media_file,
    output_files,
    pcap_capture,
    request,
):
    """One event of 16 bytes each second reaches RX, keep-alive packets between.

    A sender sends a packet at least every 500 ms, also when it has no data
    item, and an RTP packet with zero items may do it (ST 2110-41:2024 §5.1
    (p5)). RxTxApp TX sends one item each 60 frames (fastmetadata_frame_every)
    and sets ST40P_TX_FLAG_FMD_KEEP_ALIVE (fastmetadata_keep_alive). RX gets
    each event byte exact, with no lost or reordered packet. The capture holds
    the events and the keep-alive packets, and K1 passes: no gap of 500 ms,
    also at the end of the capture.

    The control k1_control sends the same events with no keep-alive. Its K1
    check must fail, and only K1, so the oracle is shown to see the gaps. The
    capture is its oracle, so with no capture it is skipped.
    """
    _, ramdisk = media_file
    if not keep_alive and not pcap_capture.enabled:
        pytest.skip("the K1 control needs the capture, its oracle, and none runs")
    host = list(hosts.values())[0]
    interfaces = setup_interfaces.get_interfaces_list_single(
        test_config.get("interface_type", "VF")
    )
    path = output_files.register(os.path.join(ramdisk, "fmd_event.bin"))
    _make(host, path, "head -c 16 /dev/urandom")
    app = app_factory("rxtxapp")
    test_time = app.create_fast_metadata_command(
        max(test_time, SPARSE_TEST_TIME),
        pcap_capture,
        nic_port_list=interfaces,
        input_file=path,
        port=FMD_PORT,
        fastmetadata_frame_every=EVERY,
        fastmetadata_keep_alive=keep_alive,
    )
    run_ok = app.execute_test(
        build=mtl_path,
        test_time=test_time,
        host=host,
        compliance=pcap_capture,
        fail_on_error=keep_alive,
    )
    # RxTxApp writes an OK result only with each event in order and byte exact.
    assert app.rx_frames_received("st40p"), "RxTxApp RX gave no OK result"
    if not pcap_capture.enabled:
        return
    r = pcap_capture.fast_metadata_results[_key(FMD_PORT)]
    if keep_alive:
        assert run_ok and r["max_gap_ns"] < KEEPALIVE_NS
        assert r["tail_gap_ns"] < KEEPALIVE_NS
        # Each second holds one event and the keep-alive packets around it.
        assert 0 < r["items"] < r["packets"], f"{r['items']} items in {r['packets']}"
        assert (r["item_len_min"], r["item_len_max"]) == (4, 4)
        return
    assert not run_ok and r["errors"], "K1 passed with no keep-alive"
    assert all(e.startswith("K1 ") for e in r["errors"]), r["errors"]
    assert r["max_gap_ns"] > KEEPALIVE_NS and r["items"] == r["packets"]
    # The K1 error is the result that the control expects.
    update_compliance_result(request.node.nodeid, "Pass")


@pytest.mark.parametrize(
    "media_file", [yuv_files["i1080p59"]], indirect=["media_file"], ids=["i1080p59"]
)
def test_fast_metadata_lip_sync(
    app_factory,
    hosts,
    mtl_path,
    media,
    setup_interfaces: InterfaceSetup,
    test_time,
    test_config,
    media_file,
    output_files,
    pcap_capture,
):
    """Video, audio, ANC and fast metadata of one instant carry one time.

    One RxTxApp run sends st20p 1080p59.94, st30p 48 kHz, st40p ANC (RFC
    8331) and st40p fast metadata, each paced by MTL on the epochs of one
    clock. Each RX must give an OK result. RxTxApp RX does not log RTP
    timestamps, so the capture is the oracle (ST 2110-10:2022 §7.1 (p9),
    §7.5 (p11)):

    - Each fast metadata packet has the 90 kHz RTP timestamp of an ANC
      packet (ST 2110-40:2023 §5.4 (p7)). The 90 kHz clock of fast metadata
      is the choice of MTL: ST 2110-41:2024 §5.3 (p6) leaves the clock to the
      document of the item, and says that the timestamps "may" give the
      association with video or audio.
    - The nearest video frame is at the same offset from each of them (to
      1 tick), and within one frame period: the video timestamp "shall not
      exceed +/- TFRAME" from N x TFRAME (ST 2110-10:2022 §7.6.3 (p11)).
    - An audio packet holds the 48 kHz sample of the same instant.

    lip_sync_errors() of mtl_engine/st2110_41_pcap.py gives the verdict. With
    no capture the case has no oracle, so it is skipped.

    The video timestamp is not the same as the ANC timestamp: MTL stamps a
    video frame at its epoch plus TR_offset, unless the TX sets
    ST20P_TX_FLAG_RTP_TIMESTAMP_EPOCH. The RxTxApp option for that flag
    (--timestamp_epoch) also gives the st40p sessions user pacing from one
    clock, but RxTxApp takes the base of that clock before MTL starts. The
    first frames are then late, TX sends them in a burst, and the RX rate
    check fails. So the test uses the epochs of MTL, not user timestamps.
    The capture holds 4 video frames (FRAMES_CAPTURE): the K7 check of the
    fast metadata stream gives a warning for a short average only.
    """
    if not pcap_capture.enabled:
        pytest.skip("the lip sync oracle is the capture, and no capture runs")
    video, video_path = media_file
    host = list(hosts.values())[0]
    interfaces = setup_interfaces.get_interfaces_list_single(
        test_config.get("interface_type", "VF")
    )
    audio_in = str(host.connection.path(media) / audio_files["PCM24"]["filename"])
    anc_in = str(host.connection.path(media) / anc_files["text_p59"]["filename"])
    fmd_in = output_files.register(f"{video_path}.fmd")
    _make(host, fmd_in, "head -c 65539 /dev/urandom")
    ports = {"fmd": FMD_PORT, "video": 20000, "audio": 30000, "anc": FMD_PORT + 100}
    app = app_factory("rxtxapp")
    app.create_command(
        nic_port_list=interfaces,
        test_mode="multicast",
        test_time=test_time,
        sessions=[
            dict(
                session_type="st40p",
                fast_metadata=True,
                input_file=fmd_in,
                port=ports["fmd"],
                payload_type=FMD_PT,
                framerate="p59",
            ),
            dict(
                session_type="st20p",
                port=ports["video"],
                width=video["width"],
                height=video["height"],
                framerate=parse_fps_to_pformat(video["fps"]),
                pixel_format=video["file_format"],
                transport_format=video["format"],
                input_file=video_path,
                output_file=output_files.register(f"{video_path}.out"),
            ),
            dict(
                session_type="st30p",
                port=ports["audio"],
                audio_format="PCM24",
                audio_channels=["ST"],
                audio_sampling="48kHz",
                audio_ptime="1",
                input_file=audio_in,
                output_file=output_files.register(f"{video_path}.pcm"),
            ),
            dict(
                session_type="st40p",
                port=ports["anc"],
                input_file=anc_in,
                framerate="p59",
            ),
        ],
    )
    app.execute_test(
        build=mtl_path, test_time=test_time, host=host, compliance=pcap_capture
    )
    keys = {name: _key(port) for name, port in ports.items()}
    ts = pcap_capture.rtp_timestamps(keys.values())
    errors, offsets = lip_sync_errors(
        *(ts[keys[name]] for name in ("fmd", "anc", "video", "audio"))
    )
    assert not errors, f"{errors[:5]}, RTP times of the capture: {ts}"
    logger.info("video RTP time - fast metadata RTP time: %s ticks", sorted(offsets))


def test_fast_metadata_redundant_failover(
    app_factory,
    hosts,
    mtl_path,
    setup_interfaces: InterfaceSetup,
    test_time,
    media_file,
    output_files,
    request,
):
    """An ST 2022-7 session gives each data item once when one path is down 10 s.

    TX sends on 2 VFs, RX receives on 2 VFs of another PF. During the run,
    the link of the TX VF of the second path is down for 10 s (ip link set
    <PF> vf <N> state disable, then auto). RX must give each item once, in
    order, and keep the rate: the first path holds each one (ST 2022-7:2019
    §7 (p6-7)). The outage starts 5 s after the VF starts to send. No
    capture: the second path stops by intent, so its stream does not pass K1.
    The XFAIL is strict: the case fails when SDBQ-4574 is fixed, so that the
    mark comes off.
    """
    add_issue(
        "XFAIL: SDBQ-4574 - after a 10 s outage of one ST 2022-7 path, st40 TX "
        "sends the held packets late and stalls the other path; RX gives late copies",
        request,
        strict=True,
    )
    _, ramdisk = media_file
    host = list(hosts.values())[0]
    interfaces = setup_interfaces.get_interfaces_list_single("VF", count=4)
    path = output_files.register(os.path.join(ramdisk, "fmd_failover.bin"))
    _make(host, path, "head -c 65539 /dev/urandom")
    app = app_factory("rxtxapp")
    test_time = app.create_fast_metadata_command(
        max(test_time, 35),
        nic_port_list=interfaces,
        input_file=path,
        redundant=True,
        source_ip=ip_pools.tx[0],
        destination_ip=ip_pools.rx_multicast[0],
        source_ip_r=ip_pools.tx_r[0],
        destination_ip_r=ip_pools.rx_multicast[1],
    )
    vf = _vf_link(interfaces[1])
    cut = host.connection.start_process(
        f"{_vf_tx_start(interfaces[1])}; sleep 5; {vf} disable; sleep 10; {vf} auto",
        shell=True,
    )
    try:
        app.execute_test(build=mtl_path, test_time=test_time, host=host)
    finally:
        if cut.running:
            cut.kill(wait=5)
        host.connection.execute_command(f"{vf} auto", shell=True)


def _vf_pf_and_index(vf: str) -> tuple[str, str]:
    """Shell words: the PF netdev of *vf* and the VF number on it."""
    pf = f"/sys/bus/pci/devices/{vf}/physfn"
    n = f"$(cd {pf} && for f in virtfn*; do [ $(basename $(readlink $f)) = {vf} ] && echo ${{f#virtfn}}; done)"
    return f"$(ls {pf}/net)", n


def _vf_link(vf: str) -> str:
    """A shell command that sets the link state of *vf* to the state after it."""
    pf, n = _vf_pf_and_index(vf)
    return f"sudo ip link set {pf} vf {n} state"


def _vf_tx_start(vf: str, timeout_s: int = 120) -> str:
    """A shell command that waits until the TX packet count of *vf* on its PF
    (ip -s link) goes up: the VF starts to send."""
    pf, n = _vf_pf_and_index(vf)
    tx = (
        f"ip -s link show {pf} | awk -v n={n} "
        '\'$1 == "vf" {f = $2 == n} f && $1 == "TX:" {getline; print $2; exit}\''
    )
    return (
        f"t0=$({tx}); for i in $(seq {timeout_s * 2}); do "
        f'[ "$({tx})" != "$t0" ] && break; sleep 0.5; done'
    )
