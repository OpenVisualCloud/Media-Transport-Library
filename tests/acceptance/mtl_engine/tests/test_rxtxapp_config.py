# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation

import pytest
from mtl_engine import ip_pools
from mtl_engine.rxtxapp import RxTxApp

PAYLOAD = "/mnt/ramdisk/media/payload.txt"


def _config(**params) -> dict:
    if not ip_pools.tx:
        ip_pools.init(1)
    app = RxTxApp(app_path="/unused")
    app.set_params(
        nic_port_list=["0000:00:01.0", "0000:00:01.1"],
        test_mode="unicast",
        **params,
    )
    return app._create_rxtxapp_config_dict()


def test_fast_metadata_is_an_st40p_session_opt_in():
    config = _config(
        session_type="st40p",
        fast_metadata=True,
        fastmetadata_data_item_type=0x3FFFFF,
        fastmetadata_k_bit=1,
        framerate="p50",
        input_file=PAYLOAD,
        payload_type=120,
    )

    tx = config["tx_sessions"][0]["st40p"][0]
    rx = config["rx_sessions"][0]["st40p"][0]
    for session in (tx, rx):
        assert session["fast_metadata"] is True
        assert session["fastmetadata_data_item_type"] == 0x3FFFFF
        assert session["fastmetadata_k_bit"] == 1
        assert session["payload_type"] == 120
        assert session["fps"] == "p50"
        # TX sends the file, RX compares every data item against it.
        assert session["st40p_url"] == PAYLOAD
    assert all("fastmetadata" not in group for group in config["tx_sessions"])
    assert all("fastmetadata" not in group for group in config["rx_sessions"])


def test_fast_metadata_on_an_ancillary_session_is_refused():
    with pytest.raises(ValueError, match="fast_metadata needs session_type st40p"):
        _config(session_type="ancillary", fast_metadata=True, ancillary_url=PAYLOAD)


def test_plain_st40p_session_carries_no_fast_metadata_keys():
    config = _config(session_type="st40p", input_file=PAYLOAD)

    tx = config["tx_sessions"][0]["st40p"][0]
    rx = config["rx_sessions"][0]["st40p"][0]
    for session in (tx, rx):
        assert not any(
            key.startswith(("fast_metadata", "fastmetadata")) for key in session
        )
    assert "st40p_url" not in rx


FMD_RX_OK = (
    "app_rx_st40p_result(0), OK, fps 59.940060, 1797 frames received, "
    "seq_discont 0, marker_missing 0, seq_lost 0, 0 invalid, max gap 16.712 ms"
)


def _fmd_run(output: str, return_code) -> RxTxApp:
    if not ip_pools.tx:
        ip_pools.init(1)
    app = RxTxApp(app_path="/unused")
    app.create_command(
        session_type="st40p",
        fast_metadata=True,
        nic_port_list=["0000:00:01.0", "0000:00:01.1"],
        input_file=PAYLOAD,
        framerate="p59",
        payload_type=115,
    )
    app.last_output = output
    app.last_return_code = return_code
    return app


def test_fast_metadata_rx_ok_result_passes():
    assert _fmd_run(FMD_RX_OK, 0).validate_results(fail_on_error=False)


@pytest.mark.parametrize(
    "output, return_code",
    [
        (FMD_RX_OK.replace(", OK,", ", FAILED,").replace(" 0 inv", " 3 inv"), 0),
        (FMD_RX_OK.replace(", OK,", ", FAILED,"), 251),
        ("app_rx_st40p_result(0), no valid frame, 1797 rejected as invalid", 234),
        ("app_rx_st40p_frame_thread(0), stop", 0),
        ("app_rx_st40p_frame_thread(0), stop", None),
        (
            "tx_ancillary_ops_check, invalid fmd_dit 0x300000, 0x300000-0x3fefff is "
            "reserved\nmain, st_app_tx_st40p_sessions_init fail -5",
            251,
        ),
    ],
    ids=[
        "failed_line",
        "failed_line_rc",
        "no_valid_frame",
        "no_result_line",
        "no_result_line_no_rc",
        "tx_create_refused",
    ],
)
def test_fast_metadata_broken_rx_run_fails(output, return_code):
    with pytest.raises(AssertionError):
        _fmd_run(output, return_code).validate_results(fail_on_error=False)


