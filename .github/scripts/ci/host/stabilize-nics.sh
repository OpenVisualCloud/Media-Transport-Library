#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
#
# Makes the ports of MTL_TEST_PORTS stable again after a test (task cleanup). It
# stops when the kernel had an oops. Else:
# 1. a port on vfio-pci or with no driver goes back to its kernel driver, link up;
# 2. each port loses its VFs (each job makes its own);
# 3. an ice card with a TX rate limit left in its scheduler, or with a PTM
#    cross timestamp more than 10 us off (SDBQ-4509), gets a CORE reset.
# Exit 1 when a card stays bad. The card of the default route is not reset.
# Without MTL_TEST_PORTS it touches no port.
# doc/development/ci_runner_setup.md lists the permissions.

set -uo pipefail

# shellcheck source=../../lib/mtl_test_ports.sh disable=SC1091
. "$(dirname "${BASH_SOURCE[0]}")/../../lib/mtl_test_ports.sh"

# PTM cross timestamp (PTP_SYS_OFFSET_PRECISE) minus register read (PTP_SYS_OFFSET_EXTENDED)
# of the PHC argv[1] in ns, median of 5, or "none" without PTM: the check of the
# acceptance conftest. A good E83x gives about 50 ns.
ptm_check='
import fcntl, os, struct, sys
fd = os.open(sys.argv[1], os.O_RDONLY)
io = lambda nr, size: (3 << 30) | (size << 16) | (61 << 8) | nr
ns = lambda b, o: (lambda s, n: s * 10**9 + n)(*struct.unpack_from("<qI", b, o))
diffs = []
for _ in range(5):
    p = bytearray(64)
    try:
        fcntl.ioctl(fd, io(8, 64), p)
    except OSError:
        sys.exit(print("none"))
    e = bytearray(1216)
    struct.pack_into("<I", e, 0, 5)
    fcntl.ioctl(fd, io(9, 1216), e)
    o = min((16 + 48 * i for i in range(5)), key=lambda o: ns(e, o + 32) - ns(e, o))
    ext = ns(e, o + 16) - (ns(e, o) + ns(e, o + 32)) // 2
    diffs.append(ns(p, 0) - ns(p, 16) - ext)
print(sorted(diffs)[2])
'
rc=0

IFS=, read -ra ports <<<"${MTL_TEST_PORTS:-}"
if [ "${#ports[@]}" -eq 0 ]; then
	echo "MTL_TEST_PORTS is not set: no port is touched"
	exit 0
fi
require_own_ports "${ports[@]}" || exit 1
# After an oops (TAINT_DIE), a driver can hold a lock for ever, and a write to its files hangs.
if (($(</proc/sys/kernel/tainted) & 1 << 7)); then
	echo "Error: the kernel had an oops since boot (bit 7 of /proc/sys/kernel/tainted). Read dmesg, then reboot the host." >&2
	exit 1
fi

# The CORE reset stops each port of card $1, not only the bad one.
has_default_route() {
	local net
	for net in /sys/bus/pci/devices/"$1".*/net/*; do
		[ -z "$(ip route show default dev "${net##*/}" 2>/dev/null)" ] || return 0
	done
	return 1
}

driver() { basename "$(readlink "/sys/bus/pci/devices/$1/driver")"; }

# Prints the number of scheduler nodes of ice PF $1 with a CIR, EIR or SRL profile
# other than the default 0. Fails when the driver prints no tree.
rate_limits() {
	local since
	# The driver prints the tree to the kernel log with the address of the PF. The
	# log keeps the older trees, so take only the lines after the present last one.
	since=$(dmesg | tail -n 1 | sed -n 's/^\[ *\([0-9.]*\)\].*/\1/p')
	# needs permission: write to the debugfs command file
	echo "get scheduling tree topology" >"/sys/kernel/debug/ice/$1/command" || return 1
	# needs permission: CAP_SYSLOG
	dmesg | awk -v since="${since:--1}" -v pf=" $1: " '
		{ t = $0; sub(/^\[ */, "", t); sub(/\].*/, "", t) }
		t + 0 <= since + 0 || !index($0, pf) { next }
		/ BW Profile: / {
			nodes++
			if ($0 !~ /CIR id 0x0 alloc 0x[0-9a-f]+ EIR id 0x0 alloc 0x[0-9a-f]+ SRL id alloc 0x0$/) limits++
		}
		END { print limits + 0; exit !nodes }'
}

