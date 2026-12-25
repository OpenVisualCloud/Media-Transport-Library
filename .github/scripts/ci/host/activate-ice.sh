#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
#
# Checks that the host runs the ICE driver that the job needs. The host loads
# the driver (doc/development/ci_runner_setup.md); a job changes no module.

set -euo pipefail

root_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)
pfs=/sys/bus/pci/drivers/ice

if (($(</proc/sys/kernel/tainted) & 128)); then
	echo "The kernel had an oops since boot: bit 7 (TAINT_DIE) of /proc/sys/kernel/tainted is set" >&2
	exit 1
fi

want=$(awk -F= '/^ICE_VER=/ {print $2; exit}' "${root_dir}/versions.env")
# The in-tree driver has no version file.
version=$(cat /sys/module/ice/version 2>/dev/null) || version=none
bash -c '. "$1/script/mtl_common.sh" && ice_driver_version_ok "$2" "$3"' _ "$root_dir" "$version" "$want" || {
	echo "The loaded ICE driver has version '${version}', not the out-of-tree ICE ${want}; the host must load it" >&2
	exit 1
}

missing=""
for pf in "$pfs"/0000:*; do
	[ ! -e "$pf" ] || [ -d "${pf}/net" ] || missing="${missing} $(basename "$pf")"
done
if [ -n "$missing" ]; then
	echo "These ICE PFs have no netdev:${missing}; see dmesg" >&2
	exit 1
fi

has_hw_timestamp() {
	local netdev caps
	for netdev in "$1"/net/*; do
		caps=$(LC_ALL=C ethtool -T "$(basename "$netdev")") || return 1
		grep -Eq '^[[:space:]]*hardware-receive[[:space:]]*$' <<<"$caps" || return 1
		grep -Eq '^PTP Hardware Clock: [0-9]+[[:space:]]*$' <<<"$caps" || return 1
	done
}

# Only reported, as few jobs capture. A PF probed before its shared-clock owner has no PHC until it is bound again.
hash ethtool
for pf in "$pfs"/0000:*; do
	[ ! -e "$pf" ] || has_hw_timestamp "$pf" ||
		echo "ICE $(basename "$pf"): no hardware RX timestamps or PHC" >&2
done

echo "ICE ${version} is loaded"