def test_fast_metadata_rx_result_must_show_the_fast_metadata_check():
    # The result line of an RxTxApp without st40p fast metadata (main before
    # this change): it ignores the fast_metadata keys and runs RFC 8331.
    rfc8331_ok = FMD_RX_OK.split(", 0 invalid")[0]
    with pytest.raises(AssertionError):
        _fmd_run(rfc8331_ok, 0).validate_results(fail_on_error=False)


def test_fast_metadata_rx_result_with_lost_data_items_fails():
    # RX resyncs after a lost item and stays OK while the rate is within 5%,
    # e.g. when the padded last item of each pass over the file is dropped.
    lossy_ok = FMD_RX_OK.replace("seq_discont 0", "seq_discont 27").replace(
        "seq_lost 0", "seq_lost 27"
    )
    with pytest.raises(AssertionError):
        _fmd_run(lossy_ok, 0).validate_results(fail_on_error=False)


def test_fast_metadata_rejection_markers_are_the_lib_errors():
    from pathlib import Path

    from tests.single.st40p import test_fast_metadata as cases

    source = (
        Path(__file__).resolve().parents[4] / "lib/src/st2110/st_tx_ancillary_session.c"
    ).read_text()
    assert f'0x%x, {cases.RESERVED_DIT_ERROR}\\n"' in source
    assert f"%u, {cases.STATIC_PAYLOAD_TYPE_ERROR}\\n" in source


def _streamer(application: str, **params):
    from mtl_engine.ffmpeg import FFmpeg
    from mtl_engine.gstreamer import GStreamer

    if not ip_pools.tx:
        ip_pools.init(1)
    app = GStreamer() if application == "gstreamer" else FFmpeg(app_path="/unused")
    app.create_command(
        nic_port_list=["0000:00:01.0", "0000:00:01.1"],
        input_file=PAYLOAD,
        framerate="p59",
        **params,
    )
    return app


FMD_PARAMS = dict(
    session_type="st40p",
    fast_metadata=True,
    fastmetadata_data_item_type=0x3FFFFF,
    fastmetadata_k_bit=1,
    payload_type=115,
)


def test_gstreamer_st40p_fast_metadata_command():
    app = _streamer("gstreamer", **FMD_PARAMS)
    tx = app._tx_stages[-1]
    assert "tx-fast-metadata=true max-combined-udw-size=1024" in tx
    assert "tx-fmd-dit=4194303 tx-fmd-k-bit=1" in tx
    assert "tx-did" not in tx and "payload-type=115" in tx
    assert "rx-fast-metadata=true" in app.command
    assert f"frame-info-path={app.params['output_file']}.info" in app.command


class _FileHost:
    """A host whose stat of the input gives `size`."""

    def __init__(self, size: int):
        res = type("Res", (), {"return_code": 0, "stdout": f"{size}\n"})
        self.connection = type("Conn", (), {"execute_command": lambda *a, **k: res})()


def test_gstreamer_st40p_fast_metadata_source_gives_one_item_per_buffer():
    app = _streamer("gstreamer", **FMD_PARAMS)
    # 65 items of at most 1024 B per copy; 10 s at 59.94 fps = 600 items.
    src = app._looping_source(_FileHost(64 * 1024 + 3), 10)
    copy = f"filesrc location={PAYLOAD} blocksize=1024 ! loop."
    assert src == " ".join([copy] * 10) + " concat name=loop"
    assert "multifilesrc" not in src


def test_ffmpeg_st40p_fast_metadata_command():
    app = _streamer("ffmpeg", **FMD_PARAMS)
    tx = app._tx_commands[0]
    assert "-stream_loop -1 -f u8 -ar 10240 -ac 1 -i " + PAYLOAD in tx
    assert "-fast_metadata 1 -fmd_dit 4194303 -fmd_k_bit 1 -f mtl_st40p -" in tx
    assert "-did" not in tx and "-payload_type 115" in tx
    assert "-fast_metadata 1 -frame_info_path {info}" in app.command
    assert "-f mtl_st40p -i k -map 0 -c copy -f data {out0}" in app.command


