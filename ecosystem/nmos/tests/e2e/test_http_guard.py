# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
"""The request guard of the node (src/engine/node.cpp install_request_guard): the
limits that it sets on a request, on the ASan node, which must exit clean at the
end."""

import collections
import itertools
import logging
import socket
import threading
import time

import pytest
from nmos_e2e import NODES, rss_kb, wait_for

HOST, PORT = NODES["dut"].removeprefix("http://").split(":")
MIB = 1 << 20
# body bytes sent after a refused request head, which the node must not keep
FLOOD_MIB = 64
# the listener answers a refusal at its next read of the body (4 KiB): send more
LEAD = b"0" * (64 << 10)
# what the node may grow by during one flood (ASan RSS does not shrink after a free)
GROWTH_MAX_KB = 16 << 10
# refused requests on new connections, to rxu: a build without ASan, fast enough for a race
REFUSALS, REFUSALS_S, REFUSAL_THREADS = 150000, 20, 8
# the time that the guard has to refuse a head before the lead follows it: the
# listener sends the refusal at its next read of the body, which the lead brings
REFUSE_S = 0.2

log = logging.getLogger(__name__)


@pytest.fixture(scope="module")
def dut(compose, nmos):
    compose.start("dut")
    assert wait_for(lambda: nmos.in_registry("nodes", "nmos-dut"), 30)
    yield compose
    compose.stop("dut")


def staged_path(nmos):
    url = nmos.conn("dut", "senders", nmos.id_of("dut", "senders", "tx1"), "staged")
    return url.split(PORT, 1)[1]


def head(method, path, *headers):
    lines = [f"{method} {path} HTTP/1.1", f"Host: {HOST}", *headers, "", ""]
    return "\r\n".join(lines).encode()


def status_of(sock, timeout):
    """the status code of the answer, None if none came within timeout"""
    sock.settimeout(timeout)
    data = b""
    try:
        while b"\r\n" not in data:
            chunk = sock.recv(4096)
            if not chunk:
                break
            data += chunk
    except (TimeoutError, ConnectionError) as e:
        log.debug("no status line from the node: %r after %d bytes", e, len(data))
    words = data.split(b"\r\n")[0].split()
    return int(words[1]) if len(words) > 1 and words[1].isdigit() else None


def send_lead(sock):
    """LEAD, once the guard has had the time to refuse the head sent before it"""
    time.sleep(REFUSE_S)
    sock.sendall(LEAD)


def flood(sock, mib):
    """send mib MiB of body bytes; stops when the node closes the connection"""
    block = b"0" * MIB
    sent = 0
    try:
        for sent in range(mib):
            sock.sendall(block)
    except (TimeoutError, ConnectionError) as e:
        log.debug("the node took %d of %d MiB: %r", sent, mib, e)


@pytest.mark.parametrize("method", ["GET", "PATCH"])
def test_negative_content_length_is_refused_at_once(dut, nmos, method):
    with socket.create_connection((HOST, int(PORT)), timeout=5) as s:
        s.sendall(head(method, staged_path(nmos), "Content-Length: -1"))
        send_lead(s)

        status = status_of(s, 3)

    assert status == 400


@pytest.mark.parametrize(
    "method, extra",
    [
        ("PATCH", f"Content-Length: {(FLOOD_MIB + 1) * MIB}"),
        ("GET", f"Content-Length: {(FLOOD_MIB + 1) * MIB}"),
        ("GET", "Transfer-Encoding: chunked"),
        ("PATCH", "Content-Length: 2\r\nTransfer-Encoding: chunked"),
    ],
)
def test_refused_body_is_not_read(dut, nmos, run_dir, method, extra):
    path = staged_path(nmos)
    chunked = "chunked" in extra
    before = rss_kb(run_dir, "dut")
    with socket.create_connection((HOST, int(PORT)), timeout=5) as s:
        s.sendall(head(method, path, "Content-Type: application/json", extra))
        if chunked:
            s.sendall(b"7fffffff\r\n")  # one chunk of 2 GiB
        send_lead(s)

        status = status_of(s, 3)
        flood(s, FLOOD_MIB)

    growth = rss_kb(run_dir, "dut") - before
    assert status == (411 if chunked else 413)
    assert growth < GROWTH_MAX_KB, f"the node grew by {growth} kB"


