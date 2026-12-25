# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation
"""ST20p pacing implementations across their load-dependent arithmetic.

Every case asserts the resolved pacing way because auto pacing can fall back
to TSC without failing the session. FFmpeg cannot select this parameter.
"""

import pytest
from common.nicctl import InterfaceSetup
from mtl_engine import ip_pools
from mtl_engine.media_files import parse_fps_to_pformat, yuv_files
from tests.xfail import known_timing_issue

pytestmark = [pytest.mark.verified, pytest.mark.nightly, pytest.mark.tx_side]

# LS is excluded from the load sweep: both SD assets are interlaced, so it
# would confound field handling with load, and tv_pacing_train() rejects SD for
# RL regardless. test_st20p_pacing_way_sd_downgrade covers it directly.
LOAD_KEYS = ("i720p59", "i1080p59", "i2160p59", "i2160p119", "i4320p29")
CORE_KEYS = ("i1080p59", "i2160p59", "i2160p119")
# Ways reachable on a VF.
VF_PACING_WAYS = [
    pytest.param("rl", id="rl"),
    pytest.param("tsc", id="tsc"),
    pytest.param(
        "tsn",
        marks=pytest.mark.skip(
            reason="tsn launch-time pacing requires a PF; VF has no HW PHC"
        ),
        id="tsn",
    ),
]
# TSC pacing sends every overdue packet at once after a TX scheduler stall, which
# breaks ST 2110-21; its LIST-judged rows run in a CPU partition, failing without one.
TSC_PACING_WAYS = ("tsc", "tsc_narrow")


def _tick_issue(host, pacing_way, pcap_capture):
    """Return the known issue of a LIST-judged TSC case on a host with no nohz_full.

    The timer tick then stops the TX scheduler for up to 30 us each 100 ms.
    """
    if pacing_way not in TSC_PACING_WAYS or not pcap_capture.enabled:
        return None
    nohz_full = host.connection.execute_command(
        "cat /sys/devices/system/cpu/nohz_full", expected_return_codes=None
    ).stdout
    # The kernel prints "(null)" for an empty list.
    if any(char.isdigit() for char in nohz_full):
        return None
    return "XFAIL: SDBQ-4623 - the timer tick stalls TSC pacing"


@pytest.mark.parametrize(
    "application",
    [
        "rxtxapp",
        pytest.param(
            "ffmpeg",
            marks=pytest.mark.skip(
                reason="FFmpeg does not support pacing_way selection"
            ),
        ),
        pytest.param(
            "gstreamer",
            marks=pytest.mark.skip(
                reason="GStreamer does not support pacing_way selection"
            ),
        ),
    ],
)
@pytest.mark.parametrize("pacing_way", VF_PACING_WAYS)
@pytest.mark.parametrize(
    "media_file", [yuv_files[key] for key in LOAD_KEYS], indirect=True, ids=LOAD_KEYS
)
def test_st20p_pacing_way_load(
    application,
    app_factory,
    hosts,
    mtl_path,
    setup_interfaces: InterfaceSetup,
    test_time,
    pacing_way,
    pcap_capture,
    output_files,
    media_integrity,
    media_file,
    request,
):
    """Each pacing way across the load surface its arithmetic depends on."""
    media_info, media_path = media_file
    host = list(hosts.values())[0]
    # Only this load failed so far.
    issue = (
        _tick_issue(host, pacing_way, pcap_capture)
        if media_info["height"] == 1080
        else None
    )
    config_params = dict(
        session_type="st20p",
        nic_port_list=setup_interfaces.get_interfaces_list_single("VF"),
        source_ip=ip_pools.tx[0],
        destination_ip=ip_pools.rx[0],
        port=20000,
        test_mode="multicast",
        input_file=media_path,
        output_file=output_files.register(f"{media_path}.out"),
        width=media_info["width"],
        height=media_info["height"],
        framerate=parse_fps_to_pformat(media_info["fps"]),
        transport_format=media_info["format"],
        pixel_format=media_info["file_format"],
        pacing_way=pacing_way,
        cpu_isolation=(
            "require"
            if pacing_way in TSC_PACING_WAYS and pcap_capture.enabled
            else None
        ),
        test_time=test_time,
    )
    app = app_factory(application)
    app.create_command(**config_params)
    with known_timing_issue(issue, request):
        app.execute_test(
            build=mtl_path,
            test_time=test_time,
            host=host,
            compliance=pcap_capture,
            integrity=media_integrity,
        )
    app.assert_pacing_way(pacing_way)


