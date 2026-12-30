# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation

import logging
import shlex

import pytest
from mfd_common_libs.log_levels import TEST_FAIL
from pytest_check import check

from .const import TESTCMD_LVL
from .stash import set_result_note

logger = logging.getLogger(__name__)


def is_process_running(process):
    logger.debug(f"Checking if process is running: {process}")
    if hasattr(process, "running") and callable(getattr(process, "running")):
        try:
            result = process.running()
            logger.debug(f"process.running(): {result}")
            return result
        except Exception as e:
            logger.debug(f"Exception calling process.running(): {e}")
            return False
    return None


def run(
    command: str,
    cwd: str = None,
    testcmd: bool = False,
    timeout: int = 60,
    host=None,
    env: dict = None,
    background: bool = False,
) -> any:
    if testcmd:
        logger.log(level=TESTCMD_LVL, msg=f"Test command: {command}")
    else:
        logger.debug(f"Run command: {command}")

    process = host.connection.start_process(
        command,
        shell=True,
        stderr_to_stdout=True,
        cwd=cwd,
        env=env,
    )
    if not background:
        process.wait(timeout=timeout)
        logger.debug(f"RC: {process.return_code}")
    else:
        logger.debug("Process started in background mode.")
    return process


def log_fail(msg: str):
    logger.log(level=TEST_FAIL, msg=msg)

    with check:
        pytest.fail(msg)


def log_info(msg: str):
    logger.info(msg)


def log_warn(msg: str):
    logger.warning(msg)


def log_result_note(note: str):
    set_result_note(note)
    logger.info(f"Test result note: {note}")


# Canonical list of MTL-related process names that may be left over
# after a crash or timeout.  Mirrors the cleanup task of Taskfile.yml.
#
# DPDK's rte_eal_init renames the process main thread to "<argv0>_main"
# via pthread_setname_np, truncated to TASK_COMM_LEN-1 = 15 chars. That
# rename becomes /proc/PID/comm, so `pkill -x RxTxApp` never matches a
# running RxTxApp. We expand each base name to also include the truncated
# DPDK comm alias; otherwise stale DPDK apps survive cleanup and
# subsequent `capture_stdout` reads block on still-open stdout pipes.
_MTL_APP_BASE_NAMES = [
    "RxTxApp",
    "KahawaiTest",
    "ffmpeg",
    "gst-launch-1.0",
    "gtest.sh",
]

# Linux TASK_COMM_LEN is 16; usable comm length is 15 chars.
_TASK_COMM_LEN = 15


def _dpdk_comm_alias(name: str) -> str:
    """Return the comm name DPDK applies after ``rte_eal_init``."""
    return (name + "_main")[:_TASK_COMM_LEN]


# Flat list: each base name plus its DPDK-renamed alias (deduplicated for
# names like "ffmpeg" / "gtest.sh" that don't go through rte_eal_init).
MTL_APP_NAMES = list(
    dict.fromkeys(
        n for base in _MTL_APP_BASE_NAMES for n in (base, _dpdk_comm_alias(base))
    )
)


def kill_stale_processes(*hosts, names: list[str] | None = None) -> None:
    """Kill leftover MTL-related processes on the given hosts.

    Uses a graceful signal ladder (SIGINT → SIGTERM → SIGKILL) so DPDK
    applications get a chance to run ``rte_eal_cleanup()`` and release
    their VFIO group fd. Going straight to SIGKILL leaves the kernel-side
    VFIO refcount non-zero and causes the next ``nicctl disable_vf`` call
    to block forever in ``vfio_unregister_group_dev``.

    Args:
        *hosts: One or more host objects with ``connection.execute_command``.
        names:  Process names to kill.  Defaults to :data:`MTL_APP_NAMES`.
    """
    targets = names or MTL_APP_NAMES
    # Use exact process name matching (-x) to avoid killing unrelated
    # processes (e.g., pytest whose test path contains "ffmpeg").
    kill_cmds = []
    for sig in ("INT", "TERM", "KILL"):
        for name in targets:
            kill_cmds.append(f"pkill -{sig} -x {name}")
        kill_cmds.append("sleep 1")
    cmd = "; ".join(kill_cmds) + "; true"
    for host in hosts:
        try:
            host.connection.execute_command(cmd, shell=True, timeout=20)
        except Exception:
            pass


LOG_PART = 1 << 20  # bytes of a log in one SSH command


def read_remote_log(host, log_path: str, **kwargs) -> list:
    """Read a log file from a remote host and return its lines.

    In parts: mfd_connect reads the output of a command only after its end, and a command
    with more output than the SSH window, 2 MiB, waits for that forever."""

    def run(command: str) -> str:
        result = host.connection.execute_command(command, shell=True, **kwargs)
        return result.stdout or ""

    try:
        size = int(run(f"wc -c < {log_path}"))
        parts = [
            run(f"tail -c +{start + 1} {log_path} | head -c {LOG_PART}")
            for start in range(0, size, LOG_PART)
        ]
        return "".join(parts).splitlines()
    except Exception:
        return []


def sh(host, script: str, check: bool = True) -> str:
    """Run *script* on *host* and return its output."""
    res = host.connection.execute_command(
        f"bash -c {shlex.quote(script)}",
        shell=True,
        stderr_to_stdout=True,
        expected_return_codes=None,
    )
    if check and res.return_code != 0:
        raise RuntimeError(
            f"{host.name}: rc {res.return_code} from {script[:200]!r}: {res.stdout}"
        )
    return res.stdout or ""
