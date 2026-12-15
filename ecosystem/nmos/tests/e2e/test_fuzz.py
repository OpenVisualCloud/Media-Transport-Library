# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
"""A short run of the fuzzer (nmos_fuzz.py) against the ASan node, with a fixed seed:
schema-aware and malformed JSON, SDP, malformed request heads, IS-04 GETs and
concurrent activations of one resource. After every 10 cases the node must answer, be
registered and have no sanitizer report; after each race case and at the end /active
must match the last plan that the node logged for MTL, and the node must exit clean.
Longer runs are a tool, see nmos_fuzz.py."""

import re

import nmos_fuzz
import pytest
from nmos_e2e import NODES, REGISTRY, wait_for

SEED = 20261214
CASES = 400
# Answers that the checks of nmos_fuzz flag and that the node gives: 500 to a
# transport_file with data but no type; from the listener, 400 without a body to a
# request line or header that it cannot parse, and 431 without a body to a request line
# and headers over 64 KiB (patches/cpprestsdk)
KNOWN = re.compile(
    r"^500 Transport file error - type is required$"
    r"|^400 with a body that is not a JSON error$"
    r"|^431 with a body that is not a JSON error$"
)


@pytest.fixture(scope="module")
def dut(compose, nmos, run_dir):
    compose.start("dut")
    assert wait_for(lambda: nmos.in_registry("nodes", "nmos-dut"), 30)
    # the IS-05 v1.1 schemas of the AMWA cache in the image
    compose.exec(
        "dut",
        "sh",
        "-c",
        "rm -rf /run/nmos/is-05 && mkdir /run/nmos/is-05 && git -C "
        "/opt/nmos-testing/cache/is-05 archive origin/v1.1.x APIs/schemas | "
        "tar -x -C /run/nmos/is-05",
    )
    yield compose
    compose.stop("dut")


def test_fuzz(dut, run_dir):
    node = nmos_fuzz.Node(
        NODES["dut"],
        REGISTRY.split("/x-nmos/")[0],
        run_dir / "dut.log",
        run_dir / "dut.json",
    )
    schemas = run_dir / "is-05" / "APIs" / "schemas"

    s = nmos_fuzz.run(node, SEED, cases=CASES, schemas=schemas, log=lambda _: None)

    assert s["problems"] == [], s["sanitizer"][:1]
    assert s["consistency"] == []
    unknown = [a for a in s["anomalies"] if not KNOWN.match(str(a["what"]))]
    assert unknown == []
    assert s["cases"] == CASES


def test_dut_exits_clean(dut):
    dut.stop_clean("dut")
