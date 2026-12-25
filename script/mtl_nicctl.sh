#!/bin/bash

# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2022 Intel Corporation

set -euo pipefail

script_name="$(basename "${BASH_SOURCE[0]}")"
# The installed bin/mtl_nicctl is a link to share/mtl/script/mtl_nicctl.sh.
script_folder="$(dirname -- "$(readlink -f -- "${BASH_SOURCE[0]}")")"
# shellcheck disable=SC1091
. "${script_folder}/mtl_common.sh"

show_help() {
	cat <<EOF
Usage: ${script_name} <command> <bb:dd:ff.x> [args]

Bind a NIC port to the DPDK PMD or to the kernel driver, create and remove
VFs, and list the NIC ports. The list commands write the data to stdout.
Status messages go to stderr. The list commands need no rights. The other
commands need CAP_NET_ADMIN and write access to the sysfs files of the port,
or root: see doc/development/ci_runner_setup.md. Only root can load vfio-pci.

REQUIRED PACKAGES (Debian/Ubuntu):
	dpdk (dpdk-devbind.py, from script/mtl_build_dpdk.sh) pciutils iproute2 kmod

OPTIONS:
	-h, --help		Show this help message

Commands:
	bind_pmd <bdf>			Bind driver to DPDK PMD driver
	bind_kernel <bdf>		Bind driver to kernel driver
	create_vf <bdf> [n]		Create VFs, bind to VFIO, and bring PF UP
	create_kvf <bdf> [n]		Create VFs and bind to kernel driver
	create_tvf <bdf> [n]		Create trusted VFs, bind to VFIO, and bring PF UP
	disable_vf <bdf>		Disable VF
	vf_rss_lut <bdf>		Give the idle VFs of a PF a 512-entry RSS LUT
	list all			List all NIC devices and the brief
	list up				List all NIC devices and the brief with UP status
	list <bdf>			List VFs of the specified PF

	The default VF count [n] is 6. On an ice PF, the create commands give each
	VF a 512-entry RSS LUT (rss_lut_vf_attr), so it can have more than 16 queue
	pairs. vf_rss_lut does so for VFs made another way that are on vfio-pci and
	that no process holds open.

ENVIRONMENT:
	MTL_INSTALL_PREFIX	The MTL prefix: find dpdk-devbind.py in its dpdk
				sibling first (default: <repo>/.local_install/mtl,
				or the prefix of an installed mtl_nicctl.sh)

EXAMPLES:
	${script_name} list all
	${script_name} create_vf 0000:af:00.0 4
	${script_name} bind_pmd 0000:af:00.0
EOF
}

# Prints the dpdk-devbind.py status, or logs that it failed and returns 1.
devbind_status() {
	dpdk-devbind.py -s || {
		log_error "dpdk-devbind.py -s failed."
		return 1
	}
}

# Prints the value of field $2 (for example "if" or "drv") of the
# dpdk-devbind.py status line of BDF $1 (0000:af:00.0 or af:00.0). Prints nothing
# if no line has it, or if the value is empty, as "if=" of a port with no network interface yet.
devbind_field() {
	{ dpdk-devbind.py -s | grep -E "^(0000:)?$1 " | sed -n -e "s/.* $2=\([^ ]*\).*/\1/p" | head -n 1; } || true
}

iommu_check() {
	local iommu_groups_dir="/sys/kernel/iommu_groups/" iommu_groups_count
	iommu_groups_count=$(find "$iommu_groups_dir" -maxdepth 1 -mindepth 1 -type d | wc -l)
	if [ "$iommu_groups_count" == "0" ]; then
		log_warning "no iommu_groups in $iommu_groups_dir"
		log_warning "IOMMU is not enabled on this setup, please check kernel command line and BIOS settings"
	fi
}

# on_dpdk_driver: the port is on a DPDK driver. A port on its kernel driver can
# show no interface (another network namespace, or ice not ready at boot), and
# bind_kernel would move it to its first unused= driver: vfio-pci.
on_dpdk_driver() {
	case "$(devbind_field "$bdf" drv)" in
	vfio-pci | igb_uio | uio_pci_generic) return 0 ;;
	esac
	return 1
}

# Binds port $1 to vfio-pci. dpdk-devbind.py exits 0 also when the bind failed.
bind_vfio() {
	local dev="/sys/bus/pci/devices/$1"
	# needs permission: write to driver_override, driver/unbind and vfio-pci/bind
	require_writable "$dev/driver_override" /sys/bus/pci/drivers/vfio-pci/bind || return 1
	[ ! -e "$dev/driver" ] || require_writable "$dev/driver/unbind" || return 1
	dpdk-devbind.py -b vfio-pci "$1" || true
	[ "$(basename "$(readlink -f "$dev/driver")")" = vfio-pci ] && return 0
	log_error "$1 is not on vfio-pci after dpdk-devbind.py -b. Look at dmesg."
	return 1
}

