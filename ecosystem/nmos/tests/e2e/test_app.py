# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
"""The reference application refuses a port number or an address that it cannot
parse, before it starts MTL. The interface does not exist, so a value that got past
the parsing ends in a failed MTL init, without the message."""

import errno

import pytest

APP = "/opt/nmos/release/mtl_nmos_node"
# main() returns -EINVAL, as RxTxApp does; the exit status is its low 8 bits
EXIT_EINVAL = -errno.EINVAL & 0xFF
ARGS = [
    "--port",
    "kernel:nonexistent0",
    "--host",
    "198.18.10.40",
    "--registry",
    "http://198.18.10.2:8010",
    "--seed",
    "app-args.ci",
]
TX = ["--tx", "239.40.9.1:20000"]


@pytest.mark.parametrize(
    "bad, message",
    [
        (["--tx", "239.40.9.1:70000"], "--tx: not an IPv4 address and port number"),
        (["--tx", "239.40.9.1:0"], "--tx: not an IPv4 address and port number"),
        (["--rx", "239.40.9.1:20000x"], "--rx: not an IPv4 address and port number"),
        (["--tx", "239.40.9.1:-1"], "--tx: not an IPv4 address and port number"),
        (["--tx", "239.40.9.1: 20000"], "--tx: not an IPv4 address and port number"),
        ([*TX, "--http-port", "65536"], "--http-port: not a port number"),
        ([*TX, "--http-port", "3214x"], "--http-port: not a port number"),
        ([*TX, "--sip", "192.168.96"], "--sip: not an IPv4 address"),
    ],
    ids=[
        "udp-70000",
        "udp-0",
        "udp-suffix",
        "udp-negative",
        "udp-space",
        "http-65536",
        "http-suffix",
        "sip-short",
    ],
)
def test_app_refuses_what_it_cannot_parse(e2e_nodes, bad, message):
    r = e2e_nodes.exec("rxu", APP, *ARGS, *bad, check=False, timeout=60)
    assert (r.returncode, message in r.stderr) == (EXIT_EINVAL, True), r.stderr[-500:]
