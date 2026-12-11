# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation
"""Excel report generation for MTL nightly test reports."""

from datetime import datetime

from openpyxl import Workbook
from openpyxl.styles import Alignment, Font, PatternFill
from openpyxl.utils import get_column_letter
from report_generators.parsers import gtest_support_matrix

# Color scheme constants
COLOR_HEADER = "366092"
COLOR_PASSED = "d4edda"
COLOR_FAILED = "f8d7da"
COLOR_SKIPPED = "fff3cd"
COLOR_NA = "e2e3e5"
COLOR_SEPARATOR = "e6f2ff"
COLOR_WHITE = "FFFFFF"
COLOR_REGRESSION = "e2b3b3"
COLOR_FIXED = "b3d9b3"
COLOR_NEW_FAILURE = "f5d6a8"


def generate_excel_report(
    pytest_data,
    gtest_data,
    output_file,
    system_info_list=None,
    test_metadata=None,
    regression_data=None,
):
    """Create Excel report with separate sheets for pytest and gtest."""
    wb = Workbook()
    wb.remove(wb.active)  # Remove default sheet

    # Create sheets
    if pytest_data:
        _create_pytest_sheet(wb, pytest_data)
    if gtest_data:
        _create_gtest_sheet(wb, gtest_data)
    if gtest_data:
        _create_support_matrix_sheet(wb, gtest_data)
    if regression_data:
        _create_regression_sheet(wb, regression_data)
    _create_summary_sheet(wb, pytest_data, gtest_data, system_info_list, test_metadata)

    wb.save(output_file)
    print(f"Excel report saved to: {output_file}")


def _create_pytest_sheet(wb, pytest_data):
    """Create pytest results sheet with summary and detailed test cases."""
    ws = wb.create_sheet("Pytest Results")

    # Section 1: Summary Table
    _add_section_title(ws, "PYTEST SUMMARY - BY CATEGORY", "A1:I1")
    ws.append([])  # Blank row

    # Summary table
    summary_headers = [
        "NIC",
        "Category",
        "Passed",
        "Failed",
        "Skipped",
        "Error",
        "XPassed",
        "XFailed",
        "Total",
    ]
    ws.append(summary_headers)
    _style_header_row(ws, ws.max_row, 9)

    # Add summary data
    sorted_pytest = sorted(
        pytest_data, key=lambda x: (x.get("nic", ""), x.get("category", ""))
    )
    for data in sorted_pytest:
        ws.append(
            [
                data.get("nic", ""),
                data.get("category", ""),
                data.get("passed", 0),
                data.get("failed", 0),
                data.get("skipped", 0),
                data.get("error", 0),
                data.get("xpassed", 0),
                data.get("xfailed", 0),
                data.get("total", 0),
            ]
        )

    # Section 2: Detailed Test Cases
    ws.append([])
    ws.append([])
    total_test_cases = sum(len(data.get("test_cases", [])) for data in pytest_data)
    print(f"Adding {total_test_cases} pytest detailed test cases to Excel")

    detail_title_row = ws.max_row + 1
    _add_section_title(
        ws, "DETAILED TEST CASES", f"A{detail_title_row}:F{detail_title_row}"
    )
    ws.append([])  # Blank row

    # Detailed table headers
    detail_headers = ["NIC", "Category", "Test Name", "Result", "Duration", "Platform"]
    ws.append(detail_headers)
    _style_header_row(ws, ws.max_row, 6)

    # Add all detailed test cases grouped by category
    for data in sorted_pytest:
        if "test_cases" in data and data["test_cases"]:
            _add_category_separator(
                ws, f"Category: {data.get('nic', '')} - {data.get('category', '')}", 6
            )

            sorted_cases = sorted(data["test_cases"], key=lambda x: x["test_name"])
            for tc in sorted_cases:
                ws.append(
                    [
                        tc["nic"],
                        tc["category"],
                        tc["test_name"],
                        tc["result"],
                        tc["duration"],
                        tc["platform"],
                    ]
                )
                _color_code_result(ws, ws.max_row, 4, tc["result"])

    _auto_adjust_columns(ws)


