#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
#
# Binds each Ethernet PF on vfio-pci to its kernel driver (ice, igc) again, and
# sets its link up. A run that puts a PF on vfio-pci (gtest.sh e830_pf, the PF
# cases of pytest) does not put it back when a cancel or a timeout kills it. The
# VFs stay on vfio-pci: activate-ice.sh removes them, and each job makes the VFs
# that it needs.

set -uo pipefail

rc=0
for dev in /sys/bus/pci/drivers/vfio-pci/0000:*; do
	[ -e "${dev}/class" ] || continue
	[ ! -e "${dev}/physfn" ] || continue            # a VF stays on vfio-pci
	[[ $(<"${dev}/class") == 0x0200* ]] || continue # not a DMA device
	bdf=$(basename "${dev}")
	echo "Binding ${bdf} to its kernel driver again"
	echo "${bdf}" >/sys/bus/pci/drivers/vfio-pci/unbind
	echo >"/sys/bus/pci/devices/${bdf}/driver_override"
	echo "${bdf}" >/sys/bus/pci/drivers_probe
	for _ in {1..10}; do
		[ ! -d "/sys/bus/pci/devices/${bdf}/net" ] || break
		sleep 1
	done
	if [ ! -d "/sys/bus/pci/devices/${bdf}/net" ]; then
		echo "Error: ${bdf} has no network interface on a kernel driver" >&2
		rc=1
		continue
	fi
	for net in "/sys/bus/pci/devices/${bdf}"/net/*; do
		ip link set "$(basename "${net}")" up || rc=1
	done
done
exit "${rc}"
