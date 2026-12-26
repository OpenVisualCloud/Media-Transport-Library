# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
"""Which history a performance report compares with, and which runs change main's."""

import importlib.util
import json
import os
import shutil
import subprocess  # nosec B404 # runs reports.sh of this tree
import sys
from pathlib import Path

import pytest

SCRIPTS = Path(__file__).parents[4] / ".github" / "scripts"
NAME = "perf-history-sut-main"


def _artifact(number, **changes):
    """Artifact *number* as the API gives it, which names neither the workflow nor the
    event of its run; the higher, the newer."""
    run = {"id": number, "repository_id": 1, "head_repository_id": 1}
    run |= {"head_branch": "main"} | changes.pop("run", {})
    created = f"2026-12-{number:02}T00:00:00Z"
    return {"id": number, "expired": False, "created_at": created} | {
        "workflow_run": run,
        **changes,
    }


@pytest.fixture
def newest(monkeypatch):
    monkeypatch.setenv("GITHUB_API_URL", "https://api.invalid")
    monkeypatch.setenv("GITHUB_REPOSITORY", "owner/repo")
    monkeypatch.setenv("GITHUB_RUN_ID", "20")
    script = SCRIPTS / "ci" / "report" / "fetch-perf-history.py"
    spec = importlib.util.spec_from_file_location("fetch_perf_history", script)
    fetch = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(fetch)

    def run(artifacts, from_main=True):
        urls = []

        def get(url):
            urls.append(url)
            return json.dumps(
                {"artifacts": artifacts, "total_count": len(artifacts)}
            ).encode()

        monkeypatch.setattr(fetch, "_get", get)
        artifact = fetch._newest(fetch._artifacts(NAME), from_main)
        # By its name in the whole repository, so in the runs of each workflow.
        assert urls == [
            "https://api.invalid/repos/owner/repo/actions/artifacts"
            f"?name={NAME}&per_page=100&page=1"
        ]
        return artifact and artifact["id"]

    return run


def test_the_newest_history_wins_from_whichever_workflow(newest):
    artifacts = [_artifact(3), _artifact(5), _artifact(4)]
    assert newest(artifacts) == 5


@pytest.mark.parametrize(
    "changes",
    [
        {"expired": True},
        {"run": {"id": 20}},  # this run
        {"run": {"head_repository_id": 2}},  # a fork
        {"run": {"head_branch": "topic"}},
    ],
)
def test_a_history_that_main_did_not_write_is_not_taken(newest, changes):
    assert newest([_artifact(3), _artifact(9, **changes)]) == 3


def test_a_branch_history_comes_from_any_branch(newest):
    artifacts = [_artifact(3), _artifact(9, run={"head_branch": "topic"})]
    assert newest(artifacts, from_main=False) == 9


@pytest.fixture
def report_args(tmp_path):
    """The arguments that reports.sh gives to generate_report.py in a run of *env*."""
    for name in ("ci/report/reports.sh", "lib/mtl_acceptance_venv.sh"):
        copy = tmp_path / ".github" / "scripts" / name
        copy.parent.mkdir(parents=True)
        shutil.copy(SCRIPTS / name, copy)
    (tmp_path / "tests" / "acceptance" / "logs" / "performance").mkdir(parents=True)
    python = tmp_path / "venv" / "bin" / "python3"
    python.parent.mkdir(parents=True)
    python.write_text(
        f'#!/bin/sh\n[ "$1" = common/generate_report.py ] || exit 0\n'
        f'printf "%s\\n" "$@" >{tmp_path}/args\n'
    )
    python.chmod(0o755)

    def run(**env):
        env = {
            "PATH": os.environ["PATH"],
            "MTL_CI_VENV": str(tmp_path / "venv"),
            "RUNNER_NAME": "sut",
            "GITHUB_OUTPUT": str(tmp_path / "output"),
            "GITHUB_RUN_ID": "20",
            "GITHUB_SERVER_URL": "https://github.invalid",
            "GITHUB_REPOSITORY": "owner/repo",
            "GITHUB_REF": "refs/heads/main",
            "MTL_BRANCH": "main",
            "TEST_TIME": "120",
        } | env
        subprocess.run(
            ["bash", tmp_path / ".github/scripts/ci/report/reports.sh", "performance"],
            env=env,
            check=True,
            stdout=sys.stderr,
        )
        return (tmp_path / "args").read_text().splitlines()

    return run


# A nightly and a manual run give the same settings, so nothing tells them apart.
def test_a_run_of_main_with_the_default_settings_is_recorded(report_args):
    args = report_args()
    assert "--history-main-out" in args
    assert args[args.index("--settings") + 1] == "test_time=120"


@pytest.mark.parametrize(
    "env",
    [
        {"TEST_TIME": "60"},
        {"NUM_SESSIONS": "24"},
        {"SCH_QUOTA": "18"},
        {"SUT_APP_ARGS": "--nb_rx_desc 1024"},
        {"MTL_BRANCH": "topic"},
        {"GITHUB_REF": "refs/heads/topic"},  # the tests of a topic branch
    ],
)
def test_a_custom_run_is_not_recorded_in_the_history_of_main(report_args, env):
    args = report_args(**env)
    assert "--history-main-out" not in args
    assert ("--history-branch-out" in args) is ("MTL_BRANCH" in env)
