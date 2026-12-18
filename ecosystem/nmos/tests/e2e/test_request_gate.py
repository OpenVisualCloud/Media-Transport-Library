# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
"""Requests that wait for the model lock (src/engine/request_gate.h).

One bulk activation sends the six senders of txu to hosts that do not answer ARP. Each
waits 3 s for ARP under the model write lock, and nmos-cpp holds the lock across the
whole bulk, so it is taken for about 19 s. Every request that waits for the lock on a
thread of the cpprest pool keeps that thread, and the heartbeats of the node need a free
one: without the gate the registry deletes the node 12 s after its last heartbeat."""

import contextlib
import threading
import time

import pytest
import requests
from nmos_e2e import NODES, REGISTRY, wait_for

TARGETS = [f"198.18.10.{200 + i}" for i in range(6)]
# GETs sent at once while the lock is held, each on its own connection
WAITERS = 8
# the lock must stay taken longer than the registry expiry (12 s) after the last
# heartbeat, or the test proves nothing; it takes about 18.6 s
HOLD_MIN_S = 14
# the bulk takes the model lock this long after it is sent, before the waiters start
LOCK_TAKEN_S = 0.3
# a request that waits behind the bulk gets its answer when the bulk ends, after
# about 19 s: this bound is for a node that never answers
REQUEST_S = 120
# each thread ends with its request, or once the bulk is done
JOIN_S = REQUEST_S + 30


def session():
    s = requests.Session()
    # the hosts of the tests are on internal networks: never use a proxy
    s.trust_env = False
    return s


@pytest.fixture(scope="module")
def txu(compose, nmos):
    compose.start("txu")
    assert wait_for(lambda: nmos.in_registry("nodes", "nmos-txu"), 30)
    yield compose
    compose.stop("txu")


def test_node_stays_registered_while_the_model_is_locked(txu, nmos):
    node_id = nmos.registered("nodes")["nmos-txu"]["id"]
    senders = [nmos.id_of("txu", "senders", f"txu{i}") for i in range(len(TARGETS))]
    bulk = [
        {
            "id": sid,
            "params": {
                "master_enable": True,
                "activation": {"mode": "activate_immediate"},
                "transport_params": [{"destination_ip": ip}],
            },
        }
        for sid, ip in zip(senders, TARGETS)
    ]
    before = [nmos.active("txu", "senders", sid) for sid in senders]
    conn = NODES["txu"] + "/x-nmos/connection/v1.1"
    done = threading.Event()
    result, waiters, missing = {}, [], []
    t0 = time.time()

    def post():
        """the bulk; done is set also when it fails, or the other threads never end"""
        try:
            r = session().post(f"{conn}/bulk/senders", json=bulk, timeout=REQUEST_S)
            result["codes"] = (
                [item["code"] for item in r.json()] if r.ok else r.status_code
            )
        except (requests.RequestException, ValueError) as e:
            result["codes"] = repr(e)
        finally:
            result["s"] = time.time() - t0
            done.set()

    def wait_get():
        url = f"{conn}/single/senders/{senders[0]}/active"
        try:
            waiters.append(session().get(url, timeout=REQUEST_S).status_code)
        except requests.RequestException as e:
            waiters.append(repr(e))

    def poll():
        """a controller that polls once a second and gives up after 1 s"""
        s = session()
        while not done.is_set():
            # gives up after 1 s, as such a controller does: the answer does not matter
            with contextlib.suppress(requests.RequestException):
                s.get(NODES["txu"] + "/x-nmos/node/v1.3/self", timeout=1)
            done.wait(1)

    def watch():
        s = session()
        while not done.is_set():
            try:
                code = s.get(f"{REGISTRY}/nodes/{node_id}", timeout=1).status_code
            except requests.RequestException as e:
                code = repr(e)
            if code != 200:
                missing.append((round(time.time() - t0, 1), code))
            done.wait(0.5)

    threads = [threading.Thread(target=f) for f in (post, watch)]
    for t in threads:
        t.start()
    time.sleep(LOCK_TAKEN_S)
    more = [threading.Thread(target=wait_get) for _ in range(WAITERS)]
    more.append(threading.Thread(target=poll))
    for t in more:
        t.start()
    for t in threads + more:
        t.join(JOIN_S)

    assert result.get("codes") == [500] * len(TARGETS), result
    assert result["s"] >= HOLD_MIN_S, f"the bulk took {result['s']:.1f} s only"
    # one query of the registry may time out on a loaded host; an answer must be 200
    lost = [m for m in missing if not isinstance(m[1], str)]
    assert lost == [] and len(missing) <= 1, f"the node (s, answer): {missing}"
    assert waiters == [200] * WAITERS
    # every activation failed: /active is as it was
    assert [nmos.active("txu", "senders", sid) for sid in senders] == before
