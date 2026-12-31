# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation
"""Ancillary data, ST 2110-40, through ``mtl_session.h``.

A receiver fails if a frame has no ANC packet, or if the checksum of one is wrong. No test
compares the data with what the sender sent.
"""

import pytest
from mtl_engine.media_files import anc_files

pytestmark = [pytest.mark.nightly, pytest.mark.tx_side]

all_rates = pytest.mark.parametrize(
    "media_file", anc_files.values(), ids=anc_files.keys(), indirect=True
)


@all_rates
def test_unicast(stream):
    """Each frame rate arrives."""
    stream(session_type="st40p", test_mode="unicast")


@all_rates
def test_multicast(stream, pcap_capture):
    """Each frame rate is compliant on the wire."""
    # The verdict needs many packets, and one frame has only one.
    stream(session_type="st40p", compliance=pcap_capture, test_time=90)
