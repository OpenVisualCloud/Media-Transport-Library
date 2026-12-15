# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
"""AMWA nmos-testing against the dut node (ASan build): each suite gives the results
of ../env/amwa_expected.json, no more and no fewer passes."""

import json
from collections import Counter

import pytest
from conftest import ENV_DIR

EXPECTED = json.loads((ENV_DIR / "amwa_expected.json").read_text())
# states that say nothing about the node
NEUTRAL = {"Pass", "Not Applicable", "Test Disabled", "Manual"}


def check(results, want):
    """the results of a suite are those of want: the same states other than NEUTRAL,
    and as many passes"""
    states = Counter(r["state"] for r in results)
    not_passed = {r["name"]: r["state"] for r in results if r["state"] not in NEUTRAL}
    expected = {name: e["state"] for name, e in want["not_passed"].items()}
    assert not_passed == expected, {
        n: r.get("detail")
        for n, r in ((r["name"], r) for r in results)
        if n in not_passed
    }
    assert states["Pass"] == want["pass"], dict(states)


@pytest.fixture(scope="module")
def dut(compose):
    compose.start("dut")
    compose("up", "-d", "amwa")
    yield compose
    compose.stop("dut", "amwa")


@pytest.mark.parametrize("suite", sorted(EXPECTED))
def test_suite(dut, run_dir, suite):
    want = EXPECTED[suite]
    out = f"/run/nmos/amwa/{suite}.json"
    result = run_dir / "amwa" / f"{suite}.json"
    result.unlink(missing_ok=True)  # NMOS_RUN may hold the results of a run before
    run = dut.exec(
        "amwa",
        "./venv/bin/python",
        "nmos-test.py",
        "suite",
        suite,
        *want["args"],
        "--output",
        out,
        check=False,
    )
    (run_dir / "amwa" / f"{suite}.stdout").write_text(run.stdout + run.stderr)
    assert result.exists(), (run.stdout + run.stderr)[-4000:]
    check(json.loads(result.read_text())["results"], want)


def test_dut_exits_clean(dut):
    dut.stop_clean("dut")