bind_kernel() {
	local kernel_drv
	kernel_drv=$({ dpdk-devbind.py -s | grep "$bdf" | sed -e s/.*unused=//g | awk '{print $1;}'; } || true)
	if [ -n "$kernel_drv" ]; then
		# needs permission: write to driver_override, driver/unbind and bind of the kernel driver
		require_writable "/sys/bus/pci/devices/$bdf/driver_override" "/sys/bus/pci/devices/$bdf/driver/unbind" \
			"/sys/bus/pci/drivers/$kernel_drv/bind" || return 1
		dpdk-devbind.py -b "$kernel_drv" "$bdf"
		if [ "$(devbind_field "$bdf" drv)" != "$kernel_drv" ]; then
			log_error "$bdf is not on $kernel_drv after dpdk-devbind.py -b. Look at dmesg."
			return 1
		fi
	else
		log_warning "No kernel drv found for $bdf"
	fi
}

disable_vf() {
	echo 0 >/sys/bus/pci/devices/"$bdf"/sriov_numvfs
}

# True when VF $1 has rss_lut_vf_attr (out-of-tree ice only) with fewer than 512
# entries. With the default 64 a VF gets at most 16 queue pairs; with 512 the PF
# grants it more, from the next reset of the VF on.
vf_rss_lut_small() {
	local attr="/sys/bus/pci/devices/$1/rss_lut_vf_attr"
	[ -e "$attr" ] && [ "$(cat "$attr" 2>/dev/null)" != 512 ]
}

set_vf_rss_lut() {
	vf_rss_lut_small "$1" || return 0
	require_writable "/sys/bus/pci/devices/$1/rss_lut_vf_attr" || exit 1
	if ! { echo 512 >"/sys/bus/pci/devices/$1/rss_lut_vf_attr"; } 2>/dev/null; then
		log_warning "$1 keeps its small RSS LUT and at most 16 queue pairs"
	fi
}

# set_vf_rss_lut for each VF of the PF on vfio-pci that no process holds open,
# as the LUT of a VF in use would change under its driver.
vf_rss_lut() {
	local vfpath vf group held
	for vfpath in /sys/bus/pci/devices/"$bdf"/virtfn*; do
		vf=$(basename "$(readlink -f "$vfpath")")
		vf_rss_lut_small "$vf" || continue
		group=$(basename "$(readlink -f "$vfpath/iommu_group")")
		# find fails when a process exits under it, so only its output counts.
		# A find of an account does not see the processes of another account, but a
		# group that a process holds gives EBUSY.
		held=$(find /proc/[0-9]*/fd \( -lname "/dev/vfio/$group" -o -lname "/dev/vfio/noiommu-$group" \) \
			-print -quit 2>/dev/null || true)
		[ ! -e "/dev/vfio/$group" ] || { : <>"/dev/vfio/$group"; } 2>/dev/null || held=${held:-other}
		if [ "$(basename "$(readlink -f "$vfpath/driver")")" != vfio-pci ] || [ -n "$held" ]; then
			log_warning "$vf is in use or not on vfio-pci; create the VFs again to give it a 512-entry RSS LUT"
			continue
		fi
		set_vf_rss_lut "$vf"
	done
}

create_vf() {
	local numvfs=$1 trusted="${2:-}" bifurcated_driver=0 kernel_drv i vfpath vfport vfif vfports=()

	# Enable VFs
	echo "$numvfs" >/sys/bus/pci/devices/"$bdf"/sriov_numvfs
	# wait VF driver
	kernel_drv=$(devbind_field "$bdf" drv)
	# check if mellanox driver is loaded, NVIDIA/Mellanox PMD uses bifurcated driver
	if [[ $kernel_drv == *"mlx"* ]]; then
		bifurcated_driver=1
	fi
	sleep 2

	# Start to bind to VFIO
	for ((i = 0; i < numvfs; i++)); do
		vfpath="/sys/bus/pci/devices/$bdf/virtfn$i"
		vfport=$({ readlink "$vfpath" | awk -F/ '{print $NF;}'; } || true)
		vfif=$(devbind_field "$vfport" if)
		if [ -n "$vfif" ]; then
			ip link set "$vfif" down
		fi
		if [ "$trusted" == "trusted" ]; then
			# enable trust
			ip link set "$inf" vf $i trust on
		fi
		if [ $bifurcated_driver -eq 0 ]; then
			bind_vfio "$vfport" || exit 1
			log_success "Bind $vfport($vfif) to vfio-pci success"
			vfports+=("$vfport")
		else
			log_info "PMD uses bifurcated driver, No need to bind the $vfport($vfif) to vfio-pci"
		fi
	done

	# The iavf unbind makes the PF reset the VF about 150 ms later, and in ice 2.7.6 an
	# rss_lut_vf_attr write takes no lock that the reset takes: wait for it.
	for vfport in "${vfports[@]}"; do
		if vf_rss_lut_small "$vfport"; then
			sleep 2
			break
		fi
	done
	for vfport in "${vfports[@]}"; do
		set_vf_rss_lut "$vfport"
	done
}

create_kvf() {
	local numvfs=$1 autoprobe="/sys/bus/pci/devices/$bdf/sriov_drivers_autoprobe"
	local autoprobe_was vfports=() vfpath vfport vfif
	if [ ! -e "$autoprobe" ]; then
		log_error "$bdf has no SR-IOV: $autoprobe does not exist"
		exit 1
	fi
	# iavf asks for its queue pairs when it probes a VF, so the VFs get their RSS
	# LUT before the probe: autoprobe off to create them, on to probe them (also
	# drivers_probe needs it), then back to what it was, also if a step fails.
	# needs permission: write to these files
	require_writable "$autoprobe" /sys/bus/pci/drivers_probe || exit 1
	autoprobe_was=$(<"$autoprobe")
	# shellcheck disable=SC2064
	trap "echo '$autoprobe_was' >'$autoprobe'" EXIT
	echo 0 >"$autoprobe"
	echo "$numvfs" >/sys/bus/pci/devices/"$bdf"/sriov_numvfs
	for vfpath in /sys/bus/pci/devices/"$bdf"/virtfn*; do
		[ -e "$vfpath" ] || continue
		vfports+=("$(basename "$(readlink -f "$vfpath")")")
	done
	for vfport in "${vfports[@]}"; do
		set_vf_rss_lut "$vfport"
	done
	echo 1 >"$autoprobe"
	for vfport in "${vfports[@]}"; do
		echo "$vfport" >/sys/bus/pci/drivers_probe
		if [ ! -e "/sys/bus/pci/devices/$vfport/driver" ]; then
			log_warning "No kernel driver took $vfport"
			continue
		fi
		vfif=$(devbind_field "$vfport" if)
		log_success "Bind $vfport($vfif) to kernel success"
	done
	echo "$autoprobe_was" >"$autoprobe"
	trap - EXIT
}

# Data on stdout: one VF BDF a line, or "No VFs found for <bdf>".
# tests/acceptance/common/nicctl.py reads both from stdout.
list_vf() {
	local pci_device_path="/sys/bus/pci/devices/$1/" vf_names vf vfport
	if [ ! -d "$pci_device_path" ]; then
		log_error "PCI device $1 does not exist."
		exit 1
	fi
	vf_names=$(find "$pci_device_path" -name "virtfn*" -exec basename {} \; | sort || true)
	if [ -z "$vf_names" ]; then
		echo "No VFs found for $1"
		return
	fi
	for vf in $vf_names; do
		vfport=$(basename "$(readlink "$pci_device_path/$vf")")
		printf "%s\n" "$vfport"
	done
}

# Data on stdout: a table, read by .github/scripts/gtest.sh and
# script/mtl_dma_setup.sh. Do not change the columns.
list() {
	local filter="${1:-}" id_counter=0 status pci_bdf driver numa_node iommu_group interface_name
	status=$(devbind_status) || return 1
	trap '' PIPE
	printf "%-4s\t%-12s\t%-12s\t%-4s\t%-6s\t%-10s\n" "ID" "PCI BDF" "Driver" "NUMA" "IOMMU" "IF Name"

	while read -r pci_bdf; do

		driver=$(basename "$(readlink /sys/bus/pci/devices/"${pci_bdf}"/driver)" 2>/dev/null || echo "N/A")

		numa_node=$(cat /sys/bus/pci/devices/"${pci_bdf}"/numa_node 2>/dev/null || echo "N/A")

		iommu_group=$(basename "$(readlink /sys/bus/pci/devices/"${pci_bdf}"/iommu_group)" 2>/dev/null || echo "N/A")

		interface_name=$(basename /sys/bus/pci/devices/"${pci_bdf}"/net/* 2>/dev/null || echo "N/A")

		if [[ $filter == "up" ]]; then
			ip link show "$interface_name" 2>/dev/null | grep -q "state UP" || continue
		fi

		printf "%-4s\t%-12s\t%-12s\t%-4s\t%-6s\t%-10s\n" \
			"$id_counter" "$pci_bdf" "$driver" "$numa_node" "$iommu_group" "$interface_name" 2>/dev/null || break

		id_counter=$((id_counter + 1))
	done < <(awk '/^Network devices/ {show=1; next} /^$/ {show=0} show && /drv=/ {print $1}' <<<"$status")
}

# Prints the VF count: $1, or 6 when $1 is empty.
vf_count() {
	if [ -z "${1:-}" ]; then
		# default VF number
		echo 6
	elif [[ $1 =~ ^[0-9]+$ ]]; then
		echo $((10#$1))
	else
		log_error "The VF count must be a number, not '$1'."
		exit 1
	fi
}

main() {
	local cmd="${1:-}" numvfs

	mtl_dpdk_tools_path

	case "$cmd" in
	-h | --help)
		show_help
		exit 0
		;;
	-*)
		log_error "Unknown option: ${cmd}"
		show_help >&2
		exit 1
		;;
	esac

	if [ $# -lt 2 ]; then
		log_error "A command and a PCI address (or all, up) are necessary."
		show_help >&2
		exit 2
	fi

	case "$cmd" in
	bind_kernel | create_vf | create_kvf | create_tvf | disable_vf | bind_pmd | vf_rss_lut | list) ;;
	*)
		log_error "Command $1 not found"
		show_help >&2
		exit 1
		;;
	esac

	if [ "$cmd" == "list" ]; then
		if [ "$2" == "all" ]; then
			require_commands dpdk-devbind.py:dpdk lspci:pciutils || exit 1
			list || exit 1
			exit 0
		elif [[ "$2" == "up" ]]; then
			require_commands dpdk-devbind.py:dpdk lspci:pciutils ip:iproute2 || exit 1
			list "up" || exit 1
			exit 0
		else
			list_vf "$2"
			exit 0
		fi
	fi

	require_commands dpdk-devbind.py:dpdk lspci:pciutils ip:iproute2 modprobe:kmod || exit 1

	bdf=$2
	[[ $bdf == *:*:* ]] || bdf=0000:$bdf
	numvfs=0
	case "$cmd" in
	create_*) numvfs=$(vf_count "${3:-}") ;;
	esac
	bdf_stat=$(devbind_status) || exit 1
	bdf_stat=$(grep "$bdf" <<<"$bdf_stat" || true)
	if [ -z "$bdf_stat" ]; then
		log_error "$bdf not found in this platform"
		exit 1
	fi
	log_info "$bdf_stat"

	if [ "$cmd" == "vf_rss_lut" ]; then
		vf_rss_lut
		log_success "RSS LUT of the VFs of $bdf done"
		exit 0
	fi

	# needs permission: CAP_NET_ADMIN
	require_net_admin || exit 1
	case "$cmd" in
	create_* | disable_vf) require_writable "/sys/bus/pci/devices/$bdf/sriov_numvfs" || exit 1 ;;
	esac

	inf=$(devbind_field "$bdf" if)
	if [ "$cmd" == "bind_kernel" ]; then
		if on_dpdk_driver; then
			bind_kernel
			inf=$(devbind_field "$bdf" if)
			log_success "Bind bdf: $bdf to kernel $inf succ"
		else
			log_info "bdf: $bdf to kernel $inf already"
		fi
		exit 0
	fi

	iommu_check

	if [ "$cmd" == "bind_pmd" ]; then
		require_vfio_pci || exit 1
		if [ -n "$inf" ]; then
			ip link set "$inf" down
		fi
		bind_vfio "$bdf" || exit 1
		log_success "Bind bdf: $bdf to vfio-pci succ"
		exit 0
	fi

	# suppose bind kernel should be called for following commands
	if on_dpdk_driver; then
		bind_kernel
		inf=$(devbind_field "$bdf" if)
		log_success "Bind bdf: $bdf to kernel $inf succ"
	fi

	if [ "$cmd" == "disable_vf" ]; then
		disable_vf
		log_success "Disable vf bdf: $bdf $inf succ"
	fi

	if [ "$cmd" == "create_vf" ]; then
		require_vfio_pci || exit 1
		disable_vf
		create_vf "$numvfs"
		# Ensure PF is UP so the VF admin queue works for DPDK init
		if [ -n "$inf" ]; then
			ip link set "$inf" up
		fi
		log_success "Create $numvfs VFs on PF bdf: $bdf $inf succ"
	fi

	if [ "$cmd" == "create_tvf" ]; then
		require_vfio_pci || exit 1
		disable_vf
		create_vf "$numvfs" trusted
		# Ensure PF is UP so the VF admin queue works for DPDK init
		if [ -n "$inf" ]; then
			ip link set "$inf" up
		fi
		log_success "Create trusted $numvfs VFs on PF bdf: $bdf $inf succ"
	fi

	if [ "$cmd" == "create_kvf" ]; then
		disable_vf
		create_kvf "$numvfs"
		log_success "Create kernel VFs on PF bdf: $bdf $inf succ"
	fi
}

(return 0 2>/dev/null) && sourced=1 || sourced=0
if [ "${sourced}" -eq 0 ]; then
	main "$@"
fi