@pytest.mark.parametrize(
    "bad", [1, {}, {"id": 1}], ids=["number", "no-id", "number-id"]
)
def test_bad_bulk_item_does_not_lock_the_items_before_it(dut, nmos, bad):
    """A bad item must not leave the items before it staged as "activate_immediate", where
    each GET or PATCH of their /staged waits 30 s and answers 500."""
    rid = nmos.id_of("dut", "receivers", "rx1")
    url = f"{NODES['dut']}/x-nmos/connection/v1.1/bulk/receivers"
    item = {"id": rid, "params": {"activation": {"mode": "activate_immediate"}}}

    status = nmos.http.post(url, json=[item, bad], timeout=10).status_code
    staged = nmos.http.get(nmos.conn("dut", "receivers", rid, "staged"), timeout=40)

    assert status == 400
    assert staged.status_code == 200, f"{staged.elapsed.total_seconds():.1f} s"
    assert staged.json()["activation"]["mode"] is None


@pytest.fixture
def rxu_alone(e2e_nodes, nmos):
    """rxu with tx and rx stopped, whose scheduler lcores busy-poll two of the four CPUs:
    a race between two threads of rxu needs CPUs to run on"""
    e2e_nodes.stop("tx", "rx")
    yield e2e_nodes
    e2e_nodes.start("tx", "rx")
    assert wait_for(
        lambda: all(nmos.in_registry("nodes", f"nmos-{n}") for n in ("tx", "rx")), 30
    )


def test_a_flood_of_refusals_keeps_the_node_up(rxu_alone):
    """A smoke test, not a proof: the node must stay up and answer only 405 and 411. A
    refused body must have one completer, the read of the listener: a node that adds a
    second one ends the process. Such a node can pass a run: this flood caught the
    two-completer design in 3 runs of 8."""
    host, port = NODES["rxu"].removeprefix("http://").split(":")
    trace = b"TRACE / HTTP/1.1\r\nHost: rxu\r\n\r\n"
    chunked = (
        b"GET /x-nmos/ HTTP/1.1\r\nHost: rxu\r\nTransfer-Encoding: chunked\r\n\r\n"
    )
    kinds = [trace, trace, trace, chunked + b"0\r\n\r\n"]
    end = time.monotonic() + REFUSALS_S
    numbers = itertools.count()
    answers = collections.Counter()
    lock = threading.Lock()

    def refusals():
        while time.monotonic() < end and (n := next(numbers)) < REFUSALS:
            try:
                with socket.create_connection((host, int(port)), timeout=3) as s:
                    s.sendall(kinds[n % len(kinds)])
                    status = status_of(s, 3)
            except OSError:
                status = None
            with lock:
                answers[status] += 1

    threads = [threading.Thread(target=refusals) for _ in range(REFUSAL_THREADS)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()

    running = rxu_alone("ps", "--status", "running", "--services").stdout.split()
    assert "rxu" in running, rxu_alone.tail("rxu")
    assert set(answers) <= {405, 411} and answers.total() > 10000, answers


def test_node_still_serves_and_is_registered(dut, nmos):
    url = nmos.conn("dut", "senders", nmos.id_of("dut", "senders", "tx1"), "staged")
    body = {"master_enable": True, "activation": {"mode": "activate_immediate"}}

    assert nmos.patch(url, body)[0] == 200
    assert nmos.in_registry("nodes", "nmos-dut")


def test_dut_exits_clean(dut):
    dut.stop_clean("dut")
