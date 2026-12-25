# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
"""An account that owns its devices runs the suite with no sudo."""

import os
import subprocess  # nosec B404 # runs the commands of the engine with stub programs

from common.collect_platform_info import _collect_sw_configuration


class _ShellHost:
    """A host whose commands run in a local shell; ``log`` gets the stub calls."""

    name = "host"

    def __init__(self, tmp_path, root_runs=""):
        self.log = tmp_path / "log"
        self.log.touch()
        self.cmds = []
        stubs = {
            "sudo": f'echo "sudo $*" >>{self.log}',
            "pkill": f'echo "pkill $*" >>{self.log}',
            # pgrep -u 0 -x NAME: the processes that root runs
            "pgrep": f'[ "$4" = "{root_runs}" ]',
            "sleep": ":",
        }
        for name, body in stubs.items():
            stub = tmp_path / name
            stub.write_text(f"#!/bin/sh\n{body}\n")
            stub.chmod(0o755)
        self._env = {**os.environ, "PATH": f"{tmp_path}:{os.environ['PATH']}"}
        self.connection = self

    def execute_command(self, cmd, **_):
        self.cmds.append(cmd)
        res = subprocess.run(  # nosec B602 # the commands of the engine
            cmd, shell=True, env=self._env, capture_output=True, text=True, check=False
        )
        res.return_code = res.returncode
        return res

    def start_process(self, cmd, **_):
        self.cmds.append(cmd)
        return type("Process", (), {"running": True, "pid": 1})()


def test_bios_version_needs_no_sudo(tmp_path):
    host = _ShellHost(tmp_path)
    _collect_sw_configuration(host)
    assert "sudo" not in host.log.read_text()
