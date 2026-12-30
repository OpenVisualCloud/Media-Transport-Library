#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation

set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/../../../.."

flatten_reports() {
	local directory=$1 pattern=$2 source_name=$3 extension=$4
	cd "$directory"
	for report_dir in ./${pattern}; do
		[[ -f $report_dir/$source_name ]] || continue
		mv "$report_dir/$source_name" "${report_dir}.${extension}"
		rm -rf "$report_dir"
	done
	ls -lh ./*."$extension" || echo "No ${extension} reports found"
}

# Read $1 of the GitHub API. The token goes to curl on stdin, so no process list shows it,
# and curl does not send it to the host of a redirect.
github_api() {
	curl -fsSL --retry 1 --connect-timeout 10 --max-time 60 --max-filesize 200000000 -K - "$1" \
		<<<"header = \"Authorization: Bearer ${GH_TOKEN:?}\""
}

# Compare performance_results.json with the newest results of main from this runner, at most
# three. Without one, say so: that is no failure.
compare_with_main() {
	local api=${GITHUB_API_URL:?}/repos/${GITHUB_REPOSITORY:?}/actions/artifacts
	local new=$PWD/tests/acceptance/performance_results.json old=() unread=0 query ids id
	local no_list="::warning::Cannot list the results of main, so no comparison"
	[[ -f $new ]] || { echo "::notice::This run has no results to compare with main" && return; }
	work=$(mktemp -d -p "${RUNNER_TEMP:-/tmp}")
	trap 'rm -rf "$work"' EXIT
	# The API finds an artifact by its whole name only, which ends with the attempt. A page
	# has the runs of about two weeks.
	for query in '1&page=1' '1&page=2' '1&page=3' 2 3; do
		github_api "${api}?per_page=100&name=perf-test-report-${RUNNER_NAME:?}-${query}" >>"$work/lists" ||
			{ echo "$no_list" && return; }
	done
	# A pull request of a fork can also have a branch with the name main.
	ids=$(jq -rs --argjson run "${GITHUB_RUN_ID:?}" '[.[].artifacts[] | select((.expired | not)
		and .workflow_run.head_branch == "main" and .workflow_run.id != $run
		and .workflow_run.head_repository_id == .workflow_run.repository_id)]
		| sort_by(.created_at) | reverse | .[:10][].id' "$work/lists" 2>/dev/null) || { echo "$no_list" && return; }
	# shellcheck disable=SC2154 # venv_python is set by mtl_acceptance_venv.sh
	for id in $ids; do
		# Only this file, and at most 10 MB of it. A run that failed early has none.
		if ! github_api "$api/$id/zip" >"$work/zip" || ! "$venv_python" -c '
import sys, zipfile
with zipfile.ZipFile(sys.argv[1]) as z:
    if sys.argv[2] in z.namelist():
        sys.stdout.buffer.write(z.open(sys.argv[2]).read(10**7))
' "$work/zip" performance_results.json >"$work/$id.json" 2>/dev/null; then
			unread=$((unread + 1))
		# Only a result of main with a case and settings of this run.
		elif [[ -s $work/$id.json ]] && jq -e --slurpfile new "$new" '[.cases[] | select(.runs != []) | {case, settings}] as $old
			| .branch == "main" and any($new[0].cases[]; [{case, settings}] - $old == [])' \
			"$work/$id.json" >/dev/null 2>&1; then
			old+=("$work/$id.json")
			[[ ${#old[@]} -lt 3 ]] || break
			continue
		fi
		rm -f "$work/zip" "$work/$id.json"
	done
	[[ $unread -eq 0 ]] || echo "::warning::Results of main that could not be read: $unread"
	[[ ${#old[@]} -gt 0 ]] ||
		{ echo "::notice::main has no results for these cases, so no comparison" && return; }
	env -u GH_TOKEN "$venv_python" tests/acceptance/common/dry_compare.py "$new" "${old[@]}" \
		-o tests/acceptance/performance_compare.html >>"${GITHUB_STEP_SUMMARY:?}"
}

case "${1:-}" in
status)
	script/mtl_status_report.sh
	for status_dir in mtl_system_status_*/; do
		[[ -d $status_dir ]] && mv "$status_dir" "${STATUS_NAME:?}"
		break
	done
	;;
performance)
	# shellcheck source=../../lib/mtl_acceptance_venv.sh disable=SC1091
	. .github/scripts/lib/mtl_acceptance_venv.sh
	cd tests/acceptance
	if [[ ! -d logs/performance ]]; then
		echo "::warning::No performance logs found; skipping report generation"
		exit 0
	fi
	if [[ -n ${COMPARE_BUILDS:-} ]]; then
		tar -czf perf-logs.tar.gz logs/performance
		# shellcheck disable=SC2154 # set by mtl_acceptance_venv.sh
		"$venv_python" common/compare_report.py logs/performance/latest -o performance_report.html \
			--run-url "${GITHUB_SERVER_URL:?}/${GITHUB_REPOSITORY:?}/actions/runs/${GITHUB_RUN_ID:?}" \
			>>"${GITHUB_STEP_SUMMARY:?GITHUB_STEP_SUMMARY is required}"
		exit 0
	fi
	# shellcheck disable=SC2154 # set by mtl_acceptance_venv.sh
	"$venv_python" common/generate_report.py logs/performance/latest -o performance_report.html \
		--json performance_results.json --branch "${MTL_BRANCH:-}" --commit "${MTL_COMMIT:-}" \
		--run-id "${GITHUB_RUN_ID:?}" \
		--run-url "${GITHUB_SERVER_URL:?}/${GITHUB_REPOSITORY:?}/actions/runs/${GITHUB_RUN_ID}" ||
		echo "::warning::Performance report generation failed"
	# upload-artifact rejects the colons in the timestamped log directory names.
	tar -czf perf-logs.tar.gz logs/performance || echo "::warning::Packing the performance logs failed"
	;;
