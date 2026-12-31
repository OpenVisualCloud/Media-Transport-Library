# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation
"""Uncompressed video, ST 2110-20, through ``mtl_session.h``."""

import pytest
from mtl_engine import ip_pools
from mtl_engine.config.universal_params import UNIVERSAL_PARAMS
from mtl_engine.dma import discover_dma_devices, get_numa_node_from_pci
from mtl_engine.media_files import (
    yuv_files,
    yuv_files_422p10le,
    yuv_files_422rfc10,
    yuv_files_input_formats,
    yuv_files_interlace,
)
from mtl_engine.pcap_compliance import TimingNonCompliance, unparsable_reason
from mtl_engine.rtcp_nack import start_rtcp_nack_injector
from mtl_engine.stash import set_issue

nightly = pytest.mark.nightly
PENGUIN_1080P = yuv_files_422p10le["Penguin_1080p"]


def media(entries, *names):
    """Parametrize media_file with *names* of *entries*, or with all of them."""
    names = names or list(entries)
    return pytest.mark.parametrize(
        "media_file", [entries[name] for name in names], ids=names, indirect=True
    )


@nightly
@pytest.mark.tx_and_rx
@media(
    {**yuv_files_422rfc10, "Penguin_720p_planar": yuv_files_422p10le["Penguin_720p"]}
)
def test_resolution(stream, pcap_capture, media_integrity):
    """Each picture size is compliant on the wire and arrives unchanged."""
    stream(compliance=pcap_capture, integrity=media_integrity)


@nightly
@pytest.mark.tx_and_rx
@media(yuv_files_422p10le, "Penguin_1080p")
@pytest.mark.parametrize(
    "fps",
    [
        "p23",
        "p24",
        "p25",
        "p29",
        "p30",
        "p50",
        "p59",
        "p60",
        "p100",
        "p119",
        "p120",
    ],
)
def test_fps(stream, pcap_capture, media_integrity, fps):
    """Each frame rate is compliant on the wire and arrives unchanged."""
    reason = unparsable_reason({**PENGUIN_1080P, "fps": fps})
    if reason:
        pcap_capture.skip(reason)
    stream(compliance=pcap_capture, integrity=media_integrity, framerate=fps)


@nightly
@pytest.mark.tx_and_rx
@pytest.mark.parametrize(
    "media_file",
    [
        yuv_files_422rfc10["Penguin_720p"],
        yuv_files_422rfc10["Penguin_1080p"],
        yuv_files_422p10le["Penguin_720p"],
        yuv_files_422p10le["Penguin_1080p"],
    ],
    ids=["720p_rfc4175", "1080p_rfc4175", "720p_planar", "1080p_planar"],
    indirect=True,
)
def test_unicast(stream, media_integrity):
    """A unicast stream arrives unchanged. The other tests send multicast."""
    stream(integrity=media_integrity, test_mode="unicast")


# yuv420p is not a pixel group of ST 2110-20: MTL sends it only to MTL.
FORMATS = [
    (packing, name)
    for packing in ("BPM", "GPM", "GPM_SL")
    for name in yuv_files_input_formats
    if packing == "BPM" or name != "yuv420p"
]


@nightly
@pytest.mark.tx_and_rx
@pytest.mark.parametrize(
    "packing, media_file",
    [(packing, yuv_files_input_formats[name]) for packing, name in FORMATS],
    ids=[f"{packing}-{name}" for packing, name in FORMATS],
    indirect=["media_file"],
)
def test_format(stream, pcap_capture, media_integrity, packing):
    """Each frame format arrives unchanged over its wire format, with each packing."""
    stream(compliance=pcap_capture, integrity=media_integrity, packing=packing)


@nightly
@pytest.mark.tx_side
@media(yuv_files_422rfc10, "Penguin_720p", "Penguin_1080p", "Penguin_4K", "Penguin_8K")
@pytest.mark.parametrize("packing", ["GPM", "GPM_SL"])
def test_packing(
    stream,
    pcap_capture,
    media_integrity,
    media_file,
    nic_family,
    request,
    packing,
):
    """Each packing works with each picture size. test_resolution has BPM."""
    try:
        stream(compliance=pcap_capture, integrity=media_integrity, packing=packing)
    except TimingNonCompliance:  # lost packets or bad content raise AssertionError
        # These cards send the short packets of this stream in pairs.
        height = media_file[0]["height"]
        if nic_family in ("e830", "e835") and packing == "GPM_SL" and height == 720:
            reason = "SDBQ-4622 - VRX is over the narrow limit"
            set_issue(f"XFAIL: {reason}")
            request.node.add_marker(pytest.mark.xfail(reason=reason))
        raise


