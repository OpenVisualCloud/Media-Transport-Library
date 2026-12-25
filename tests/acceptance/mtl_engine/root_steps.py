# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
"""The commands that need root. Only this file of the suite names ``sudo``.

A test calls these functions, so a host that gives an account its root steps in
another way needs a change of this file only. Root runs ``sudo`` too.
"""

REFUSED = "sudo:"  # starts the message of a sudo that does not run the command


def as_root(command: str, prompt: bool = True) -> str:
    """Return *command* as root runs it. With ``prompt=False`` it fails at once when
    sudo needs a password."""
    return f"sudo {'' if prompt else '-n '}{command}"


def has_root(host) -> bool:
    """Whether sudo gives root on *host*. ``sudo -n true`` does not tell: a sudo that
    allows only some commands can allow ``true``."""
    res = host.connection.execute_command(
        as_root("id -u", prompt=False), shell=True, expected_return_codes=None
    )
    return res.return_code == 0 and (res.stdout or "").strip() == "0"


def root_unless(host, test: str, command: str) -> str:
    """Return *command* as it is when the account of *host* passes the shell test
    *test* (root always does), else as root. Example:
    ``root_unless(host, "-w /dev/ptp0", "phc2sys ...")``."""
    res = host.connection.execute_command(
        f'[ "$(id -u)" = 0 ] || [ {test} ]', shell=True, expected_return_codes=None
    )
    return command if res.return_code == 0 else as_root(command)


def pkill_cmd(signal_name: str, name: str) -> str:
    """Return a shell command that signals each process *name* of the account, and
    as root only when root runs one."""
    pkill = f"pkill -{signal_name} -x {name} 2>/dev/null"
    return f"{pkill}; if pgrep -u 0 -x {name} >/dev/null; then {as_root(pkill)}; fi"
