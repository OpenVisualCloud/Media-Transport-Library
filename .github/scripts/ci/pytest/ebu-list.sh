#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation

set -euo pipefail

# --noproxy: the host's http_proxy cannot route to the lab analyser. The body goes on
# stdin, because another user can read the arguments of a process.
token() {
	jq -n --arg user "${EBU_USER}" --rawfile password "${EBU_PASSWORD_FILE}" \
		'{username: $user, password: ($password | rtrimstr("\n"))}' |
		curl --silent --show-error --noproxy '*' --max-time 15 --request POST \
			--header 'Content-Type: application/json' --data @- \
			"http://${EBU_IP}/auth/login" | sed -n 's/.*"token":"\([^"]*\)".*/\1/p' || true
}

# A capture on the second port of the card, as the suite does it. Without its rights
# netsniff-ng ends at once, sometimes with exit status 0.
capture_works() {
	local bdf interface dir works=1
	interface=$(for bdf in $(lspci -Dn -d "${PCI_DEVICE##*,}" | cut -d' ' -f1); do
		ls "/sys/bus/pci/devices/${bdf}/net" 2>/dev/null || true
	done | sed -n 2p)
	[[ -n ${interface} ]] || {
		echo "No second kernel port of ${PCI_DEVICE} for the capture" >&2
		return 1
	}
	dir=$(mktemp -d)
	# needs permission: CAP_NET_RAW, CAP_NET_ADMIN
	netsniff-ng --silent --in "${interface}" --out "${dir}/check.pcap" -T 0xa1b23c4d >"${dir}/log" 2>&1 &
	sleep 3
	if [[ -n $(jobs -rp) ]]; then
		works=0
		pkill -TERM -x netsniff-ng || true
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
	: "${EBU_IP:?}" "${EBU_USER:?}" "${EBU_PASSWORD_FILE:?}" "${PCI_DEVICE:?}"
	failed=0
	if ! command -v netsniff-ng >/dev/null; then
		echo "netsniff-ng is not installed" >&2
		failed=1
	elif ! capture_works; then
		failed=1
	fi
	# A restart of the analyser takes a few minutes. Without it, each case that captures fails.
	for ((try = 1; try <= 10; try++)); do
		answer=$(token)
		[[ -z ${answer} && ${try} -lt 10 ]] || break
		sleep "${RETRY_SECONDS:-30}"
	done
	if [[ -z ${answer} ]]; then
		echo "EBU LIST at http://${EBU_IP} returned no token for ${EBU_USER}" >&2
		exit 1
	fi
	echo "EBU LIST at http://${EBU_IP} authenticated ${EBU_USER}."
	exit "${failed}"
	;;
*)
	echo "Usage: $0 {verify}" >&2
	exit 2
	;;
esac