performance-compare)
	# The upload of the results waits for this, so it has a limit.
	timeout -k 10 300 bash .github/scripts/ci/report/reports.sh compare-with-main ||
		echo "::warning::The comparison with main failed or took more than 5 minutes"
	;;
compare-with-main)
	# shellcheck source=../../lib/mtl_acceptance_venv.sh disable=SC1091
	. .github/scripts/lib/mtl_acceptance_venv.sh
	compare_with_main
	;;
flatten-pytest) flatten_reports "${REPORT_DIR:-python-reports}" 'nightly-test-report-*' report.html html ;;
list-system-info) ls -lah system-info-reports || echo "No system info reports found (this is optional)" ;;
install-dependencies) python3 -m pip install --require-hashes --only-binary :all: -r .github/scripts/ci/report/requirements.txt ;;
combine-pytest)
	output_path="$PWD/python-reports/nightly_pytest_report_$(date -u +%Y%m%d_%H%M%S).html"
	temporary_dir=$(mktemp -d)
	trap 'rm -rf "$temporary_dir"' EXIT
	python3 .github/scripts/combine_all_reports.py --pytest-dir python-reports --gtest-dir "$temporary_dir" \
		--output-html "$output_path"
	[[ -f $output_path ]]
	echo "report_path=$output_path" >>"$GITHUB_OUTPUT"
	;;
combine-all)
	args=(--system-info-dir system-info-reports --output-html combined_nightly_report.html)
	for kind in pytest gtest baseline-pytest baseline-gtest; do
		[[ $kind != baseline-* || -d $kind-reports ]] || continue
		args+=("--$kind-dir" "$kind-reports")
		for field in run-id run-date run-number branch run-url; do
			var=${kind^^}_${field^^}
			var=${var//-/_}
			[[ $kind == baseline-* || -n ${!var:-} ]] || { echo "$var is required" >&2 && exit 1; }
			args+=("--$kind-$field" "${!var:-}")
		done
	done
	if [[ -n ${EXPECTED_GTEST_SHARDS:-} ]]; then
		args+=(--expected-gtest-shards "$EXPECTED_GTEST_SHARDS")
	fi
	[[ ${UNIT_EXPECTED:-} != true ]] || args+=(--unit-dir unit-reports)
	rc=0
	python3 .github/scripts/combine_all_reports.py "${args[@]}" || rc=$?
	[[ -f combined_nightly_report.html ]]
	echo 'reports_generated=true' >>"$GITHUB_OUTPUT"
	exit "$rc"
	;;
smoke-summary)
	{
		echo '## Smoke Tests Report'
		echo
		if [[ ! -f report.json ]]; then
			echo 'No report.json file was generated'
			exit 0
		fi
		# pytest-json-report keys are outcome names ('error'), and its total also counts xfail/xpass.
		jq -r '({passed: 0, failed: 0, error: 0, skipped: 0, total: 0} + .summary) |
			"| Status | Count |\n| ------ | ----- |\n| Passed | \(.passed) |\n| Failed | \(.failed) |\n| Error | \(.error) |\n| Skipped | \(.skipped) |\n",
			"**Total Tests:** \(.total)\n",
			if .failed > 0 or .error > 0 then "**Some tests failed.** Please check the detailed report." else "**All tests passed.**" end,
			""' report.json
		# test_quick_perf records loop_ns.
		jq -r '.tests[]? | .nodeid as $test | .user_properties[]?.loop_ns // empty |
			"`\($test)`: scheduler loop \(.) ns\n"' report.json
		if [[ -n ${ARTIFACT_ID:-} ]]; then
			echo "[Download Full HTML Report](https://github.com/$GITHUB_REPOSITORY/actions/runs/$GITHUB_RUN_ID/artifacts/$ARTIFACT_ID)"
		fi
	} >>"$GITHUB_STEP_SUMMARY"
	;;
*) exit 2 ;;
esac