@nightly
@pytest.mark.tx_side
@media(yuv_files, "i1080p59", "i2160p59", "i2160p119")
@pytest.mark.parametrize("pacing", ["narrow", "wide"])
def test_pacing(stream, pcap_capture, media_integrity, pacing):
    """Both sender types of the API are compliant, from 1080p59 to 2160p119."""
    stream(compliance=pcap_capture, integrity=media_integrity, pacing=pacing)


@nightly
@pytest.mark.tx_and_rx
@media(yuv_files_422rfc10, "Penguin_1080p")
@pytest.mark.parametrize("output", ["UYVY", "YUV422PLANAR8", "YUV420PLANAR8"])
def test_conversion_on_rx(stream, pcap_capture, output):
    """A receiver converts 10 bit frames of the wire to an 8 bit format.

    The content is not checked: the engine compares only with the file of the sender, and
    that has another format.
    """
    stream(
        compliance=pcap_capture,
        packing="GPM",
        framerate="p30",
        output_pixel_format=output,
    )


@nightly
@pytest.mark.tx_and_rx
@media(yuv_files_422rfc10, "test_8K")
@pytest.mark.parametrize(
    "pixel_format, transport_format",
    [
        ("V210", "YUV_422_10bit"),
        ("Y210", "YUV_422_10bit"),
        ("YUV422PLANAR12LE", "YUV_422_12bit"),
        ("YUV444PLANAR10LE", "YUV_444_10bit"),
        ("YUV444PLANAR12LE", "YUV_444_12bit"),
        ("GBRPLANAR10LE", "RGB_10bit"),
        ("GBRPLANAR12LE", "RGB_12bit"),
    ],
)
def test_conversion_8k(stream, pixel_format, transport_format):
    """Both sides convert 8K frames at the full rate.

    The content is not checked here. test_format checks these conversions at 1080p, but
    not V210.
    """
    stream(
        # Up to 37 Gb/s, which a switch without IGMP snooping sends to every host.
        test_mode="unicast",
        packing="GPM",
        framerate="p30",
        pixel_format=pixel_format,
        transport_format=transport_format,
        # A copy into each frame takes the memory bandwidth that the converter needs.
        tx_copy_once=True,
    )


@nightly
@pytest.mark.tx_and_rx
@pytest.mark.parametrize(
    "media_file",
    [
        # MTL paces SD with TSC, which is wide.
        (
            pytest.param(info, id=name, marks=pytest.mark.allow_wide_compliance)
            if info["height"] <= 576
            else pytest.param(info, id=name)
        )
        for name, info in yuv_files_interlace.items()
    ],
    indirect=True,
)
def test_interlace(stream, pcap_capture, media_integrity):
    """The fields are compliant on the wire and arrive unchanged, in the right order."""
    app = stream(compliance=pcap_capture, integrity=media_integrity, interlaced=True)
    first, second = app.rx_fields()
    assert first and second, f"{first} first and {second} second fields arrived"


@nightly
@pytest.mark.tx_and_rx
@media(yuv_files, "i1080p59")
def test_redundant(stream, setup_interfaces, pcap_capture, media_integrity):
    """ST 2022-7: one session has two legs, and each of them carries the stream."""
    app = stream(
        compliance=pcap_capture,
        integrity=media_integrity,
        # The first two on one PF send, the others on the second PF receive.
        nic_port_list=setup_interfaces.get_interfaces_list_single("VF", count=4),
        redundant=True,
        source_ip=ip_pools.tx[0],
        source_ip_r=ip_pools.tx_r[0],
        destination_ip=ip_pools.rx_multicast[0],
        destination_ip_r=ip_pools.rx_multicast[1],
    )
    app.assert_redundant_paths()


@nightly
@pytest.mark.tx_and_rx
@media(yuv_files_422p10le, "Penguin_1080p")
@pytest.mark.parametrize("fps", ["p25", "p30"])
def test_multisession(stream, media_integrity, fps):
    """Two sessions in each direction run at once, and each stream arrives unchanged."""
    stream(
        integrity=media_integrity,
        framerate=fps,
        replicas=2,
        # Each receiver has a file of its own: both share the space.
        rx_max_file_size=UNIVERSAL_PARAMS["rx_max_file_size"] // 2,
    )


# ---- send times: the application gives a media time with each frame ----