def _create_gtest_sheet(wb, gtest_data):
    """Create gtest results sheet with summary and detailed test cases."""
    ws = wb.create_sheet("GTest Results")

    # Section 1: Summary Table
    _add_section_title(ws, "GTEST SUMMARY - BY CATEGORY", "A1:G1")
    ws.append([])  # Blank row

    # Summary table
    summary_headers = [
        "NIC",
        "Test Category",
        "Passed",
        "Failed",
        "Skipped",
        "N/A",
        "Total",
    ]
    ws.append(summary_headers)
    _style_header_row(ws, ws.max_row, 7)

    # Add summary data
    sorted_gtest = sorted(
        gtest_data, key=lambda x: (x.get("nic", ""), x.get("category", ""))
    )
    for data in sorted_gtest:
        ws.append(
            [
                data.get("nic", ""),
                data.get("category", ""),
                data.get("passed", 0),
                data.get("failed", 0),
                data.get("skipped", 0),
                data.get("na", 0),
                data.get("total", 0),
            ]
        )

    # Section 2: Detailed Test Cases
    ws.append([])
    ws.append([])

    detail_title_row = ws.max_row + 1
    _add_section_title(
        ws, "DETAILED TEST CASES", f"A{detail_title_row}:F{detail_title_row}"
    )
    ws.append([])  # Blank row

    # Detailed table headers
    detail_headers = [
        "NIC",
        "Test Category",
        "Test Name",
        "Result",
        "Duration",
        "Platform",
    ]
    ws.append(detail_headers)
    _style_header_row(ws, ws.max_row, 6)

    # Add all detailed test cases grouped by category
    for data in sorted_gtest:
        if "test_cases" in data and data["test_cases"]:
            _add_category_separator(
                ws, f"Category: {data.get('nic', '')} - {data.get('category', '')}", 6
            )

            sorted_cases = sorted(data["test_cases"], key=lambda x: x["test_name"])
            for tc in sorted_cases:
                ws.append(
                    [
                        tc["nic"],
                        tc["category"],
                        tc["test_name"],
                        tc["result"],
                        tc["duration"],
                        tc["platform"],
                    ]
                )
                _color_code_result(ws, ws.max_row, 4, tc["result"])

    _auto_adjust_columns(ws)


def _create_support_matrix_sheet(wb, gtest_data):
    """One row per gtest case with its MTL_NEEDS, one column per NIC label."""
    ws = wb.create_sheet("Support Matrix")
    labels, rows = gtest_support_matrix(gtest_data)
    ws.append(["Case", "Needs", *labels])
    _style_header_row(ws, 1, 2 + len(labels))
    for row in rows:
        ws.append(
            [row["case"], row["needs"], *(row["cells"].get(n, "") for n in labels)]
        )
        for col, label in enumerate(labels, start=3):
            _color_code_result(ws, ws.max_row, col, row["cells"].get(label, ""))
    _auto_adjust_columns(ws)


def _create_summary_sheet(wb, pytest_data, gtest_data, system_info_list, test_metadata):
    """Create summary sheet with overall statistics and test run metadata."""
    ws = wb.create_sheet("Summary", 0)

    summary_data = []
    summary_data.append(["MTL Nightly Test Report Summary"])
    summary_data.append(
        ["Generated:", datetime.now().strftime("%Y-%m-%d %H:%M:%S UTC")]
    )
    summary_data.append([])

    # Test run metadata
    if test_metadata:
        summary_data.extend(_build_metadata_section(test_metadata))

    # Calculate statistics
    stats = _calculate_statistics(pytest_data, gtest_data)

    # Add pytest summary
    if pytest_data:
        summary_data.extend(_build_test_summary("Pytest Summary", stats["pytest"]))

    # Add gtest summary
    if gtest_data:
        summary_data.extend(_build_test_summary("GTest Summary", stats["gtest"]))

    # Add overall summary
    if pytest_data or gtest_data:
        summary_data.extend(
            _build_test_summary("Overall Summary (Pytest + GTest)", stats["combined"])
        )

    # Write all summary data
    for row in summary_data:
        ws.append(row)

    # Add system information
    if system_info_list:
        _add_system_info_section(ws, system_info_list)

    # Style summary sheet
    ws["A1"].font = Font(bold=True, size=14)
    ws.column_dimensions["A"].width = 30
    ws.column_dimensions["B"].width = 20
    if system_info_list:
        for col_idx in range(3, 10):
            col_letter = get_column_letter(col_idx)
            ws.column_dimensions[col_letter].width = 15


