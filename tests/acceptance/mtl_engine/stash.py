# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2024-2025 Intel Corporation
issue = ""
result_note = ""


def clear_issue() -> str:
    global issue
    issue = ""
    return issue


def set_issue(msg: str) -> str:
    global issue
    issue = msg
    return issue


def get_issue() -> str:
    return issue


def clear_result_note() -> str:
    global result_note
    result_note = ""
    return result_note


def set_result_note(note: str) -> str:
    global result_note
    result_note = note
    return result_note


def get_result_note() -> str:
    return result_note
