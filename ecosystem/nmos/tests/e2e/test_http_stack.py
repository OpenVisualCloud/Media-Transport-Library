# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
"""The HTTP listener of cpprest-lts, as mtl_build_nmos.sh builds it with the patches of
patches/cpprestsdk, with requests that it refuses. They reach the listener before any
handler of the node, the request guard included."""

import contextlib
import logging
import socket
import time
from urllib.parse import urlsplit

import pytest
import requests
from nmos_e2e import NODES, rss_kb

MIB = 1 << 20
# sent while no answer comes; what rxu may grow by meanwhile
SEND_MIB, GROWTH_MAX_KB = 32, 16 << 10
# the listener reads the chunk after it dispatched the request: a node that dies of
# the chunk is gone this long after the answer
CHUNK_READ_S = 1.0

log = logging.getLogger(__name__)


def serves(nmos, url):
    try:
        return nmos.get(f"{url}/x-nmos/").status_code == 200
    except requests.RequestException:
        return False


def test_negative_chunk_size_keeps_the_node_up(e2e_nodes, nmos):
    """A chunk size of -1 leaves the node up (cpprest-lts/cpprestsdk#49). The listener
    reads the chunks of any method as soon as the headers end."""
    url = NODES["rxu"]
    u = urlsplit(url)
    with socket.create_connection((u.hostname, u.port), timeout=5) as s:
        s.sendall(
            b"GET /x-nmos/ HTTP/1.1\r\nHost: rxu\r\nTransfer-Encoding: chunked\r\n\r\n"
            + b"-1\r\n"
            + b"x" * 64
            + b"\r\n0\r\n\r\n"
        )
        # the answer, or the reset of a node that dies of the chunk, which the check
        # below reports
        with contextlib.suppress(TimeoutError, ConnectionError):
            s.recv(4096)
    time.sleep(CHUNK_READ_S)
    running = e2e_nodes("ps", "--status", "running", "--services").stdout.split()
    assert "rxu" in running and serves(nmos, url), e2e_nodes.tail("rxu")


@pytest.mark.parametrize(
    "head, filler",
    [
        (f"GET /%zz HTTP/1.1\r\nContent-Length: {(SEND_MIB + 1) * MIB}", b"0"),
        ("GET /x-nmos/ HTTP/1.1\r\nTransfer-Encoding: chunked", b"f"),
    ],
    ids=["path-it-cannot-decode", "chunk-size-line"],
)
def test_listener_refuses_a_request_at_once(e2e_nodes, run_dir, head, filler):
    """The listener answers a path that it cannot decode (400) before it reads the body,
    and a chunk size line longer than 64 KiB ends the request: an answer comes within
    3 s, and the node grows by less than GROWTH_MAX_KB while the client goes on
    sending."""
    u = urlsplit(NODES["rxu"])
    before = rss_kb(run_dir, "rxu")
    with socket.create_connection((u.hostname, u.port), timeout=5) as s:
        s.sendall(head.encode() + b"\r\nHost: rxu\r\n\r\n" + filler * (64 << 10))
        s.settimeout(3)
        try:
            answer = s.recv(64)
        except (TimeoutError, ConnectionError):
            answer = b""
        sent = 0
        try:
            for sent in range(SEND_MIB):
                s.sendall(filler * MIB)
        except (TimeoutError, ConnectionError) as e:
            log.debug("rxu took %d of %d MiB: %r", sent, SEND_MIB, e)
        growth = rss_kb(run_dir, "rxu") - before

    assert answer.startswith(b"HTTP/1.1 4"), "no answer within 3 s"
    assert growth < GROWTH_MAX_KB, f"rxu grew by {growth} kB"


def test_listener_serves_after_the_refused_requests(e2e_nodes, nmos):
    """rxu still runs and serves after the requests above."""
    running = e2e_nodes("ps", "--status", "running", "--services").stdout.split()
    assert "rxu" in running and serves(nmos, NODES["rxu"]), e2e_nodes.tail("rxu")
