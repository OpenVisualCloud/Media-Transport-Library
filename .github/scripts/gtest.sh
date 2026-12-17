#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
#
# Prepares the hardware of one card, then runs KahawaiTest on it:
#
#   gtest.sh <card> [KahawaiTest options, such as --pr or --gtest_output]
#
# It finds two ice PFs of one card with link up and asks KahawaiTest that they
# are that card. For a card tag whose cases run on PFs (e830_pf), it binds the
# two PFs to vfio-pci and passes them. Else it gives each PF 2 VFs with
# mtl_nicctl.sh if it has none, and passes the VFs as A0,B0,A1,B1. KahawaiTest
# --nic selects the cases, gives each case its setup, and runs it
# (tests/integration_tests/harness/cards.hpp). At the end the PFs go back to
# ice, and the VFs that this script made go away; the next VF run makes VFs
# again. MTL_NIC_LABEL can give the card.
#
# Exit status: that of KahawaiTest; 2 when the host has no such card, 3 on a
# host fault.

set -uo pipefail

mtl_folder=$(realpath "$(dirname "${BASH_SOURCE[0]}")/../..")
if [ -d "${mtl_folder}/.local_install" ]; then
	export PATH="${mtl_folder}/.local_install/dpdk/bin:${mtl_folder}/.local_install/mtl/bin:${PATH}"
	: "${KAHAWAI_TEST_BINARY:=${mtl_folder}/.local_install/mtl/bin/KahawaiTest}"