for bdf in "${ports[@]}"; do
	dev=/sys/bus/pci/devices/${bdf}
	drv=$(driver "${bdf}")
	if [ -z "${drv}" ] || [ "${drv}" = vfio-pci ]; then
		echo "Binding ${bdf} to its kernel driver again"
		# needs permission: write to vfio-pci/unbind, driver_override and drivers_probe
		[ -z "${drv}" ] || echo "${bdf}" >/sys/bus/pci/drivers/vfio-pci/unbind
		echo >"${dev}/driver_override"
		echo "${bdf}" >/sys/bus/pci/drivers_probe
		for _ in {1..10}; do
			[ ! -d "${dev}/net" ] || break
			sleep 1
		done
		for net in "${dev}"/net/*; do
			[ -e "${net}" ] || continue
			# needs permission: CAP_NET_ADMIN
			ip link set "$(basename "${net}")" up || rc=1
		done
	fi
	if [ ! -d "${dev}/net" ]; then
		echo "Error: ${bdf} has no network interface on a kernel driver; see dmesg" >&2
		rc=1
	fi
	# Do not read sriov_numvfs: a read can hang on a PF that a VF reset locked.
	if [ -e "${dev}/virtfn0" ]; then
		echo "Removing the VFs of ${bdf}"
		# needs permission: write to sriov_numvfs of the PF
		echo 0 >"${dev}/sriov_numvfs" || rc=1
	fi
done

# Pass 1 resets each bad card, pass 2 checks the reset cards again.
declare -A reset=()
for pass in 1 2; do
	if [ "${pass}" = 2 ]; then
		[ "${#reset[@]}" -gt 0 ] || break
		sleep 10 # the ice service task does the reset
	fi
	for bdf in "${ports[@]}"; do
		dev=/sys/bus/pci/devices/${bdf}
		[ "$(driver "${bdf}")" = ice ] || continue
		[ -d "${dev}/net" ] || continue
		card=${bdf%.*}
		[ "${pass}" = 1 ] || [ -n "${reset[${card}]:-}" ] || continue
		nets=("${dev}"/net/*)
		ifname=${nets[0]##*/}

		bad=""
		if ! limits=$(rate_limits "${bdf}"); then
			echo "Error: ${bdf} (${ifname}): cannot read its TX scheduler; the account needs the debugfs command file of the PF and CAP_SYSLOG, and the loaded ice must not be the in-tree one" >&2
			rc=1
			limits=0
		fi
		[ "${limits}" -eq 0 ] || bad="${limits} TX scheduler nodes with a rate limit"
		for ptp in "${dev}"/ptp/ptp*; do
			[ -e "${ptp}" ] || continue
			# needs permission: read of the PTP clock
			if ! ptm=$(python3 -I -c "${ptm_check}" "/dev/${ptp##*/}"); then
				echo "Error: ${bdf} (${ifname}): cannot read /dev/${ptp##*/}" >&2
				rc=1
				continue
			fi
			[ "${ptm}" = none ] || [ "${ptm#-}" -le 10000 ] ||
				bad="${bad:+${bad}, }a PTM cross timestamp ${ptm} ns off (SDBQ-4509)"
		done
		[ -n "${bad}" ] || continue

		if [ "${pass}" = 2 ]; then
			echo "Error: ${bdf} (${ifname}) after the CORE reset: ${bad}. Reboot the host." >&2
			rc=1
		elif [ -n "${reset[${card}]:-}" ]; then
			echo "${bdf} (${ifname}): ${bad}"
		elif has_default_route "${card}"; then
			echo "Error: ${bdf} (${ifname}): ${bad}. Its card has the default route, so no CORE reset." >&2
			rc=1
		else
			echo "${bdf} (${ifname}): ${bad}. CORE reset of card ${card}"
			ethtool --reset "${ifname}" irq-shared dma-shared filter-shared offload-shared ram-shared ||
				rc=1
			reset[${card}]=1
		fi
	done
done
exit "${rc}"
