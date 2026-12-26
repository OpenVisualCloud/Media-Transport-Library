# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
"""How a capacity sweep picks the session counts that it runs."""

import logging
from types import SimpleNamespace

import pytest
from common import generate_report
from mtl_engine.media_files import yuv_files_422rfc10
from tests.dual.performance import test_vf_perf_dualhost as perf


def _host(name, speeds):
    """A host whose two ports link at *speeds* Mb/s, as an account without sudo sees."""
    pfs = ["0000:15:00.0", "0000:15:00.1"]

    def execute_command(command, **_):
        assert "sudo" not in command
        out = "".join(f"{v}\n" for pf, v in zip(pfs, speeds) if pf in command)
        return SimpleNamespace(stdout=out, return_code=0)

    return SimpleNamespace(
        name=name,
        vfs=["0000:15:01.0"],
        vfs_r=["0000:15:11.0"],
        network_interfaces=[
            SimpleNamespace(pci_address=SimpleNamespace(lspci=pf)) for pf in pfs
        ],
        connection=SimpleNamespace(execute_command=execute_command),
    )


G100 = (100_000, 100_000)


@pytest.fixture
def sweep(monkeypatch):
    """Run a sweep of an SUT that carries *most* sessions, on links of *sut* and
    *companion* Mb/s; return the session counts that it ran."""

    def run(most, sut=G100, companion=G100, asset="ParkJoy_1080p", fps=59, **kwargs):
        ran = []

        def iteration(num_sessions, sch_session_quota, **_):
            ran.append(num_sessions)
            run.quota = sch_session_quota
            passed = num_sessions <= most
            return passed, num_sessions, "", {}, {0: 1} if passed else {}

        monkeypatch.setattr(perf, "_run_iteration", iteration)
        perf._run_session_sweep(
            **{"direction": "tx", "redundant": False, "single_core": True, **kwargs},
            fps=fps,
            media_file=(yuv_files_422rfc10[f"{asset}_24frames"], "clip"),
            use_dma=False,
            hosts={"a": _host("a", sut), "b": _host("b", companion)},
            mtl_path="",
            test_time=1,
        )
        return ran

    monkeypatch.setattr(perf.time, "sleep", lambda _: None)
    monkeypatch.setattr(perf, "is_host_sut", lambda host: host.name == "a")
    monkeypatch.setattr(perf, "get_host_mtl_path", lambda *_, **__: "")
    for name in (
        "_check_perf_source_size",
        "kill_stale_processes",
        "reset_vfio_bindings",
        "ensure_vfio_bound",
    ):
        monkeypatch.setattr(perf, name, lambda *_: False)
    return run


def test_a_link_that_is_full_takes_one_run(sweep):
    assert sweep(most=36) == [36]


@pytest.mark.parametrize("most", range(1, 36))
def test_below_a_full_link_the_search_finds_the_most_sessions(sweep, most):
    ran = sweep(most)

    assert ran[0] == 36
    assert max(n for n in ran if n <= most) == most
    assert most + 1 in ran
    assert len(ran) <= 7


@pytest.mark.parametrize(
    "links, video, first",
    [
        ({}, {"asset": "ParkJoy_4K"}, 9),
        ({}, {"asset": "Penguin_8K"}, 2),
        ({}, {"fps": 25}, perf.MAX_SESSIONS),
        ({"sut": (25_000, 25_000)}, {}, 9),
        ({"companion": (25_000, 100_000)}, {}, 9),
        ({"sut": (100_000, 25_000)}, {"redundant": True}, 9),
        ({"sut": (100_000, 25_000)}, {}, 36),  # port 1 carries nothing
        ({"sut": ("", "")}, {}, perf.MAX_SESSIONS),  # speed not read
    ],
)
def test_the_first_run_fills_the_slowest_link(sweep, links, video, first):
    assert sweep(most=64, **links, **video) == [first]


@pytest.mark.parametrize(
    "most, fps, limited", [(36, 59, True), (35, 59, False), (64, 25, False)]
)
def test_the_report_tells_the_limit_of_the_link_from_that_of_mtl(
    sweep, tmp_path, most, fps, limited
):
    log = tmp_path / "2026-12-23T02-00-58" / "tests" / "case.log"
    log.parent.mkdir(parents=True)
    handler = logging.FileHandler(log)
    perf.logger.addHandler(handler)
    level = perf.logger.level
    perf.logger.setLevel(logging.INFO)
    try:
        sweep(most, fps=fps)
    finally:
        perf.logger.removeHandler(handler)
        perf.logger.setLevel(level)

    tests, _, hosts = generate_report.scan_logs(str(tmp_path))

    assert [(t.max_sessions, t.limited_by_link) for t in tests] == [(most, limited)]
    page = generate_report._generate_html(tests, {}, hosts)
    assert ("limited by the link" in page) is limited


def test_a_fixed_run_packs_as_the_first_run_of_a_sweep(sweep):
    assert sweep(most=36, num_sessions=20, single_core=False) == [20]
    assert sweep.quota == perf.SCH_SESSION_QUOTA_PHASE1_MC
    sweep(most=36, num_sessions=20, single_core=False, sch_quota=18)
    assert sweep.quota == 18


def test_a_dma_run_with_no_dma_channel_is_no_result():
    refused = [
        f"MTL: rv_init_dma({i}), fail, can not request dma dev" for i in range(4)
    ]
    assert perf._no_dma_channel(refused, 4)
    assert not perf._no_dma_channel(refused, 5)  # one session has a channel
    assert not perf._no_dma_channel([], 4)