@pytest.mark.parametrize(
    "application, ids",
    [("ffmpeg", "-did 67 -sdid 2"), ("gstreamer", "tx-did=67 tx-sdid=2")],
)
def test_plain_st40p_streamer_command_carries_no_fast_metadata(application, ids):
    app = _streamer(application, session_type="st40p")
    tx = app._tx_stages[-1] if application == "gstreamer" else app._tx_commands[0]
    assert ids in tx
    for cmd in (tx, app.command):
        assert "fast" not in cmd and "fmd" not in cmd


@pytest.mark.parametrize("application", ["ffmpeg", "gstreamer"])
def test_streamer_refuses_fast_metadata_outside_st40p(application):
    with pytest.raises(ValueError, match="fast_metadata needs"):
        _streamer(application, session_type="st30p", fast_metadata=True)


def test_rxtxapp_stdout_is_line_buffered():
    # A pipe makes stdout of RxTxApp block buffered, and the unbuffered lib log
    # then splits a result line in two at a 4 KiB flush.
    app = _fmd_run("", 0)
    assert app.command.startswith("stdbuf -oL /unused/RxTxApp --config_file ")


def _multi_run(output: str) -> RxTxApp:
    """One RxTxApp run: 2 fast metadata st40p sessions, one with 2 replicas,
    and one RFC 8331 st40p session."""
    if not ip_pools.tx:
        ip_pools.init(1)
    app = RxTxApp(app_path="/unused")
    fmd = dict(session_type="st40p", fast_metadata=True, input_file=PAYLOAD)
    app.create_command(
        nic_port_list=["0000:00:01.0", "0000:00:01.1"],
        test_mode="multicast",
        sessions=[
            {**fmd, "port": 41000},
            {**fmd, "port": 41100, "replicas": 2},
            {"session_type": "st40p", "input_file": PAYLOAD, "port": 42000},
        ],
    )
    app.last_output, app.last_return_code = output, 0
    return app


ANC_RX_OK = "app_rx_st40p_result(3), OK, fps 59.94, 1797 frames received, seq_discont 0"


def _fmd_ok(index: int) -> str:
    return FMD_RX_OK.replace("result(0)", f"result({index})")


def test_rx_check_counts_each_session_of_a_type_by_its_index():
    lines = [_fmd_ok(0), _fmd_ok(1), _fmd_ok(2), ANC_RX_OK]
    assert _multi_run("\n".join(lines)).validate_results(fail_on_error=False)


@pytest.mark.parametrize(
    "lines",
    [
        [_fmd_ok(0), _fmd_ok(1), ANC_RX_OK],
        [_fmd_ok(0), _fmd_ok(1), ANC_RX_OK.replace("(3)", "(2)"), ANC_RX_OK],
    ],
    ids=["one_replica_missing", "fmd_session_without_the_fmd_check"],
)
def test_rx_check_needs_each_session_and_the_check_of_its_kind(lines):
    with pytest.raises(AssertionError):
        _multi_run("\n".join(lines)).validate_results(fail_on_error=False)


def test_fast_metadata_streams_are_each_replica_of_each_session():
    app = _multi_run("")
    group = ip_pools.rx_multicast[0]
    assert app.capture_intent().fast_metadata_streams == (
        f"{group}:41000",
        f"{group}:41100",
        f"{group}:41102",
    )


def test_rx_frames_received_reads_each_ok_result():
    app = _multi_run("\n".join([_fmd_ok(0), FMD_RX_OK.replace(", OK,", ", FAILED,")]))
    assert app.rx_frames_received("st40p") == [1797]


def test_gstreamer_cuts_data_items_of_the_size_set():
    app = _streamer("gstreamer", **FMD_PARAMS, fastmetadata_item_bytes=1436)
    assert "max-combined-udw-size=1436 " in app._tx_stages[-1]


@pytest.mark.parametrize("application", ["rxtxapp", "ffmpeg"])
def test_fixed_size_data_item_apps_refuse_another_size(application):
    with pytest.raises(ValueError, match="1024-byte data items"):
        if application == "rxtxapp":
            _config(**FMD_PARAMS, input_file=PAYLOAD, fastmetadata_item_bytes=1436)
        else:
            _streamer("ffmpeg", **FMD_PARAMS, fastmetadata_item_bytes=1436)