def _calculate_statistics(pytest_data, gtest_data):
    """Calculate test statistics from data."""

    def _suite_stats(data):
        if not data:
            return {
                "total": 0,
                "passed": 0,
                "failed": 0,
                "skipped": 0,
                "na": 0,
                "pass_rate": 0,
            }
        passed = sum(d.get("passed", 0) for d in data)
        failed = sum(d.get("failed", 0) for d in data)
        return {
            "total": sum(d.get("total", 0) for d in data),
            "passed": passed,
            "failed": failed,
            "skipped": sum(d.get("skipped", 0) for d in data),
            "na": sum(d.get("na", 0) for d in data),
            "pass_rate": (
                passed / (passed + failed) * 100 if (passed + failed) > 0 else 0
            ),
        }

    p = _suite_stats(pytest_data)
    g = _suite_stats(gtest_data)
    cp, cf = p["passed"] + g["passed"], p["failed"] + g["failed"]
    return {
        "pytest": p,
        "gtest": g,
        "combined": {
            "total": p["total"] + g["total"],
            "passed": cp,
            "failed": cf,
            "skipped": p["skipped"] + g["skipped"],
            "na": p["na"] + g["na"],
            "pass_rate": cp / (cp + cf) * 100 if (cp + cf) > 0 else 0,
        },
    }


def _build_metadata_section(test_metadata):
    """Build test run metadata section."""
    data = [["Test Run Information"], []]

    for prefix, label in [("pytest", "Pytest"), ("gtest", "GTest")]:
        run_num = test_metadata.get(f"{prefix}_run_number")
        branch = test_metadata.get(f"{prefix}_branch")
        if not run_num or not branch:
            continue
        raw_date = test_metadata.get(f"{prefix}_run_date", "")
        parts = raw_date.split("T") if raw_date else []
        run_date = parts[0] if parts else "N/A"
        run_time = parts[1].rstrip("Z") if len(parts) > 1 else "N/A"
        data.append([f"{label} Run:", f"#{run_num} (branch: {branch})"])
        data.append([f"{label} Date:", f"{run_date} {run_time}"])
        url = test_metadata.get(f"{prefix}_run_url")
        if url:
            data.append([f"{label} URL:", url])

    data.extend([[], []])
    return data


def _build_test_summary(title, stats):
    """Build test summary section."""
    return [
        [title],
        ["Total Tests:", stats["total"]],
        ["Total Passed:", stats["passed"]],
        ["Total Failed:", stats["failed"]],
        ["Total Skipped:", stats["skipped"]],
        ["Total N/A:", stats["na"]],
        ["Pass Rate:", f"{stats['pass_rate']:.2f}%"],
        [],
    ]


def _add_system_info_section(ws, system_info_list):
    """Add system information section to worksheet."""
    ws.append([])
    ws.append([])
    ws.append(["Test Environment Information"])
    ws.cell(row=ws.max_row, column=1).font = Font(bold=True, size=12)
    ws.append([])

    # Headers
    sys_headers = [
        "Hostname",
        "CPU",
        "Cores",
        "HugePages",
        "OS",
        "Kernel",
        "NICs",
    ]
    ws.append(sys_headers)
    _style_header_row(ws, ws.max_row, len(sys_headers))

    # Data rows
    for sys_info in system_info_list:
        ws.append(
            [
                sys_info.get("hostname", "unknown"),
                sys_info.get("cpu", "unknown"),
                sys_info.get("cpu_cores", "unknown"),
                sys_info.get("hugepages", "unknown"),
                sys_info.get("os", "unknown"),
                sys_info.get("kernel", "unknown"),
                sys_info.get("nics", "unknown"),
            ]
        )


