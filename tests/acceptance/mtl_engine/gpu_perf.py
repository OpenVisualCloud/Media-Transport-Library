# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation

"""tests/tools/gpu_perf: GPU work on ST 2110-20 frames."""

from __future__ import annotations

import json

from .application_base import Application

GPU_PERF_DIR = "tests/tools/gpu_perf/build"
# A session can lose a frame at each end of the measured time.
FPS_TOLERANCE = 0.01


class GpuPerf(Application):
    """A process of gpu_perf. It has its own options, not the universal parameters."""

    def get_app_name(self) -> str:
        return "gpu_perf"

    def get_executable_name(self) -> str:
        return "gpu_perf"

    def _create_command_and_config(self) -> tuple:
        raise NotImplementedError("gpu_perf takes no universal parameters")

    def validate_results(self, fail_on_error: bool = True) -> bool:
        raise NotImplementedError("use read_result() and find_faults()")


def read_result(lines: list[str]) -> dict | None:
    """The JSON line of a receiver."""
    for line in reversed(lines):
        if line.startswith('{"path"'):
            return json.loads(line)
    return None


def find_faults(result: dict, fps: float) -> list[str]:
    """What is wrong with the frames of a receiver that must work at *fps*."""
    faults = []
    if result["fps_min"] < fps * (1 - FPS_TOLERANCE):
        faults.append(
            f"a stream has {result['fps_min']:.2f} fps on the GPU, not {fps:.2f}"
        )
    for key, text in (
        ("incomplete", "incomplete frames"),
        ("port_drops", "packets that the NIC dropped"),
        ("nombuf", "packets with no mbuf"),
        ("bad_in", "frames on the GPU that differ from the sent frame"),
        ("bad_out", "results that differ from the reference"),
    ):
        if result[key]:
            faults.append(f"{result[key]} {text}")
    if not result["checked"]:
        faults.append("no result was compared with the reference")
    return faults