@pytest.mark.parametrize("size", [0, 1030, 1440])
def test_gstreamer_refuses_a_data_item_size_it_cannot_send(size):
    # A whole number of 32-bit words, and the 1436 bytes of a UDP size of 1460.
    with pytest.raises(ValueError, match="fastmetadata_item_bytes"):
        _streamer("gstreamer", **FMD_PARAMS, fastmetadata_item_bytes=size)


class _Capture:
    enabled = True


def test_fast_metadata_command_of_a_run_with_a_capture():
    from mtl_engine.pcap_compliance import NO_COMPLIANCE

    app = RxTxApp(app_path="/unused")
    nic = ["0000:00:01.0", "0000:00:01.1"]
    assert app.create_fast_metadata_command(10, NO_COMPLIANCE, nic_port_list=nic) == 10
    # The settle time of 12 s, 13 s of capture and its end 5 s before the run.
    assert app.create_fast_metadata_command(10, _Capture(), nic_port_list=nic) == 30
    session = app.config["tx_sessions"][0]["st40p"][0]
    assert session["fast_metadata"] and session["payload_type"] == 115
    assert session["fps"] == "p59" and app.params["test_mode"] == "multicast"


@pytest.mark.parametrize("test_time, capture_time", [(30, 13), (60, 43), (20, 10)])
def test_fast_metadata_capture_ends_before_the_run(test_time, capture_time):
    # The capture starts after the settle time of 12 s. It ends 5 s before the
    # run, so the stream lasts to the end of the capture and a streamer RX
    # never sees the TX stop, but it holds the 10 s that §7 needs.
    app = _fmd_run("", 0)
    app.params["test_time"] = test_time
    assert app.capture_intent().capture_time == capture_time


@pytest.mark.parametrize(
    "rx, test_time, capture_time", [(None, 35, 13), ("rxtxapp", 35, 13)]
)
def test_gstreamer_capture_ends_10_s_before_the_run(rx, test_time, capture_time):
    # SDBQ-4575: mtl_st40p_rx cannot stop while it waits for a frame, so its
    # TX still sends when the run stops it. An RxTxApp RX starts 5 s before
    # the TX, and the capture after the TX, so it needs the 5 s too.
    app = _streamer(
        "gstreamer", **FMD_PARAMS, rx_application=rx, tx_application=rx and "gstreamer"
    )
    app.params["test_time"] = test_time
    assert app.capture_intent().capture_time == capture_time
    assert app.fmd_test_time(10, _Capture()) == 35
    assert app.fmd_test_time(10, _Capture(), settle_time=20) == 43


def test_sparse_fast_metadata_keys_reach_rxtxapp():
    config = _config(
        **FMD_PARAMS,
        input_file=PAYLOAD,
        fastmetadata_keep_alive=True,
        fastmetadata_frame_every=60,
    )
    tx = config["tx_sessions"][0]["st40p"][0]
    rx = config["rx_sessions"][0]["st40p"][0]
    assert (tx["fastmetadata_keep_alive"], tx["fastmetadata_frame_every"]) == (True, 60)
    # RX needs the interval for its rate; keep-alive is a TX flag.
    assert rx["fastmetadata_frame_every"] == 60 and "fastmetadata_keep_alive" not in rx
    plain = _config(**FMD_PARAMS, input_file=PAYLOAD)["tx_sessions"][0]["st40p"][0]
    assert not any(
        k in plain for k in ("fastmetadata_keep_alive", "fastmetadata_frame_every")
    )


@pytest.mark.parametrize(
    "sparse", [{"fastmetadata_keep_alive": True}, {"fastmetadata_frame_every": 2}]
)
@pytest.mark.parametrize("application", ["ffmpeg", "gstreamer"])
def test_streamers_refuse_sparse_fast_metadata(application, sparse):
    with pytest.raises(ValueError, match="RxTxApp only"):
        _streamer(application, **FMD_PARAMS, **sparse)
