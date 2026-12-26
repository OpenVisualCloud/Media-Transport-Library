#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation

# CAP_NET_ADMIN can take down each port of the host, so a wrong MTL_TEST_PORTS
# must stop before the first change. Only the owner of a port can write this file.
require_own_ports() {
	local bdf
	for bdf in "$@"; do
		[ -w "/sys/bus/pci/devices/${bdf}/driver_override" ] || {
			echo "Error: MTL_TEST_PORTS: '${bdf}' is not a port that $(id -un) can bind" >&2
			return 1
		}
	done
}
