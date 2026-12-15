# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation
"""Regression analyzer: compares current test results against a baseline run."""

import re

# Numbers and hex ids that change between runs of the same failure
_REASON_VARIABLE = re.compile(r"0x[0-9a-fA-F]+|[0-9a-fA-F]{8,}|\d+")


def _build_test_index(pytest_data, gtest_data):
    """Build a dict mapping (platform, nic, category, profile, test_name) -> (result, log)."""
    index = {}
    for suite_data in [*pytest_data, *gtest_data]:
        for tc in suite_data.get("test_cases", []):
            key = (
                tc["platform"],
                tc["nic"],
                tc["category"],
                tc.get("profile", ""),
                tc["test_name"],
            )
            index[key] = (tc["result"], tc.get("log", ""))
    return index


def analyze_regressions(current_pytest, current_gtest, baseline_pytest, baseline_gtest):
    """Compare current results against baseline and classify changes.

    Returns a dict with:
        regressions: tests that PASSED in baseline but FAILED now
        fixes:       tests that FAILED in baseline but PASSED now
        new_failures: tests absent from baseline that FAILED now
        now_failing: tests that were SKIPPED in baseline and FAILED now
        changed_failures: tests that FAILED in both, for a different reason
        lost_coverage: tests that ran in baseline and are SKIPPED now
    Each entry is a dict with platform, nic, category, test_name,
    baseline_result (or None), current_result.
    """
    current = _build_test_index(current_pytest, current_gtest)
    baseline = _build_test_index(baseline_pytest, baseline_gtest)

    regressions = []
    fixes = []
    new_failures = []
    now_failing = []
    changed_failures = []
    lost_coverage = []

    for key, (cur_result, cur_log) in current.items():
        platform, nic, category, profile, test_name = key
        display_name = f"[{profile}] {test_name}" if profile else test_name
        entry = {
            "platform": platform,
            "nic": nic,
            "category": category,
            "test_name": display_name,
        }

        base_entry = baseline.get(key)
        if base_entry is None and profile:
            # Backward compatibility: match legacy baselines that had no profile key.
            base_entry = baseline.get((platform, nic, category, "", test_name))

        if base_entry is not None:
            base_result, _base_log = base_entry
            if _is_pass(base_result) and _is_fail(cur_result):
                regressions.append(
                    {
                        **entry,
                        "baseline_result": base_result,
                        "current_result": cur_result,
                        "log": cur_log,
                    }
                )
            elif _is_fail(base_result) and _is_pass(cur_result):
                fixes.append(
                    {
                        **entry,
                        "baseline_result": base_result,
                        "current_result": cur_result,
                        "log": _base_log,
                    }
                )
            elif (_is_skip(base_result) or _is_na(base_result)) and _is_fail(
                cur_result
            ):
                now_failing.append(
                    {
                        **entry,
                        "baseline_result": base_result,
                        "current_result": cur_result,
                        "log": cur_log,
                    }
                )
            elif _is_fail(base_result) and _is_fail(cur_result):
                base_reason = _failure_reason(_base_log)
                cur_reason = _failure_reason(cur_log)
                if base_reason != cur_reason:
                    changed_failures.append(
                        {
                            **entry,
                            "baseline_result": base_result,
                            "current_result": cur_result,
                            "log": f"Baseline: {base_reason}\n"
                            f"Current: {cur_reason}\n\n{cur_log}",
                        }
                    )
            elif _is_skip(cur_result) and not _is_skip(base_result):
                lost_coverage.append(
                    {
                        **entry,
                        "baseline_result": base_result,
                        "current_result": cur_result,
                        "log": cur_log,
                    }
                )
        else:
            if _is_fail(cur_result):
                new_failures.append(
                    {
                        **entry,
                        "baseline_result": None,
                        "current_result": cur_result,
                        "log": cur_log,
                    }
                )

    # Sort each list for deterministic output
    def _sort_key(e):
        return (e["platform"], e["nic"], e["category"], e["test_name"])

    regressions.sort(key=_sort_key)
    fixes.sort(key=_sort_key)
    new_failures.sort(key=_sort_key)
    now_failing.sort(key=_sort_key)
    changed_failures.sort(key=_sort_key)
    lost_coverage.sort(key=_sort_key)

    # Coverage comparison: match directly or via legacy unprofiled baseline key
    # without double-counting shared legacy baseline rows.
    current_keys = set(current)
    baseline_keys = set(baseline)
    matched_current = set()
    matched_baseline = set()
    for k in current_keys:
        if k in baseline_keys:
            matched_current.add(k)
            matched_baseline.add(k)
        elif k[3] and (k[0], k[1], k[2], "", k[4]) in baseline_keys:
            matched_current.add(k)
            matched_baseline.add((k[0], k[1], k[2], "", k[4]))

    # Fail closed on disappeared baseline tests (e.g. missing/crashed shard):
    # a baseline test that ran (not skipped) and vanished from current is lost coverage.
    for bk in sorted(baseline_keys - matched_baseline):
        base_result, _base_log = baseline[bk]
        if _is_skip(base_result) or _is_na(base_result):
            continue
        platform, nic, category, profile, test_name = bk
        display_name = f"[{profile}] {test_name}" if profile else test_name
        lost_coverage.append(
            {
                "platform": platform,
                "nic": nic,
                "category": category,
                "test_name": display_name,
                "baseline_result": base_result,
                "current_result": "MISSING",
                "log": "Test ran in baseline but is absent from current run "
                "(missing or empty shard artifact, or unexecuted test).",
            }
        )
    lost_coverage.sort(key=_sort_key)

    return {
        "regressions": regressions,
        "fixes": fixes,
        "new_failures": new_failures,
        "now_failing": now_failing,
        "changed_failures": changed_failures,
        "lost_coverage": lost_coverage,
        "coverage": {
            "current_total": len(current_keys),
            "baseline_total": len(baseline_keys),
            "common": len(matched_current),
            "only_in_current": len(current_keys) - len(matched_current),
            "only_in_baseline": len(baseline_keys) - len(matched_baseline),
        },
    }


def _is_pass(result):
    """Return True if the result represents a passing test."""
    return result.upper() in ("PASSED", "XFAILED")


def _is_fail(result):
    """Return True if the result represents a failing test."""
    return result.upper() in ("FAILED", "ERROR")


def _is_skip(result):
    """Return True if the result represents a skipped test."""
    return result.upper() == "SKIPPED"


def _is_na(result):
    """Return True if the host could not run the test: never a regression."""
    return result.upper() == "N/A"


def _failure_reason(log):
    """The first assertion line of a failure log, its numbers and hex ids masked."""
    for line in log.splitlines():
        line = line.strip()
        if line.startswith(("AssertionError", "Failed:", "E ")):
            return _REASON_VARIABLE.sub("N", line)[:160]
    return ""
