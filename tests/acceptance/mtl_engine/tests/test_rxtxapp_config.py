# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation

import pytest
from mtl_engine.rxtxapp import RxTxApp, require_isolated_lcores

PAYLOAD = "/mnt/ramdisk/media/payload.txt"


def _config(**params) -> dict:
    app = RxTxApp(app_path="/unused")
    app.set_params(
        nic_port_list=["0000:00:01.0", "0000:00:01.1"],
        test_mode="unicast",
        **params,
    )
    return app._create_rxtxapp_config_dict()


def test_fast_metadata_is_an_ancillary_session_opt_in():
    config = _config(
        session_type="ancillary",
        fast_metadata=True,
        fastmetadata_data_item_type=0x3FFFFF,
        fastmetadata_k_bit=1,
        type_mode="rtp",
        ancillary_fps="p50",
        ancillary_url=PAYLOAD,
        payload_type=120,
    )

    tx = config["tx_sessions"][0]["ancillary"][0]
    rx = config["rx_sessions"][0]["ancillary"][0]
    for session in (tx, rx):
        assert session["fast_metadata"] is True
        assert session["fastmetadata_data_item_type"] == 0x3FFFFF
        assert session["fastmetadata_k_bit"] == 1
        assert session["payload_type"] == 120
        # TX sends the file, RX compares every data item against it.
        assert session["ancillary_url"] == PAYLOAD
    assert tx["type"] == "rtp"
    assert tx["ancillary_fps"] == "p50"
    assert all("fastmetadata" not in group for group in config["tx_sessions"])
    assert all("fastmetadata" not in group for group in config["rx_sessions"])


def test_plain_ancillary_session_carries_no_fast_metadata_keys():
    config = _config(session_type="ancillary", ancillary_url=PAYLOAD)

    tx = config["tx_sessions"][0]["ancillary"][0]
    rx = config["rx_sessions"][0]["ancillary"][0]
    for session in (tx, rx):
        assert not any(
            key.startswith(("fast_metadata", "fastmetadata")) for key in session
        )
    assert "ancillary_url" not in rx


@pytest.mark.parametrize(
    "params, expected",
    [
        ({"output_file": "/mnt/ramdisk/media/out.yuv"}, "--rx_video_fb_cnt 8"),
        (
            {"output_file": "/mnt/ramdisk/media/out.yuv", "rx_video_fb_cnt": 4},
            "--rx_video_fb_cnt 4",
        ),
        ({}, None),
    ],
    ids=["file", "file-explicit", "no-file"],
)
def test_receiver_that_writes_a_file_gets_the_largest_frame_pool(params, expected):
    app = RxTxApp(app_path="/unused")
    app.set_params(
        session_type="st20p",
        nic_port_list=["0000:00:01.0", "0000:00:01.1"],
        test_mode="unicast",
        **params,
    )
    command, _ = app._create_command_and_config()

    assert command.count("--rx_video_fb_cnt") == (1 if expected else 0)
    assert expected is None or expected in command


class _Host:
    """A host that prints MTL_LCORE_ARGUMENT, isolated and nohz_full, one per line."""

    name = "host"

    def __init__(self, *lines):
        self.lines, self.connection = lines, self

    def execute_command(self, cmd, **_):
        return type("Result", (), {"stdout": "\n".join(self.lines) + "\n"})()


@pytest.mark.parametrize(
    "lines, why",
    [
        (("", "0-63", "0-63"), "MTL_LCORE_ARGUMENT"),
        (("(0-3)@4", "0-63", "0-63"), "MTL_LCORE_ARGUMENT"),
        (("53-55", "54-63", "50-63"), "CPU 53 .*/isolated"),
        (("54-58", "54-63", "54-57"), "CPU 58 .*/nohz_full"),
        (("54-58", "54-63", "(null)"), "CPU 54 .*/nohz_full"),
    ],
)
def test_cpu_isolation_fails_on_a_host_without_it(lines, why):
    with pytest.raises(pytest.fail.Exception, match=why):
        require_isolated_lcores(_Host(*lines))


def test_cpu_isolation_accepts_lcores_in_both_lists():
    require_isolated_lcores(_Host("54-55,118", "54-63,118-127", "54-63,118-127"))


def test_cpu_isolation_needs_no_root_and_no_wrapper():
    app = RxTxApp(app_path="/unused")
    app.set_params(cpu_isolation="require")
    assert app.add_timeout("RxTxApp", 30).startswith("timeout ")
