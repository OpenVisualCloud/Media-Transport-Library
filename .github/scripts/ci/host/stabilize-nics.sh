#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
#
# Makes the NICs stable again after a test (task cleanup):
# 1. each Ethernet PF on vfio-pci goes back to its kernel driver, link up;
# 2. each ice PF loses its VFs (each job makes its own);
# 3. an ice card with a TX rate limit left in its scheduler, or with a PTM
#    cross timestamp more than 10 us off (SDBQ-4509), gets a CORE reset.
# Exit 1 when a card stays bad. The card of the default route is not reset. A
# port that the account cannot change is the card of another account: no step
# touches it. doc/development/ci_runner_setup.md lists the permissions.

set -uo pipefail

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

# needs permission: write to sriov_numvfs of the PF, or to driver_override of a
# port without SR-IOV. Tested only: a read of sriov_numvfs can hang on a PF that
# a VF reset locked.
own_port() {
	local file="$1/sriov_numvfs"
	[ -e "${file}" ] || file="$1/driver_override"
	[ -w "${file}" ]
}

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

for dev in /sys/bus/pci/drivers/vfio-pci/0000:*; do
	[ -e "${dev}/class" ] || continue
	[ ! -e "${dev}/physfn" ] || continue            # a VF stays on vfio-pci
	[[ $(<"${dev}/class") == 0x0200* ]] || continue # not a DMA device
	own_port "${dev}" || continue
	bdf=$(basename "${dev}")
	echo "Binding ${bdf} to its kernel driver again"
	# needs permission: write to vfio-pci/unbind, driver_override and drivers_probe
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
		# needs permission: CAP_NET_ADMIN
		ip link set "$(basename "${net}")" up || rc=1
	done
done

for dev in /sys/bus/pci/drivers/ice/0000:*; do
	[ -e "${dev}/virtfn0" ] || continue
	own_port "${dev}" || continue
	echo "Removing the VFs of $(basename "${dev}")"
	echo 0 >"${dev}/sriov_numvfs" || rc=1
done

# Pass 1 resets each bad card, pass 2 checks the reset cards again.
declare -A reset=()
for pass in 1 2; do
	if [ "${pass}" = 2 ]; then
		[ "${#reset[@]}" -gt 0 ] || break
		sleep 10 # the ice service task does the reset
	fi
	for dev in /sys/bus/pci/drivers/ice/0000:*; do
		[ -d "${dev}/net" ] || continue
		bdf=$(basename "${dev}")
		if ! own_port "${dev}"; then
			[ "${pass}" = 2 ] || echo "${bdf}: not checked, $(id -un) cannot change it"
			continue
		fi
		card=${bdf%.*}
		[ "${pass}" = 1 ] || [ -n "${reset[${card}]:-}" ] || continue
		nets=("${dev}"/net/*)
		ifname=${nets[0]##*/}

		bad=""
		if ! limits=$(rate_limits "${bdf}"); then
			echo "Error: ${bdf} (${ifname}): cannot read its TX scheduler; the account needs the debugfs command file of the PF and CAP_SYSLOG" >&2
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
		elif ip route show default | grep -q " dev ${ifname} "; then
			echo "Error: ${bdf} (${ifname}): ${bad}. It has the default route, so no CORE reset." >&2
			rc=1
		else
			echo "${bdf} (${ifname}): ${bad}. CORE reset of card ${card}"
			# needs permission: CAP_NET_ADMIN
			ethtool --reset "${ifname}" irq-shared dma-shared filter-shared offload-shared ram-shared ||
				rc=1
			reset[${card}]=1
		fi
	done
done
exit "${rc}"
