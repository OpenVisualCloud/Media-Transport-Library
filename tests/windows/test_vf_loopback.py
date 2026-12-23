# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation
"""Send and receive with RxTxApp between two VFs of one port, on this Windows host.

The suite of tests/acceptance controls a Linux host with SSH, sudo and nicctl.sh.
This file needs none of them: it runs RxTxApp.exe as the user of the job, on the
two VFs that NetUIO drives. MTL_TEST_PORTS="0000:01:00.0,0000:02:00.0" selects the
ports; without it, the test takes the first two VFs with NetUIO.
"""

import json
import os
import platform
import re
import subprocess
import sys
import zlib
from pathlib import Path

import pytest

pytestmark = pytest.mark.skipif(sys.platform != "win32", reason="Windows only")

APP = Path(__file__).parents[2] / "tests/tools/RxTxApp/build/RxTxApp.exe"
TEST_TIME = 20
# A group for each host: VMs on one card share its switch. When a second VF joins a
# group, the card changes the rule of that address, and the first VF loses some packets.
GROUP = "239.{}.{}.{}".format(*zlib.crc32(platform.node().encode()).to_bytes(4)[1:])
WIDTH, HEIGHT = 1920, 1080

# The PCI address of each present VF (8086:1889) with the driver NetUIO.
FIND_PORTS = r"""
$ProgressPreference = 'SilentlyContinue'
Get-PnpDevice -PresentOnly | Where-Object InstanceId -like 'PCI\VEN_8086&DEV_1889*' | ForEach-Object {
  $p = @{}
  Get-PnpDeviceProperty -InstanceId $_.InstanceId -KeyName DEVPKEY_Device_Service,
    DEVPKEY_Device_BusNumber, DEVPKEY_Device_Address | ForEach-Object { $p[$_.KeyName] = $_.Data }
  if ($p.DEVPKEY_Device_Service -eq 'netuio') {
    $a = $p.DEVPKEY_Device_Address
    '0000:{0:x2}:{1:x2}.{2:x}' -f $p.DEVPKEY_Device_BusNumber, ($a -shr 16), ($a -band 0xffff)
  }
}"""

VIDEO = {
    "start_port": 20000,
    "payload_type": 112,
    "width": WIDTH,
    "height": HEIGHT,
    "fps": "p59",
    "interlaced": False,
    "device": "AUTO",
    "pacing": "gap",
    "packing": "BPM",
    "transport_format": "YUV_422_10bit",
}
AUDIO = {
    "start_port": 30000,
    "payload_type": 111,
    "audio_format": "PCM24",
    "audio_channel": ["ST"],
    "audio_sampling": "48kHz",
    "audio_ptime": "1",
}
ANCILLARY = {
    "start_port": 40000,
    "payload_type": 113,
    "fps": "p59",
    "interlaced": False,
}


@pytest.fixture(scope="module")
def ports():
    names = os.environ.get("MTL_TEST_PORTS", "").replace(",", " ").split()
    if not names:
        names = sorted(
            subprocess.run(
                ["powershell", "-NoProfile", "-Command", FIND_PORTS],
                capture_output=True,
                text=True,
                check=True,
                timeout=120,
            ).stdout.split()
        )
    # Not a skip: a runner that lost its VFs must not give a green job.
    assert len(names) >= 2, f"the test needs two VFs with NetUIO, found {names}"
    return names[:2]


def random_10bit(count):
    data = bytearray(os.urandom(2 * count))
    data[1::2] = data[1::2].translate(bytes(i & 3 for i in range(256)))
    return data


@pytest.fixture(scope="module")
def media(tmp_path_factory):
    """Random video and audio, and a text for the ancillary data."""
    root = tmp_path_factory.mktemp("media")
    # Two frames of YUV422PLANAR10LE: 4 bytes for each pixel. One second of audio.
    # The 10-bit samples are 16-bit words with the 6 high bits at zero.
    samples = random_10bit(2 * WIDTH * HEIGHT * 2)
    (root / "video.yuv").write_bytes(samples)
    (root / "audio.pcm").write_bytes(os.urandom(48000 * 2 * 3))
    (root / "anc.txt").write_text("MTL ancillary data\n" * 20)
    return root


def sessions(media, kinds):
    tx, rx = {}, {}
    if "st20p" in kinds:
        url = (media / "video.yuv").as_posix()
        tx["st20p"] = [VIDEO | {"input_format": "YUV422PLANAR10LE", "st20p_url": url}]
        rx["st20p"] = [
            VIDEO | {"output_format": "YUV422PLANAR10LE", "measure_latency": False}
        ]
    if "st30p" in kinds:
        tx["st30p"] = [AUDIO | {"audio_url": (media / "audio.pcm").as_posix()}]
        rx["st30p"] = [AUDIO]
    if "st40p" in kinds:
        tx["st40p"] = [ANCILLARY | {"st40p_url": (media / "anc.txt").as_posix()}]
        rx["st40p"] = [ANCILLARY]
    for part in (tx, rx):
        for name, items in part.items():
            part[name] = [item | {"replicas": 1} for item in items]
    return tx, rx


@pytest.mark.parametrize(
    "kinds",
    [["st20p"], ["st30p"], ["st40p"], ["st20p", "st30p", "st40p"]],
    ids=lambda kinds: "+".join(kinds),
)
def test_vf_to_vf(ports, media, tmp_path, kinds):
    tx, rx = sessions(media, kinds)
    group = [GROUP]
    config = tmp_path / "config.json"
    config.write_text(
        json.dumps(
            {
                "interfaces": [
                    {"name": ports[0], "ip": "192.168.96.2"},
                    {"name": ports[1], "ip": "192.168.96.3"},
                ],
                "tx_sessions": [{"dip": group, "interface": [0], **tx}],
                "rx_sessions": [{"ip": group, "interface": [1], **rx}],
            }
        )
    )
    command = [APP, "--config_file", config.as_posix(), "--test_time", str(TEST_TIME)]
    # The ice driver of a Linux host can refuse flow rules to a VF. RSS needs none.
    command += ["--rss_mode", "l3_l4"]
    if lcores := os.environ.get("MTL_LCORES"):
        command += ["--lcores", lcores]
    result = subprocess.run(
        command,
        cwd=tmp_path,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=TEST_TIME + 90,
    )
    print(result.stdout)
    assert result.returncode == 0

    # RxTxApp also exits with 0 when the frame rate is wrong: read its verdict.
    for kind in kinds:
        verdict = re.findall(rf"app_rx_{kind}_result\(0\), (\w+), fps", result.stdout)
        assert verdict == ["OK"], f"{kind}: {verdict or 'no frame received'}"
    lost = re.findall(r"(?:unrecovered|frames_incomplete)=([1-9]\d*)", result.stdout)
    assert not lost, "packets are lost, see the reconciliation line of RxTxApp"