@nightly
@pytest.mark.tx_side
@media(yuv_files_422rfc10, "ParkJoy_1080p")
@pytest.mark.parametrize("ahead_ms", [0, 500])
def test_media_time(stream, ahead_ms):
    """A frame leaves at its media time, also if the sender submits it 500 ms before.

    The receiver measures the time from the media time of a frame to its arrival. That is
    about one frame time. It is negative if MTL sends a frame at once. A late frame does
    not arrive, so it is not in this time: the sender must count none.
    """
    app = stream(
        framerate="p50",
        user_pacing=True,
        user_time_offset=ahead_ms * 1_000_000,
        measure_latency=True,
    )
    [(_, late)] = app.senders("st20p")
    assert late == 0, f"{late} late frames"
    latencies = app.rx_latencies_ms()
    assert latencies, "the receiver printed no latency"
    assert all(0 < ms < 60 for ms in latencies), f"latency in ms: {latencies}"
    assert app.count_tx_user_timestamp_errors() == 0


@nightly
@pytest.mark.tx_side
@media(yuv_files_422rfc10, "ParkJoy_1080p")
@pytest.mark.parametrize("fps", ["p25", "p30", "p50", "p60"])
def test_drop_when_late(stream, fps):
    """MTL drops the late frames, and the stream then has the right rate.

    The clock of the sender starts 2 s in the past. So the frames of these 2 s are late.
    The sender must count those of 1 s to 3 s: with more, its clock is wrong.
    """
    app = stream(
        framerate=fps,
        user_pacing=True,
        drop_when_late=True,
        user_time_offset=-2_000_000_000,
    )
    [(_, late)] = app.senders("st20p")
    second = int(fps[1:])
    assert second <= late <= 3 * second, f"{late} late frames"


# ---- what mtl_init() sets: one case each, as the old tests have the others ----


@nightly
@pytest.mark.rx_side
@media(yuv_files_422p10le, "Penguin_1080p")
@pytest.mark.parametrize("option", ["dma_auto", "dma_dev"])
def test_dma(stream, hosts, host_dma_devices, media_integrity, option):
    """A receiver copies with a DMA device that MTL finds, or that the user names.

    The other tests on a NIC use ``dma_auto`` too, but do not check that it has an effect.
    """
    host = next(iter(hosts.values()))
    port = host.network_interfaces[0].pci_address.lspci
    node = get_numa_node_from_pci(host, port)
    device = (host.dma_device or "").split(",")[0]
    if not device:
        on_node = [d for d in discover_dma_devices(host) if d.numa_node == node]
        assert not on_node, f"no DMA device of {on_node} is on vfio-pci"
    if not device or get_numa_node_from_pci(host, device) != node:
        pytest.skip("no DMA device on the NUMA node of the port")

    value = True if option == "dma_auto" else device
    app = stream(integrity=media_integrity, **{option: value})
    assert app.rx_uses_dma(), "no DMA device used"


@pytest.mark.xfail(reason="as the old PTP cases: the network has no grandmaster")
@pytest.mark.ptp
@pytest.mark.tx_and_rx
@media(yuv_files_422rfc10, "ParkJoy_1080p")
def test_ptp(stream, pcap_capture, media_integrity):
    """The sessions run on the PTP clock of MTL. Not in the nightly, as the old cases."""
    stream(
        compliance=pcap_capture,
        integrity=media_integrity,
        enable_ptp=True,
        test_time=90,
    )


# ---- RTCP: a sender keeps its packets, and sends lost ones again ----

RTCP_RING_SIZE = 1024  # ST_TX_VIDEO_RTCP_RING_SIZE


@nightly
@pytest.mark.tx_side
@media(yuv_files_422rfc10, "ParkJoy_1080p")
@pytest.mark.parametrize("nacks", ["stock", "crafted"])
def test_rtcp(stream, hosts, media_integrity, test_time, nacks):
    """Over kernel:lo, a sender counts no NACK, or survives crafted ones.

    ``crafted``: another process sends NACKs with errors to the RTCP port. The sender
    must count them, drop those with errors, and not send more than its ring for each.
    """
    port = UNIVERSAL_PARAMS["port"]
    injector = None
    if nacks == "crafted":
        injector = start_rtcp_nack_injector(
            next(iter(hosts.values())), "127.0.0.1", port + 1, duration=test_time
        )
    try:
        app = stream(
            integrity=media_integrity,
            nic_port_list=["kernel:lo", "kernel:lo"],
            test_mode="kernel",
            port=port,
            enable_rtcp=True,
        )
    finally:
        if injector:
            injector.wait(timeout=60)

    stats = app.rtcp_tx_stats()
    assert stats and stats["rtp_sent"] > 0, f"RTCP did not start: {stats}"
    if nacks == "stock":
        # kernel:lo loses no packet.
        assert not stats["nack_recv"] and not stats["retransmit_succ"], stats
        assert not stats["nack_drop_invalid"], stats
    else:
        assert stats["nack_recv"] > 0 and stats["nack_drop_invalid"] > 0, stats
        assert stats["retransmit_succ"] <= stats["nack_recv"] * RTCP_RING_SIZE, stats
