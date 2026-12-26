# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
"""The EBU LIST password never reaches the traceback of a report, which CI uploads."""

import socket

import pytest
from compliance import compliance_client

PASSWORD = "not-a-real-one"


class DroppedConnection:
    def execute_command(self, command, *, input_data):
        self._send(input_data)

    def _send(self, data):
        raise OSError("Socket is closed")


def closed_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def test_a_failed_login_hides_the_password(monkeypatch):
    monkeypatch.setenv("EBU_PASSWORD", PASSWORD)
    with pytest.raises(compliance_client.requests.RequestException) as failure:
        compliance_client.PcapComplianceClient(f"127.0.0.1:{closed_port()}", "user")
    assert PASSWORD not in str(failure.getrepr(funcargs=True))


def test_a_failed_upload_hides_the_password(monkeypatch):
    monkeypatch.setenv("EBU_PASSWORD", PASSWORD)
    with pytest.raises(OSError) as failure:
        compliance_client.execute_with_password(DroppedConnection(), "upload_pcap.py")
    assert PASSWORD not in str(failure.getrepr(funcargs=True))