@pytest.mark.parametrize("application", ["rxtxapp"])
@pytest.mark.parametrize(
    "media_file", [yuv_files[key] for key in CORE_KEYS], indirect=True, ids=CORE_KEYS
)
def test_st20p_pacing_way_auto(
    application,
    app_factory,
    hosts,
    mtl_path,
    setup_interfaces: InterfaceSetup,
    test_time,
    pcap_capture,
    output_files,
    media_integrity,
    media_file,
):
    """The default must resolve to RL rather than silently fall back to TSC."""
    media_info, media_path = media_file
    host = list(hosts.values())[0]
    config_params = dict(
        session_type="st20p",
        nic_port_list=setup_interfaces.get_interfaces_list_single("VF"),
        source_ip=ip_pools.tx[0],
        destination_ip=ip_pools.rx[0],
        port=20000,
        test_mode="multicast",
        input_file=media_path,
        output_file=output_files.register(f"{media_path}.out"),
        width=media_info["width"],
        height=media_info["height"],
        framerate=parse_fps_to_pformat(media_info["fps"]),
        transport_format=media_info["format"],
        pixel_format=media_info["file_format"],
        pacing_way="auto",
        test_time=test_time,
    )
    app = app_factory(application)
    app.create_command(**config_params)
    app.execute_test(
        build=mtl_path,
        test_time=test_time,
        host=host,
        compliance=pcap_capture,
        integrity=media_integrity,
    )
    app.assert_pacing_way("rl")


def _skip_unless_function_pair(host) -> None:
    """Skip unless interfaces 0 and 1 are two functions of one PCI device, 0 the lower.

    TX then runs on 1, never the device's first function, which owns the PHC on
    CI's E810, E830 and E835, so the owner stays on ice.
    """
    nics = host.network_interfaces
    if len(nics) < 2:
        return  # get_mixed_interfaces_list_single skips
    low, high = nics[0].pci_address, nics[1].pci_address
    if (low.domain, low.bus, low.slot) != (high.domain, high.bus, high.slot) or (
        low.func >= high.func
    ):
        pytest.skip(
            f"interfaces 0 and 1 ({low.lspci}, {high.lspci}) are not two "
            "functions of one PCI device, 0 the lower"
        )


# PTP and TSN pacing require the hardware PHC exposed by a PF. The ptp mark puts
# the capture on the same timescale as the RTP timestamps; without it every
# packet_ts_vs_rtp_ts measure is off by the PTP-to-realtime offset.
#
# TX PF on the second function; RX VF and capture on the first, the PHC owner.
# Binding the owner to DPDK freezes the out-of-tree ice driver's cached PHC time
# on the other function, which then stamps the capture a multiple of 2^32 ns off.
@pytest.mark.ptp
@pytest.mark.sniff_interface_index(0)
@pytest.mark.parametrize("application", ["rxtxapp"])
@pytest.mark.parametrize(
    "pacing_way",
    [
        pytest.param("ptp", id="ptp"),
        pytest.param("tsn", marks=pytest.mark.requires_txpp, id="tsn"),
    ],
)
@pytest.mark.parametrize(
    "media_file", [yuv_files[key] for key in CORE_KEYS], indirect=True, ids=CORE_KEYS
)
def test_st20p_pacing_way_phc(
    application,
    app_factory,
    hosts,
    mtl_path,
    setup_interfaces: InterfaceSetup,
    pacing_way,
    pcap_capture,
    output_files,
    media_integrity,
    media_file,
):
    """PHC-paced ways, which require a PF."""
    media_info, media_path = media_file
    host = list(hosts.values())[0]
    _skip_unless_function_pair(host)
    config_params = dict(
        session_type="st20p",
        nic_port_list=setup_interfaces.get_mixed_interfaces_list_single(
            tx_interface_type="PF", rx_interface_type="VF", tx_index=1, rx_index=0
        ),
        source_ip=ip_pools.tx[0],
        destination_ip=ip_pools.rx[0],
        port=20000,
        test_mode="multicast",
        input_file=media_path,
        output_file=output_files.register(f"{media_path}.out"),
        width=media_info["width"],
        height=media_info["height"],
        framerate=parse_fps_to_pformat(media_info["fps"]),
        transport_format=media_info["format"],
        pixel_format=media_info["file_format"],
        pacing_way=pacing_way,
        enable_ptp=True,
        test_time=60,
    )
    # Allow the PF to relink and PTP to converge before capture.
    test_time = 60
    app = app_factory(application)
    app.create_command(**config_params)
    app.execute_test(
        build=mtl_path,
        test_time=test_time,
        host=host,
        compliance=pcap_capture,
        integrity=media_integrity,
    )
    app.assert_pacing_way(pacing_way)


@pytest.mark.requires_nic_family("e810")
@pytest.mark.parametrize("application", ["rxtxapp"])
@pytest.mark.parametrize(
    "media_file", [yuv_files["i1080p59"]], indirect=True, ids=["i1080p59"]
)
def test_st20p_pacing_way_tsn_rejected_without_txpp(
    application,
    app_factory,
    hosts,
    mtl_path,
    setup_interfaces: InterfaceSetup,
    output_files,
    media_file,
):
    """E810 has no TxPP engine, so mtl_init() must reject tsn outright rather
    than accept it and quietly pace some other way."""
    media_info, media_path = media_file
    host = list(hosts.values())[0]
    config_params = dict(
        session_type="st20p",
        nic_port_list=setup_interfaces.get_mixed_interfaces_list_single(
            tx_interface_type="PF", rx_interface_type="VF"
        ),
        source_ip=ip_pools.tx[0],
        destination_ip=ip_pools.rx[0],
        port=20000,
        test_mode="multicast",
        input_file=media_path,
        output_file=output_files.register(f"{media_path}.out"),
        width=media_info["width"],
        height=media_info["height"],
        framerate=parse_fps_to_pformat(media_info["fps"]),
        transport_format=media_info["format"],
        pixel_format=media_info["file_format"],
        pacing_way="tsn",
        enable_ptp=True,
        test_time=60,
    )
    app = app_factory(application)
    app.create_command(**config_params)
    app.execute_test(
        build=mtl_path,
        test_time=60,
        host=host,
        fail_on_error=False,
    )
    app.assert_tsn_unsupported()


