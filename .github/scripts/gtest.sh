#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
#
# Prepares the first two ports of MTL_TEST_PORTS, the PFs of one card, then runs
# KahawaiTest on them:
#
#   gtest.sh <card> <vf|pf> [KahawaiTest options, such as --pr or --gtest_output]
#
# vf: 2 new VFs on each PF, for most cases. pf: the PFs themselves on vfio-pci,
# for the cases of KahawaiTest --pf. KahawaiTest --nic selects the cases, gives
# each case its setup, and runs it (tests/integration_tests/harness/cards.hpp).
# The PFs and the VFs stay as they are: task cleanup, before and after each CI
# job, binds the PFs to ice again. The account needs the permissions of
# doc/development/ci_runner_setup.md, or root.
#
# Exit status: that of KahawaiTest; 2 when the ports are not the card, 3 on a
# host fault.

set -uo pipefail

mtl_folder=$(realpath "$(dirname "${BASH_SOURCE[0]}")/../..")
# shellcheck source=lib/mtl_test_ports.sh disable=SC1091
. "${mtl_folder}/.github/scripts/lib/mtl_test_ports.sh"
if [ -d "${mtl_folder}/.local_install" ]; then
	export PATH="${mtl_folder}/.local_install/dpdk/bin:${mtl_folder}/.local_install/mtl/bin:${PATH}"
	: "${KAHAWAI_TEST_BINARY:=${mtl_folder}/.local_install/mtl/bin/KahawaiTest}"
	export KAHAWAI_CFG_PATH="${KAHAWAI_CFG_PATH:-${mtl_folder}/.local_install/conf/kahawai.json}"
fi
: "${KAHAWAI_TEST_BINARY:=${mtl_folder}/build/tests/KahawaiTest}"
kahawai=${KAHAWAI_TEST_BINARY}
if [[ ${2:-} != [vp]f ]]; then
	echo "Usage: gtest.sh <e810|e830|e835> <vf|pf> [KahawaiTest options]"
	exit 2
fi
card=$1 setup=$2
shift 2
[ -x "${kahawai}" ] || { echo "Error: no KahawaiTest at ${kahawai}" && exit 2; }
IFS=, read -r a b _ <<<"${MTL_TEST_PORTS:-}"
[[ -n ${b} && ${a%.*} == "${b%.*}" ]] || {
	echo "Error: the first two ports of MTL_TEST_PORTS must be two ports of one card"
	exit 2
}
require_own_ports "${a}" "${b}" || exit 2
select=("--nic=${card}")
if [ "${setup}" = pf ]; then
	select+=(--pf)
	# A nightly of an older branch: there the PFs are a card of their own.
	grep -q -e '--pf ' <<<"$("${kahawai}" --help)" || select=("--nic=${card}_pf")
fi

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

# 2 VFs of each PF, as A0,B0,A1,B1. create_tvf first removes the VFs that a PF has.
prepare_vfs() {
	local pf n
	for pf in "${a}" "${b}"; do
		echo "Creating 2 trusted VFs on ${pf}"
		nicctl create_tvf "${pf}" 2 >/dev/null || { echo "Error: create_tvf ${pf} failed" && exit 3; }
	done
	ports=""
	for n in 0 1; do
		for pf in "${a}" "${b}"; do
			ports+=${ports:+,}$(basename "$(readlink "/sys/bus/pci/devices/${pf}/virtfn${n}")")
		done
	done
}

prepare_pfs() {
	local pf
	# Both E830 PFs in D3hot stop its PTM time until a reboot (SDBQ-4509). vfio-pci
	# keeps a bound, unused PF in D0 only with disable_idle_d3=Y.
	if [ "$(cat /sys/module/vfio_pci/parameters/disable_idle_d3)" != Y ]; then
		echo "Error: host fault: vfio_pci is not loaded with disable_idle_d3=1 (SDBQ-4509)"
		exit 3
	fi
	for pf in "${a}" "${b}"; do
		[ ! -e "/sys/bus/pci/devices/${pf}/virtfn0" ] || nicctl disable_vf "${pf}" >/dev/null
		echo "Binding ${pf} to vfio-pci"
		nicctl bind_pmd "${pf}" >/dev/null || { echo "Error: bind_pmd ${pf} failed" && exit 3; }
	done
	ports=${a},${b}
}

# Before a change of the ports: KahawaiTest refuses a port of another card.
"${kahawai}" "${select[@]}" --port_list="${a},${b}" --list_plan --gtest_filter=-* || exit 2
"prepare_${setup}s"

echo "Runner: $(uname -a)"
echo "CPUs: ${MTL_LCORE_ARGUMENT:-not set}, isolated $(</sys/devices/system/cpu/isolated)," \
	"nohz_full $(</sys/devices/system/cpu/nohz_full)"
echo "Card ${card}: PF ${a} and PF ${b}, ports ${ports}"
exec "${kahawai}" "${select[@]}" --port_list="${ports}" "$@"
