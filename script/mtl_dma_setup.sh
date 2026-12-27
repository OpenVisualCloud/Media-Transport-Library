#!/bin/bash

# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation

set -euo pipefail

script_name="$(basename "${BASH_SOURCE[0]}")"
# The installed bin/mtl_dma_setup is a link to share/mtl/script/mtl_dma_setup.sh.
script_folder="$(dirname -- "$(readlink -f -- "${BASH_SOURCE[0]}")")"
# shellcheck disable=SC1091
. "${script_folder}/mtl_common.sh"

# The Intel devices of the DPDK dmadev drivers: drivers/dma/ioat (CBDMA)
# and drivers/dma/idxd (DSA).
IOAT_IDS="6f20 6f21 6f22 6f23 6f24 6f25 6f26 6f27 6f2e 6f2f 2021 0b00"
IDXD_IDS="0b25 11fb 1212"
SYSFS_PCI_DEVICES="/sys/bus/pci/devices"
VFIO_DIR="/dev/vfio"

show_help() {
	cat <<EOF
Usage: ${script_name} <command> [port...]

Bind the Intel DMA devices (CBDMA or DSA) to vfio-pci, and find the DMA
devices for a NIC port. MTL uses a DMA device only on the NUMA node of the
port, so both commands select the DMA devices by the NUMA node of the port.
A port is a PCI address (0000:af:00.0, also a VF) or an interface name.

REQUIRED PACKAGES (Debian/Ubuntu):
	dpdk (dpdk-devbind.py, from script/mtl_build_dpdk.sh) kmod

bind and reset need write access to the sysfs files of the DMA devices and of
vfio-pci, or root: see doc/development/ci_runner_setup.md. Only root can load
vfio-pci.

OPTIONS:
	-h, --help	Show this help message

Commands:
	bind [port...]	Bind DMA devices on the NUMA node of each port to
			vfio-pci. Without a port, bind them on each NUMA node.
	get <port...>	Print the DMA devices on vfio-pci on the NUMA node of
			each port, in the format of the --dma_dev argument.
	reset [port...]	Unbind each DMA device on the NUMA node of each port
			from vfio-pci, then bind as "bind" does. A device that
			a process holds stays bound. Without a port, reset
			each NUMA node.

ENVIRONMENT:
	DMA_CHANNELS		DMA devices to bind on one NUMA node (default: 2)
	MTL_INSTALL_PREFIX	The MTL prefix: find dpdk-devbind.py in its dpdk
				sibling first (default: <repo>/.local_install/mtl,
				or the prefix of an installed mtl_dma_setup.sh)

EXAMPLES:
	${script_name} bind 0000:af:00.0
	${script_name} bind
	${script_name} reset
	RxTxApp --dma_dev \$(${script_name} get 0000:af:01.0) ...
EOF
}