@pytest.mark.parametrize("application", ["rxtxapp"])
# The vrx adjustment is computed per way -- -4 for RL, bulk=1 for tsc_narrow,
# -(bulk-1) otherwise (tv_init_pacing_pkts() in st_tx_video_pacing.c) -- and
# the shaping profile sets the budget that adjustment is spent against, so the
# two are genuinely coupled rather than independently sweepable.
@pytest.mark.parametrize(
    "pacing",
    [
        pytest.param("narrow", id="narrow"),
        pytest.param("wide", marks=pytest.mark.allow_wide_compliance, id="wide"),
        pytest.param("linear", id="linear"),
    ],
)
@pytest.mark.parametrize(
    "pacing_way",
    [
        pytest.param("rl", id="rl"),
        pytest.param("tsc", id="tsc"),
        pytest.param("tsc_narrow", id="tsc_narrow"),
    ],
)
@pytest.mark.parametrize(
    "media_file", [yuv_files["i2160p59"]], indirect=True, ids=["i2160p59"]
)
def test_st20p_pacing_way_x_pacing(
    application,
    app_factory,
    hosts,
    mtl_path,
    setup_interfaces: InterfaceSetup,
    test_time,
    pacing_way,
    pacing,
    pcap_capture,
    output_files,
    media_integrity,
    media_file,
    request,
):
    """Pacing way against shaping profile, at the load where the budget bites."""
    media_info, media_path = media_file
    host = list(hosts.values())[0]
    # The wide limits leave room for the stall.
    issue = _tick_issue(host, pacing_way, pcap_capture) if pacing != "wide" else None
    config_params = dict(
        session_type="st20p",
        nic_port_list=setup_interfaces.get_interfaces_list_single("VF"),
        source_ip=ip_pools.tx[0],
        destination_ip=ip_pools.rx[0],
        port=20000,
        test_mode="multicast",
        input_file=media_path,
        output_file=output_files.register(f"{media_path}.out"),
        width=media_info["width"],
        height=media_info["height"],
        framerate=parse_fps_to_pformat(media_info["fps"]),
        transport_format=media_info["format"],
        pixel_format=media_info["file_format"],
        pacing_way=pacing_way,
        pacing=pacing,
        cpu_isolation=(
            "require"
            if pacing_way in TSC_PACING_WAYS and pcap_capture.enabled
            else None
        ),
        test_time=test_time,
    )
    app = app_factory(application)
    app.create_command(**config_params)
    with known_timing_issue(issue, request):
        app.execute_test(
            build=mtl_path,
            test_time=test_time,
            host=host,
            compliance=pcap_capture,
            integrity=media_integrity,
        )
    app.assert_pacing_way(pacing_way)


@pytest.mark.allow_wide_compliance
@pytest.mark.parametrize("application", ["rxtxapp"])
@pytest.mark.parametrize(
    "media_file", [yuv_files["i576i50"]], indirect=True, ids=["i576i50"]
)
def test_st20p_pacing_way_sd_downgrade(
    application,
    app_factory,
    hosts,
    mtl_path,
    setup_interfaces: InterfaceSetup,
    test_time,
    pcap_capture,
    output_files,
    media_integrity,
    media_file,
):
    """SD under auto must report its RL-to-TSC fallback and preserve content.

    Auto picks RL on a VF and falls back as RL training rejects SD; an explicit
    rl request fails to create the session instead.
    """
    media_info, media_path = media_file
    host = list(hosts.values())[0]
    config_params = dict(
        session_type="st20p",
        nic_port_list=setup_interfaces.get_interfaces_list_single("VF"),
        source_ip=ip_pools.tx[0],
        destination_ip=ip_pools.rx[0],
        port=20000,
        test_mode="multicast",
        input_file=media_path,
        output_file=output_files.register(f"{media_path}.out"),
        width=media_info["width"],
        height=media_info["height"],
        framerate=parse_fps_to_pformat(media_info["fps"]),
        transport_format=media_info["format"],
        pixel_format=media_info["file_format"],
        pacing_way="auto",
        interlaced=True,
        test_time=test_time,
    )
    app = app_factory(application)
    app.create_command(**config_params)
    run_ok = app.execute_test(
        build=mtl_path,
        test_time=test_time,
        host=host,
        compliance=pcap_capture,
        integrity=media_integrity,
        fail_on_error=False,
    )
    app.assert_pacing_way("tsc")
    assert run_ok, "SD fallback failed compliance or integrity validation"