fi
: "${KAHAWAI_TEST_BINARY:=${mtl_folder}/build/tests/KahawaiTest}"
kahawai=${KAHAWAI_TEST_BINARY}
card=${MTL_NIC_LABEL:-}
if [ $# -gt 0 ] && [ "${1#-}" = "$1" ]; then
	card=$1
	shift
fi
[ -n "${card}" ] || { echo "Usage: gtest.sh <e810|e830|e830_pf|e835> [KahawaiTest options]" && exit 2; }
[ -x "${kahawai}" ] || { echo "Error: no KahawaiTest at ${kahawai}" && exit 2; }
export MTL_ISOLATE_SH=${mtl_folder}/tests/tools/isolate/isolate.sh

# mtl_nicctl.sh asks the same driver as the tests do; a wedged driver blocks it.
nicctl() {
	local rc=0
	timeout --kill-after=30 180 "${mtl_folder}/script/mtl_nicctl.sh" "$@" || rc=$?
	if [ "${rc}" -eq 124 ] || [ "${rc}" -eq 137 ]; then
		echo "Error: host fault: mtl_nicctl.sh $1 did not end. Recover the host first."
		exit 3
	fi
	return "${rc}"
}

# The PFs that this card's runs bound to vfio-pci, until they are on ice again. The
# EXIT trap does not run after a SIGKILL (a cancelled job), so each run reads it first.
bound_file=/run/mtl-gtest-pfs-${card%_pf}

created=() bound=()
# shellcheck disable=SC2317,SC2329 # the EXIT trap calls it
restore() {
	local pf left=()
	for pf in "${created[@]}"; do
		echo "Removing the VFs of ${pf}"
		nicctl disable_vf "${pf}" >/dev/null || echo "Warning: disable_vf ${pf} failed"
	done
	for pf in "${bound[@]}"; do
		echo "Binding ${pf} to ice again"
		nicctl bind_kernel "${pf}" >/dev/null || { echo "Warning: bind_kernel ${pf} failed" && left+=("${pf}"); }
	done
	if [ "${#left[@]}" -gt 0 ]; then printf '%s\n' "${left[@]}" >"${bound_file}"; else rm -f "${bound_file}"; fi
}
trap restore EXIT
# A signal to this script does not reach KahawaiTest. Without this trap bash runs
# the EXIT trap at once, and restore() takes the ports from cases that still run.
kahawai_pid=
trap '[ -n "${kahawai_pid}" ] || exit 143; kill -TERM "${kahawai_pid}" 2>/dev/null' INT TERM HUP

if [ -s "${bound_file}" ]; then
	mapfile -t bound <"${bound_file}"
	echo "An earlier run left ${bound[*]} on vfio-pci"
	restore
	# The PFs that restore() could not bind stay in the record.
	bound=()
	[ ! -s "${bound_file}" ] || mapfile -t bound <"${bound_file}"
fi

vfs_of() { # the vfio-pci VFs of a PF
	local vf
	for vf in "/sys/bus/pci/devices/$1"/virtfn*; do
		[ -e "${vf}" ] || continue
		vf=$(basename "$(readlink -f "${vf}")")
		[ "$(basename "$(readlink -f "/sys/bus/pci/devices/${vf}/driver")")" != vfio-pci ] || echo "${vf}"
	done
}

# Two ice PFs of one card with link up, that KahawaiTest says are the card.
# nicctl() runs in a subshell here, so its exit 3 ends only the subshell.
listing=$(nicctl list up)
[ $? -ne 3 ] || { echo "${listing}" && exit 3; }
mapfile -t up < <(awk '$3 == "ice" {print $2}' <<<"${listing}")
pairs=()
for a in "${up[@]}"; do
	for b in "${up[@]}"; do
		if [[ ${a} < ${b} && ${a%.*} == "${b%.*}" ]] &&
			"${kahawai}" --nic="${card}" --port_list="${a},${b}" --list_plan --gtest_filter=-* >/dev/null; then
			pairs+=("${a} ${b}")
		fi
	done
done
[ "${#pairs[@]}" -gt 0 ] || { echo "Error: this host has no ${card} with 2 ports up" && exit 2; }

# The PFs, for a card tag whose cases need pf_pair; their VFs go first.
ports=""
plan=$("${kahawai}" --nic="${card}" --list_plan)
# "run", "run, known bug ..." (MTL_KNOWN_BUG) or "run in an isolated CPU partition".
if grep -q -E $'\tpf_pair\trun[\t, ]' <<<"${plan}"; then
	read -r a b <<<"${pairs[0]}"
	for pf in "${a}" "${b}"; do
		[ ! -e "/sys/bus/pci/devices/${pf}/virtfn0" ] || nicctl disable_vf "${pf}" >/dev/null
		echo "Binding ${pf} to vfio-pci"
		bound+=("${pf}")
		echo "${pf}" >>"${bound_file}"
		nicctl bind_pmd "${pf}" >/dev/null || { echo "Error: bind_pmd ${pf} failed" && exit 3; }
	done
	ports=${a},${b}
fi

# The first pair whose PFs have 2 VFs each, else 2 new VFs on each PF of the first pair.
for pair in "${pairs[@]}"; do
	[ -z "${ports}" ] || break
	read -r a b <<<"${pair}"
	mapfile -t va < <(vfs_of "${a}")
	mapfile -t vb < <(vfs_of "${b}")
	if [ "${#va[@]}" -ge 2 ] && [ "${#vb[@]}" -ge 2 ]; then
		{ nicctl vf_rss_lut "${a}" && nicctl vf_rss_lut "${b}"; } >/dev/null || echo "Warning: vf_rss_lut failed"
		ports=${va[0]},${vb[0]},${va[1]},${vb[1]}
		break
	fi
done
if [ -z "${ports}" ]; then
	read -r a b <<<"${pairs[0]}"
	for pf in "${a}" "${b}"; do
		echo "Creating 2 trusted VFs on ${pf}"
		created+=("${pf}")
		nicctl create_tvf "${pf}" 2 >/dev/null || { echo "Error: create_tvf ${pf} failed" && exit 3; }
	done
	mapfile -t va < <(vfs_of "${a}")
	mapfile -t vb < <(vfs_of "${b}")
	ports=${va[0]:-},${vb[0]:-},${va[1]:-},${vb[1]:-}
fi

echo "Runner: $(uname -a)"
echo "Card ${card}: PF ${a} and PF ${b}, ports ${ports}"
"${kahawai}" --nic="${card}" --port_list="${ports}" "$@" &
kahawai_pid=$!
wait "${kahawai_pid}"
rc=$?
# A signal ends the wait early: KahawaiTest stops its case, then ends.
while kill -0 "${kahawai_pid}" 2>/dev/null; do
	wait "${kahawai_pid}"
	rc=$?
done
exit "${rc}"
