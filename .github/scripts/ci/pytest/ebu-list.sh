#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation

set -euo pipefail

runner_env=/etc/mtl-ci/runner.env
if [[ -r ${runner_env} ]]; then
	set -a
	# shellcheck source=/dev/null
	source "${runner_env}"
	set +a
fi
ebu_ip=${EBU_IP:-}
ebu_user=${EBU_USER:-}

# --noproxy: the host's http_proxy cannot route to the lab analyser. jq reads the
# account from the environment and the body goes on stdin, because another user
# can read the arguments of a process.
token() {
	jq -n '{username: env.EBU_USER, password: env.EBU_PASSWORD}' |
		curl --silent --show-error --noproxy '*' --max-time 15 --request POST \
			--header 'Content-Type: application/json' --data @- \
			"http://${ebu_ip}/auth/login" | sed -n 's/.*"token":"\([^"]*\)".*/\1/p' || true
}

# A capture on the second port of the card, as the suite does it. Without its rights
# netsniff-ng ends at once, sometimes with exit status 0.
capture_works() {
	local bdf interface dir works=1
	[[ -n ${PCI_DEVICE:-} ]] || {
		echo "PCI_DEVICE is unset; the capture is not checked." >&2
		return 0
	}
	interface=$(for bdf in $(lspci -Dn -d "${PCI_DEVICE##*,}" | cut -d' ' -f1); do
		ls "/sys/bus/pci/devices/${bdf}/net" 2>/dev/null || true
	done | sed -n 2p)
	[[ -n ${interface} ]] || {
		echo "No second kernel port of ${PCI_DEVICE} for the capture" >&2
		return 1
	}
	dir=$(mktemp -d)
	# shellcheck disable=SC2024 # the log belongs to this account
	sudo -n netsniff-ng --silent --in "${interface}" --out "${dir}/check.pcap" -T 0xa1b23c4d >"${dir}/log" 2>&1 &
	sleep 3
	if [[ -n $(jobs -rp) ]]; then
		works=0
		sudo -n pkill -TERM -x netsniff-ng || true
	else
		echo "netsniff-ng cannot capture on ${interface}; the host must give $(id -un) that right:" >&2
		cat "${dir}/log" >&2
	fi
	wait || true
	rm -rf "${dir}"
	return "${works}"
}

case "${1:-}" in
verify)
	failed=0
	if ! command -v netsniff-ng >/dev/null; then
		echo "netsniff-ng is not installed" >&2
		failed=1
	elif ! capture_works; then
		failed=1
	fi
	if [[ -z ${ebu_ip} ]]; then
		# Without EBU_IP the suite still runs, just without a verdict, unless the host requires one.
		echo "EBU_IP is unset in ${runner_env}; tests will run without a compliance verdict." >&2
		[[ -z ${GITHUB_STEP_SUMMARY:-} ]] ||
			echo "No ST 2110 compliance verdict: EBU_IP is unset on $(hostname)." >>"${GITHUB_STEP_SUMMARY}"
		[[ ${MTL_CI_REQUIRE_COMPLIANCE:-0} != 1 ]] || exit 1
		exit "${failed}"
	fi
	if [[ -z ${ebu_user} || -z ${EBU_PASSWORD:-} ]]; then
		echo "EBU_IP is set but EBU_USER/EBU_PASSWORD are not in ${runner_env}" >&2
		exit 1
	fi
	# A restart of the analyser takes a few minutes. Without it, each case that captures fails.
	for ((try = 1; try <= 10; try++)); do
		answer=$(token)
		[[ -z ${answer} && ${try} -lt 10 ]] || break
		sleep "${RETRY_SECONDS:-30}"
	done
	if [[ -z ${answer} ]]; then
		echo "EBU LIST at http://${ebu_ip} returned no token for ${ebu_user}" >&2
		exit 1
	fi
	echo "EBU LIST at http://${ebu_ip} authenticated ${ebu_user}."
	exit "${failed}"
	;;
*)
	echo "Usage: $0 {verify}" >&2
	exit 2
	;;
esac
