# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation

"""Two MTL builds or configurations side by side, each an isolated TX and RX instance.

The design, the isolation and the metrics are described in
doc/development/perf_compare.md. The perf_compare fixture gives the case its
mtl_engine.perf_compare.PerfCompare.
"""

import pytest
from mtl_engine.media_files import yuv_files_422rfc10, yuv_files_input_formats
from mtl_engine.perf_compare import CODECS

# The clip of each resolution: as on the wire, RFC 4175; with a codec the planar one its
# encoder takes, short, as RxTxApp copies the whole file into hugepages for each TX
# session: only 1080p has one, the 4K Penguin is 6 GB.
MEDIA = {
    "1080p": (
        yuv_files_422rfc10["ParkJoy_1080p_24frames"],
        yuv_files_input_formats["yuv422p10le"],
    ),
    "2160p": (yuv_files_422rfc10["ParkJoy_4K_24frames"], None),
    "4320p": (yuv_files_422rfc10["Penguin_8K_24frames"], None),
}


def pytest_generate_tests(metafunc):
    """Give media_file the clip of each resolution that MEDIA has for the codec."""
    if "media_file" in metafunc.fixturenames:
        coded = CODECS.get(metafunc.config.getoption("--perf_compare_codec"))
        metafunc.parametrize(
            "media_file",
            [planar if coded else raw for raw, planar in MEDIA.values()],
            indirect=True,
            ids=list(MEDIA),
        )


@pytest.mark.dual
@pytest.mark.perf_compare
@pytest.mark.parametrize(
    "fps", [25, 29, 50, 59], ids=["25fps", "29fps", "50fps", "59fps"]
)
def test_perf_compare(perf_compare, media_file, fps, test_time):
    """Run build A and build B at once, each a TX and an RX instance, and compare them;
    with --perf_compare_compliance, have EBU LIST judge every stream of each after.

    The rest of the workload comes from the --perf_compare_* options, which
    perf-compare.yml sets from its inputs: the builds, the sessions, the NICs, the
    codec, the pixel format, DMA and single core."""
    perf_compare.create_command(media_file=media_file, fps=fps, test_time=test_time)
    perf_compare.execute_test()
    perf_compare.validate_results()