def _create_regression_sheet(wb, regression_data):
    """Create regression analysis sheet."""
    ws = wb.create_sheet("Regressions")

    sections = [
        (
            "REGRESSIONS (previously passed, now failing)",
            "regressions",
            COLOR_REGRESSION,
        ),
        (
            "NOW FAILING (skipped in baseline, now failing)",
            "now_failing",
            COLOR_REGRESSION,
        ),
        ("FIXES (previously failing, now passing)", "fixes", COLOR_FIXED),
        ("NEW FAILURES (not present in baseline)", "new_failures", COLOR_NEW_FAILURE),
        (
            "CHANGED FAILURES (failing for another reason)",
            "changed_failures",
            COLOR_NEW_FAILURE,
        ),
        (
            "LOST COVERAGE (ran in baseline, now skipped)",
            "lost_coverage",
            COLOR_NEW_FAILURE,
        ),
    ]

    coverage = regression_data.get("coverage")
    if coverage:
        cur = coverage["current_total"]
        base = coverage["baseline_total"]
        delta = cur - base
        sign = "+" if delta > 0 else ""
        ws.append(
            [
                f"Coverage: current run has {cur} tests, "
                f"baseline had {base} ({sign}{delta}). "
                f"{coverage['common']} in common, "
                f"{coverage['only_in_current']} new in current, "
                f"{coverage['only_in_baseline']} absent from current."
            ]
        )
        ws.cell(row=ws.max_row, column=1).font = Font(italic=True, color="4a90d9")
        ws.append([])

    for title, key, color in sections:
        entries = regression_data.get(key, [])
        row_start = ws.max_row + 1
        _add_section_title(
            ws, f"{title} ({len(entries)})", f"A{row_start}:F{row_start}"
        )
        ws.append([])

        headers = ["Platform", "NIC", "Category", "Test Name", "Baseline", "Current"]
        ws.append(headers)
        _style_header_row(ws, ws.max_row, len(headers))

        if entries:
            for e in entries:
                ws.append(
                    [
                        e["platform"],
                        e["nic"],
                        e["category"],
                        e["test_name"],
                        e.get("baseline_result") or "N/A",
                        e["current_result"],
                    ]
                )
                row = ws.max_row
                # Highlight the row with the section color
                for col in range(1, 7):
                    ws.cell(row=row, column=col).fill = PatternFill(
                        start_color=color, end_color=color, fill_type="solid"
                    )
        else:
            ws.append(["No entries"])

        ws.append([])
        ws.append([])

    _auto_adjust_columns(ws)


def _add_section_title(ws, title, merge_range):
    """Add styled section title."""
    ws.append([title])
    cell = ws.cell(row=ws.max_row, column=1)
    cell.font = Font(bold=True, size=14, color=COLOR_WHITE)
    cell.fill = PatternFill(
        start_color=COLOR_HEADER, end_color=COLOR_HEADER, fill_type="solid"
    )
    try:
        ws.merge_cells(merge_range)
    except Exception:
        pass  # Ignore merge errors


def _style_header_row(ws, row_num, col_count):
    """Apply header styling to a row."""
    header_fill = PatternFill(
        start_color=COLOR_HEADER, end_color=COLOR_HEADER, fill_type="solid"
    )
    header_font = Font(bold=True, color=COLOR_WHITE)
    for col in range(1, col_count + 1):
        cell = ws.cell(row=row_num, column=col)
        cell.fill = header_fill
        cell.font = header_font
        cell.alignment = Alignment(horizontal="center")


def _add_category_separator(ws, text, col_count):
    """Add category separator row."""
    sep_row = ws.max_row + 1
    row_data = [text] + [""] * (col_count - 1)
    ws.append(row_data)
    for col in range(1, col_count + 1):
        cell = ws.cell(row=sep_row, column=col)
        cell.font = Font(bold=True, italic=True)
        cell.fill = PatternFill(
            start_color=COLOR_SEPARATOR, end_color=COLOR_SEPARATOR, fill_type="solid"
        )


def _color_code_result(ws, row_num, col_num, result):
    """Apply color coding to result cell."""
    cell = ws.cell(row=row_num, column=col_num)
    result_upper = result.upper()

    if "PASS" in result_upper and "FAIL" not in result_upper:
        cell.fill = PatternFill(
            start_color=COLOR_PASSED, end_color=COLOR_PASSED, fill_type="solid"
        )
    elif "FAIL" in result_upper or "ERROR" in result_upper:
        cell.fill = PatternFill(
            start_color=COLOR_FAILED, end_color=COLOR_FAILED, fill_type="solid"
        )
    elif "SKIP" in result_upper:
        cell.fill = PatternFill(
            start_color=COLOR_SKIPPED, end_color=COLOR_SKIPPED, fill_type="solid"
        )
    elif result_upper == "N/A":
        cell.fill = PatternFill(
            start_color=COLOR_NA, end_color=COLOR_NA, fill_type="solid"
        )


def _auto_adjust_columns(ws):
    """Auto-adjust column widths based on content."""
    for col_idx, column in enumerate(ws.columns, start=1):
        max_length = 0
        column_letter = get_column_letter(col_idx)
        for cell in column:
            try:
                if cell.value:
                    max_length = max(max_length, len(str(cell.value)))
            except Exception:
                pass
        ws.column_dimensions[column_letter].width = min(max(max_length + 2, 10), 80)
