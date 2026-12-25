#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation

set -euo pipefail

case "${1:-}" in
verify)
	: "${EBU_IP:?}" "${EBU_USER:?}" "${EBU_PASSWORD_FILE:?}" "${PCI_DEVICE:?}"
	port=$(for bdf in $(lspci -Dn -d "${PCI_DEVICE##*,}" | cut -d' ' -f1); do
		ls "/sys/bus/pci/devices/${bdf}/net" 2>/dev/null || true
	done | sed -n 2p)
	pcap=$(mktemp -u).pcap
	rc=0
	# needs permission: CAP_NET_RAW, CAP_NET_ADMIN
	timeout 3 netsniff-ng --silent --in "${port}" --out "${pcap}" -T 0xa1b23c4d || rc=$?
	rm -f "${pcap}"
	# 124: the capture ran until the timeout. Without its rights, netsniff-ng ends at once.
	((rc == 124)) || {
		echo "netsniff-ng cannot capture on '${port}', the second kernel port of ${PCI_DEVICE}" >&2
		exit 1
	}
	# --noproxy: the host's http_proxy cannot route to the lab analyser. The body goes on
	# stdin, because another user can read the arguments of a process. A restart of the
	# analyser takes a few minutes, so curl tries again for 5 minutes.
	jq -n --arg user "${EBU_USER}" --rawfile password "${EBU_PASSWORD_FILE}" \
		'{username: $user, password: ($password | rtrimstr("\n"))}' |
		curl --silent --show-error --fail --noproxy '*' --max-time 15 \
			--retry 10 --retry-delay 30 --retry-connrefused \
			--header 'Content-Type: application/json' --data @- "http://${EBU_IP}/auth/login" |
		grep '"token":"[^"]' >/dev/null || {
		echo "EBU LIST at http://${EBU_IP} returned no token for ${EBU_USER}" >&2
		exit 1
	}
	echo "EBU LIST at http://${EBU_IP} authenticated ${EBU_USER}."
	;;
*)
	echo "Usage: $0 {verify}" >&2
	exit 2
	;;
esac