# Prints "<bdf> <numa node> <driver> <ioat|idxd>" for each Intel DMA device.
# The driver is "-" if the device has no driver.
dma_devices() {
	local dev vendor id kind driver numa
	for dev in "${SYSFS_PCI_DEVICES}"/*; do
		read -r vendor <"${dev}/vendor"
		[ "${vendor}" = 0x8086 ] || continue
		read -r id <"${dev}/device"
		id=${id#0x}
		if [[ " ${IOAT_IDS} " == *" ${id} "* ]]; then
			kind=ioat
		elif [[ " ${IDXD_IDS} " == *" ${id} "* ]]; then
			kind=idxd
		else
			continue
		fi
		driver=-
		[ ! -e "${dev}/driver" ] || driver=$(basename "$(readlink -f "${dev}/driver")")
		read -r numa <"${dev}/numa_node"
		echo "$(basename "${dev}") ${numa} ${driver} ${kind}"
	done
}

# Prints the DMA devices on NUMA node $1: first the devices on vfio-pci, then
# the devices with no driver, then the devices on a kernel driver.
node_devices() {
	dma_devices | awk -v numa="$1" '$2 == numa {
		print ($3 == "vfio-pci" ? 0 : ($3 == "-" ? 1 : 2)), $0
	}' | sort -s -n -k1,1 | cut -d' ' -f2-
}

# Prints the devices of node_devices whose driver this account can change.
own_devices() {
	local bdf rest
	while read -r bdf rest; do
		[ ! -w "${SYSFS_PCI_DEVICES}/${bdf}/driver_override" ] || echo "${bdf} ${rest}"
	done < <(node_devices "$1")
}

# Prints the NUMA node of port $1.
port_numa() {
	local dev="${SYSFS_PCI_DEVICES}/$1"
	if [ -e "/sys/class/net/$1/device" ]; then
		dev="/sys/class/net/$1/device"
	elif [ ! -e "${dev}" ]; then
		dev="${SYSFS_PCI_DEVICES}/0000:$1"
	fi
	if [ ! -e "${dev}/numa_node" ]; then
		log_error "$1 is not a PCI address or an interface name."
		return 1
	fi
	cat "${dev}/numa_node"
}

# Prints each NUMA node of the ports $@ one time. Without a port, prints each
# NUMA node that has a DMA device.
numa_nodes() {
	local port
	if [ $# -eq 0 ]; then
		dma_devices | awk '{print $2}' | sort -un
		return
	fi
	for port in "$@"; do
		port_numa "${port}" || return 1
	done | sort -un
}

# True when vfio-pci refuses a device of kind $1: Intel DSA is on its denylist. The
# kernel reads disable_denylist only when it loads the module (doc/features/dma.md).
denylisted() {
	[ "$1" = idxd ] && [ "$(cat /sys/module/vfio_pci/parameters/disable_denylist 2>/dev/null)" = N ]
}

check_denylist() {
	denylisted "$1" || return 0
	log_error "vfio-pci has its denylist on, so it cannot bind Intel DSA. As root, set the option and reboot:"
	log_error "  echo 'options vfio-pci disable_denylist=1 disable_idle_d3=1' >/etc/modprobe.d/vfio-pci.conf"
	return 1
}

# Binds DMA_CHANNELS DMA devices on NUMA node $1 to vfio-pci.
bind_node() {
	local numa=$1 bdf driver kind dev node bound=()
	# A host can give each account its own DMA devices.
	while read -r bdf _ driver kind; do
		if [ "${driver}" != vfio-pci ]; then
			check_denylist "${kind}" || return 1
			dev="${SYSFS_PCI_DEVICES}/${bdf}"
			# needs permission: write to driver_override, unbind and bind of the drivers
			dpdk-devbind.py -b vfio-pci "${bdf}"
			# dpdk-devbind.py exits 0 also when the kernel refuses the bind.
			if [ "$(basename "$(readlink -f "${dev}/driver")")" != vfio-pci ]; then
				[ "$(cat "${dev}/driver_override" 2>/dev/null)" != vfio-pci ] || echo >"${dev}/driver_override"
				log_error "DMA ${bdf} is not on vfio-pci after dpdk-devbind.py -b. Look at dmesg."
				return 1
			fi
		fi
		bound+=("${bdf}")
	done < <(own_devices "${numa}" | head -n "${DMA_CHANNELS}")

	# udev gives /dev/vfio/<group>, which the bind made, to the account.
	udevadm settle --timeout=10 || true
	for bdf in "${bound[@]}"; do
		node=$(vfio_node "${bdf}")
		if [ -e "${node}" ] && [ ! -w "${node}" ]; then
			log_error "DMA ${bdf} is on vfio-pci, but $(id -un) cannot open ${node}. Give the account this right (doc/development/ci_runner_setup.md)."
			return 1
		fi
	done

	if [ "${#bound[@]}" -lt "${DMA_CHANNELS}" ]; then
		log_warning "NUMA node ${numa} has ${#bound[@]} of ${DMA_CHANNELS} DMA devices."
	fi
	if [ "${#bound[@]}" -gt 0 ]; then
		log_success "NUMA node ${numa}: DMA ${bound[*]} on vfio-pci"
	fi
}

# Prints the VFIO node of DMA device $1.
vfio_node() {
	echo "${VFIO_DIR}/$(basename "$(readlink -f "${SYSFS_PCI_DEVICES}/$1/iommu_group")")"
}

# Returns 0 if this account cannot open DMA device $1: the kernel lets only one
# process open a VFIO group. An open of a node that is not there would make a file.
dma_in_use() {
	local node
	node=$(vfio_node "$1")
	[ -e "${node}" ] && ! { : <>"${node}"; } 2>/dev/null
}

# Unbinds each DMA device on NUMA node $1 from vfio-pci, except a device in use
# and a DSA device that the denylist of vfio-pci would not let bind again.
unbind_node() {
	local numa=$1 bdf driver kind
	while read -r bdf _ driver kind; do
		[ "${driver}" = vfio-pci ] || continue
		if dma_in_use "${bdf}"; then
			log_warning "DMA ${bdf} is in use, or $(id -un) cannot open it. It stays on vfio-pci."
			continue
		fi
		if denylisted "${kind}"; then
			log_warning "DMA ${bdf} stays on vfio-pci: the denylist of vfio-pci would stop a new bind."
			continue
		fi
		dpdk-devbind.py -u "${bdf}"
	done < <(own_devices "${numa}")
}

# Prints the DMA devices on vfio-pci on the NUMA nodes $@ that this account can
# use, separated by commas.
get_devices() {
	local numa bdf driver node list=() refused=()
	for numa in "$@"; do
		while read -r bdf _ driver _; do
			[ "${driver}" = vfio-pci ] || continue
			node=$(vfio_node "${bdf}")
			if [ -w "${node}" ]; then list+=("${bdf}"); else refused+=("${node}"); fi
		done < <(node_devices "${numa}")
	done
	if [ "${#list[@]}" -eq 0 ] && [ "${#refused[@]}" -gt 0 ]; then
		log_error "$(id -un) cannot open ${refused[*]}. Give the account this right (doc/development/ci_runner_setup.md), or run this command and the application as root."
		return 1
	fi
	if [ "${#list[@]}" -eq 0 ]; then
		log_error "No DMA device is on vfio-pci on NUMA node $*. Run: ${script_name} bind <port>"
		return 1
	fi
	local IFS=,
	echo "${list[*]}"
}

main() {
	local cmd="${1:-}" nodes=() numa out

	case "${cmd}" in
	-h | --help)
		show_help
		return 0
		;;
	bind | get | reset) shift ;;
	*)
		log_error "Unknown command: ${cmd}"
		show_help >&2
		return 2
		;;
	esac

	if [ "${cmd}" = get ] && [ $# -eq 0 ]; then
		log_error "get needs a port."
		return 2
	fi
	out=$(numa_nodes "$@") || return 1
	[ -z "${out}" ] || mapfile -t nodes <<<"${out}"

	if [ "${cmd}" = get ]; then
		get_devices "${nodes[@]}"
		return
	fi

	mtl_dpdk_tools_path
	require_commands dpdk-devbind.py:dpdk modprobe:kmod || return 1
	: "${DMA_CHANNELS:=2}"

	if [ "${#nodes[@]}" -eq 0 ]; then
		log_warning "This platform shows no Intel DMA device. Enable CBDMA or DSA in the BIOS."
		return 0
	fi
	if [ -z "$(for numa in "${nodes[@]}"; do own_devices "${numa}"; done)" ]; then
		log_error "$(id -un) cannot write driver_override of a DMA device on NUMA node ${nodes[*]}. Give the account this right (doc/development/ci_runner_setup.md), or run the script as root."
		return 1
	fi
	require_vfio_pci || return 1
	for numa in "${nodes[@]}"; do
		[ "${cmd}" != reset ] || unbind_node "${numa}"
		bind_node "${numa}"
	done
}

(return 0 2>/dev/null) && sourced=1 || sourced=0
if [ "${sourced}" -eq 0 ]; then
	main "$@"
fi
