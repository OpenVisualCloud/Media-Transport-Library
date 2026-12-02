#!/bin/bash

# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation

set -euo pipefail

script_name="$(basename "${BASH_SOURCE[0]}")"
# The installed bin/mtl_host_setup is a link to share/mtl/script/mtl_host_setup.sh.
script_folder="$(dirname -- "$(readlink -f -- "${BASH_SOURCE[0]}")")"
# shellcheck disable=SC1091
. "${script_folder}/mtl_common.sh"

HOST_CONF=/etc/mtl/host.conf
HUGEPAGES_CONF=/etc/tmpfiles.d/90-mtl-hugepages.conf
HUGEPAGES_NR=kernel/mm/hugepages/hugepages-2048kB/nr_hugepages
MEMLOCK_CONF=/etc/security/limits.d/90-mtl-memlock.conf
VFIO_RULES=/etc/udev/rules.d/10-mtl-vfio.rules
GRUB_CONF=/etc/default/grub.d/99-mtl-iommu.cfg
PORTS_UNIT=/etc/systemd/system/mtl-ports.service
MANAGER_UNIT=/etc/systemd/system/mtl-manager.service
VFIO_GID=2110

show_help() {
	cat <<EOF
Usage: ${script_name} [OPTIONS]

Set up the host to run MTL, one time: the IOMMU, the VFIO access of your
user, the hugepages, the NIC ports and the MtlManager service. Each part
also comes back after a reboot, so you do not do it again. Run it as your
own user; it uses sudo. A second run changes only what is missing.

The BIOS must have VT-d (Intel) or AMD-Vi (AMD) on; the script checks it.
When the script changes the kernel command line, it tells you to reboot.
With no IOMMU and no port, it does the other parts: MTL can then run only
its kernel socket and AF_XDP backends.

OPTIONS:
	-p, --port BDF		A NIC port for MTL; give it once for each port. "auto"
				takes each Intel port (ice PF, ixgbe, igc, iavf VF) that
				the host does not use. An E810 or E830 PF keeps its
				kernel network and gets VFs on the DPDK PMD (6, or
				BDF:N for N); another port, also a VF, goes to the
				DPDK PMD itself. The ports are kept in ${HOST_CONF},
				each with its PCI ID and the MAC address of a plain
				port: the boot binds no port whose device changed.
				The script refuses a port that the host uses, also
				through a VF: an IP address, the default route, a
				bridge, a bond, a VLAN, a VF in another network
				namespace, or a VFIO device that a process holds open
	    --hugepages N	The 2 MiB hugepages to keep, at most a quarter of the
				memory (default: the count of a former run, else the
				current count, at least 2048; never fewer than now)
	    --check		Print the state of each part and change nothing.
				Exit 0 when the host is ready
	    --apply		Bind the ports of ${HOST_CONF}: the boot service
				runs it
	-h, --help		Show this help message

ENVIRONMENT:
	MTL_PORTS		Ports, as --port, separated by spaces or commas
	MTL_HUGEPAGES		As --hugepages

REQUIRED PACKAGES (Debian/Ubuntu):
	iproute2 udev systemd passwd (usermod, groupadd) libc-bin (getent)
	MTL installed with build.sh, for the boot service of the ports

EXAMPLES:
	${script_name} --check
	${script_name} --port 0000:af:00.0             # an E810: 6 VFs
	${script_name} --port 0000:32:00.0 --port 0000:32:00.1
EOF
}

# The user who runs MTL: the caller of sudo, else the current user.
mtl_user() {
	if [ -n "${SUDO_USER:-}" ] && [ "${SUDO_USER}" != root ]; then
		echo "${SUDO_USER}"
	else
		id -un
	fi
}

cpu_vendor() {
	if grep -q GenuineIntel /proc/cpuinfo; then
		echo intel
	elif grep -q AuthenticAMD /proc/cpuinfo; then
		echo amd
	else
		echo other
	fi
}

# The kernel arguments that the IOMMU needs and /proc/cmdline does not have.
missing_iommu_args() {
	local arg args="iommu=pt"
	[ "$(cpu_vendor)" != intel ] || args="intel_iommu=on ${args}"
	for arg in ${args}; do
		grep -qw -- "${arg}" /proc/cmdline || printf '%s ' "${arg}"
	done
}

iommu_active() {
	[ -n "$(ls -A "${SYS_ROOT:-/sys}/kernel/iommu_groups" 2>/dev/null)" ]
}

# The firmware gives the IOMMU to the kernel in an ACPI table: DMAR (Intel
# VT-d) or IVRS (AMD-Vi). Without it, no kernel argument can turn it on.
firmware_iommu() {
	local tables=${SYS_ROOT:-/sys}/firmware/acpi/tables
	[ -e "${tables}/DMAR" ] || [ -e "${tables}/IVRS" ] || iommu_active
}

# Adds the missing IOMMU arguments to the kernel command line of the next boot.
set_iommu_args() {
	local args=$1
	if command_exists update-grub || [ -d /etc/default/grub.d ]; then
		as_root mkdir -p /etc/default/grub.d
		# GRUB expands its own variable when it reads the file.
		# shellcheck disable=SC2016
		printf '# MTL (%s): the IOMMU for VFIO\nGRUB_CMDLINE_LINUX_DEFAULT="${GRUB_CMDLINE_LINUX_DEFAULT} %s"\n' \
			"${script_name}" "${args% }" | as_root tee "${GRUB_CONF}" >/dev/null
		if command_exists update-grub; then
			as_root update-grub
		else
			as_root grub2-mkconfig -o /boot/grub2/grub.cfg
		fi
	elif command_exists grubby; then
		as_root grubby --update-kernel=ALL --args="${args% }"
	else
		log_error "No GRUB found. Add '${args% }' to the kernel command line of your boot loader, and reboot."
		return 1
	fi
}

set_vfio_access() {
	local user=$1 group=vfio owner
	if ! getent group vfio >/dev/null; then
		owner=$(getent group "${VFIO_GID}" | cut -d: -f1 || true)
		if [ -z "${owner}" ]; then
			as_root groupadd -g "${VFIO_GID}" vfio
		else
			log_warning "The GID ${VFIO_GID} has the group ${owner}: the group vfio gets another GID, so a container user with GID ${VFIO_GID} has no VFIO access."
			as_root groupadd vfio
		fi
	fi
	if ! id -nG "${user}" | tr ' ' '\n' | grep -qx "${group}"; then
		as_root usermod -aG "${group}" "${user}"
		NEED_RELOGIN=1
	fi
	printf 'SUBSYSTEM=="vfio", GROUP="%s", MODE="0660"\n' "${group}" | as_root tee "${VFIO_RULES}" >/dev/null
	printf '@%s soft memlock unlimited\n@%s hard memlock unlimited\n' "${group}" "${group}" |
		as_root tee "${MEMLOCK_CONF}" >/dev/null
	as_root udevadm control --reload-rules
	as_root udevadm trigger --subsystem-match=vfio
}

# The 2 MiB hugepages, not vm.nr_hugepages: that one counts pages of the
# default size, which is 1 GiB with default_hugepagesz=1G.
hugepages_sys() {
	echo "${SYS_ROOT:-/sys}/${HUGEPAGES_NR}"
}

hugepages_conf() {
	printf '# MTL (%s): 2 MiB hugepages for DPDK\nw /sys/%s - - - - %s\n' "${script_name}" "${HUGEPAGES_NR}" "$1"
}

kept_hugepages() {
	[ ! -f "${HUGEPAGES_CONF}" ] || awk '$1 == "w" {print $NF; exit}' "${HUGEPAGES_CONF}"
}

# hugepages_count <count>: the given count, else max(kept or 2048, current).
hugepages_count() {
	local kept now
	kept=$(kept_hugepages)
	now=$(cat "$(hugepages_sys)" 2>/dev/null || echo 0)
	if [ -n "$1" ]; then
		echo "$1"
	else
		kept=${kept:-2048}
		echo $((now > kept ? now : kept))
	fi
}

# set_hugepages <count> <explicit 0|1>: at most a quarter of the memory, but
# with no count given, never fewer than the kernel has now.
set_hugepages() {
	local count=$1 max now got
	max=$(awk '/MemTotal/ {print int($2 / 4 / 2048)}' /proc/meminfo)
	now=$(cat "$(hugepages_sys)" 2>/dev/null || echo 0)
	[ "$2" = 1 ] || [ "${now}" -le "${max}" ] || max=${now}
	if [ "${count}" -gt "${max}" ]; then
		log_warning "${count} hugepages are more than a quarter of the memory: the script keeps ${max}."
		count=${max}
	fi
	hugepages_conf "${count}" | as_root tee "${HUGEPAGES_CONF}" >/dev/null
	echo "${count}" | as_root tee "$(hugepages_sys)" >/dev/null
	got=$(cat "$(hugepages_sys)")
	[ "${got}" -ge "${count}" ] ||
		log_warning "The kernel gave ${got} of ${count} hugepages now: the memory is fragmented. After a reboot, it gives all."
}

# port_bdf <BDF[:N] [ID]>: the BDF; port_vfs: N, empty for a port that goes to DPDK itself.
port_bdf() {
	if [[ "${1%% *}" =~ ^(.+\.[0-7]):([0-9]+)$ ]]; then echo "${BASH_REMATCH[1]}"; else echo "${1%% *}"; fi
}
port_vfs() {
	if [[ "${1%% *}" =~ ^(.+\.[0-7]):([0-9]+)$ ]]; then echo "${BASH_REMATCH[2]}"; fi
}

# port_id <BDF>: the PCI ID "<vendor>:<device>" (8086:1592); empty for no device.
port_id() {
	local dev=${SYS_ROOT:-/sys}/bus/pci/devices/$1 vendor device
	vendor=$(cat "${dev}/vendor" 2>/dev/null) && device=$(cat "${dev}/device" 2>/dev/null) || return 0
	echo "${vendor#0x}:${device#0x}"
}

port_format_ok() {
	[[ "$1" =~ ^[0-9a-f]{4}:[0-9a-f]{2}:[0-9a-f]{2}\.[0-7](:[1-9][0-9]*)?$ ]]
}

pci_driver() {
	local link=${SYS_ROOT:-/sys}/bus/pci/devices/$1/driver
	if [ -e "${link}" ]; then basename "$(readlink "${link}")"; else echo none; fi
}

total_vfs() {
	cat "${SYS_ROOT:-/sys}/bus/pci/devices/$1/sriov_totalvfs" 2>/dev/null || echo 0
}

# port_kind <BDF>: e800 for an ice PF that can make VFs, else pf.
port_kind() {
	if [ "$(pci_driver "$1")" = ice ] && [ "$(total_vfs "$1")" -gt 0 ]; then
		echo e800
	else
		echo pf
	fi
}

# port_netdevs <BDF>: the network interfaces of a PCI device, also those of a
# child device: a virtio NIC has its interface under virtioN.
port_netdevs() {
	local sys=${SYS_ROOT:-/sys} pci netdev dev
	pci=$(readlink -f "${sys}/bus/pci/devices/$1") || return 0
	[ -e "${pci}" ] || return 0
	for netdev in "${sys}"/class/net/*; do
		dev=$(readlink -f "${netdev}/device" 2>/dev/null) || continue
		[[ "${dev}" == "${pci}" || "${dev}" == "${pci}"/* ]] && echo "${netdev##*/}"
	done
	return 0
}

# netdev_up <interface>: in use, or UP with no address: ptp4l or AF_XDP can use it.
netdev_up() {
	netdev_in_use "$1" || [ -n "$(ip -o link show dev "$1" up 2>/dev/null)" ]
}

# vfio_held <BDF>: a process holds the VFIO group or the iommufd device file of the device.
vfio_held() {
	local dev=${SYS_ROOT:-/sys}/bus/pci/devices/$1 group cdev names=()
	if [ -e "${dev}/iommu_group" ]; then
		group=$(basename "$(readlink -f "${dev}/iommu_group")")
		names=(-lname "/dev/vfio/${group}" -o -lname "/dev/vfio/noiommu-${group}")
	fi
	for cdev in "${dev}"/vfio-dev/vfio*; do
		[ -e "${cdev}" ] || continue
		[ "${#names[@]}" -eq 0 ] || names+=(-o)
		names+=(-lname "/dev/vfio/devices/${cdev##*/}")
	done
	[ "${#names[@]}" -gt 0 ] || return 1
	# find fails when a process exits under it, so only its output counts.
	[ -n "$(as_root find /proc/[0-9]*/fd \( "${names[@]}" \) -print -quit 2>/dev/null || true)" ]
}

# port_in_use <BDF[:N]> [<netdev test>]: the host uses the port or one of its VFs, and on
# DPDK it loses that network (an SSH session). A PF that gets VFs (BDF:N) keeps its own network.
port_in_use() {
	local bdf netdev netdevs virtfn busy=${2:-netdev_in_use}
	bdf=$(port_bdf "$1")
	for virtfn in "${SYS_ROOT:-/sys}/bus/pci/devices/${bdf}"/virtfn*; do
		[ -e "${virtfn}" ] || continue
		! port_in_use "$(basename "$(readlink -f "${virtfn}")")" "${busy}" || return 0
	done
	[ -z "$(port_vfs "$1")" ] || return 1
	netdevs=$(port_netdevs "${bdf}")
	for netdev in ${netdevs}; do
		! "${busy}" "${netdev}" || return 0
	done
	case "$(pci_driver "${bdf}")" in
	vfio-pci) vfio_held "${bdf}" ;;
	none) return 1 ;;
	# A VF on a kernel driver with no interface here has it in another network namespace.
	*) [ -z "${netdevs}" ] && [ -e "${SYS_ROOT:-/sys}/bus/pci/devices/${bdf}/physfn" ] ;;
	esac
}

# port_mac <BDF>: the MAC address of the kernel interface of a port; empty for
# none, and for a VF, whose address its PF can change.
port_mac() {
	local netdev
	case "$(pci_driver "$1")" in iavf | ixgbevf) return 0 ;; esac
	netdev=$(port_netdevs "$1" | head -n 1)
	[ -z "${netdev}" ] || cat "${SYS_ROOT:-/sys}/class/net/${netdev}/address" 2>/dev/null || true
}

# port_entry <BDF[:N]>: the ${HOST_CONF} line "BDF[:N] ID [mac=MAC]" of a new
# port; an E800 PF gets :N (default 6), a plain port the MAC of its interface.
port_entry() {
	local bdf vfs id mac="" kept
	port_format_ok "$1" || {
		log_error "$1: give the PCI address as 0000:af:00.0, or 0000:af:00.0:4 for an E810 or E830 PF with 4 VFs."
		return 1
	}
	bdf=$(port_bdf "$1")
	vfs=$(port_vfs "$1")
	[ -d "${SYS_ROOT:-/sys}/bus/pci/devices/${bdf}" ] || {
		log_error "${bdf} is not a PCI device. 'mtl_nicctl list all' lists the NIC ports."
		return 1
	}
	id=$(port_id "${bdf}")
	# The line of a kept port of this device: a run with no :N or no MAC keeps them.
	kept=$(awk -v bdf="${bdf}" -v id="${id}" '{split($1, f, ":")} f[1] ":" f[2] ":" f[3] == bdf && $2 == id {print; exit}' "${HOST_CONF}" 2>/dev/null || true)
	if [ "$(port_kind "${bdf}")" = e800 ]; then
		vfs=${vfs:-$(port_vfs "${kept}")}
		set -- "${bdf}:${vfs:-6}"
		if [ "${vfs:-6}" -gt "$(total_vfs "${bdf}")" ]; then
			log_error "$1: ${bdf} can make at most $(total_vfs "${bdf}") VFs."
			return 1
		fi
	elif [ -n "${vfs}" ]; then
		log_error "$1: only an E810 or E830 PF on ice gets VFs."
		return 1
	fi
	# MTL uses a kept port through vfio-pci; on a kernel driver, the host can use it.
	if ! { [ -n "${kept}" ] && ! port_bdfs "$1" | grep -qv ' vfio-pci$'; } && port_in_use "$1"; then
		log_error "${bdf} is in use by the host, also through a VF: an IP address, the default route, a bridge, a bond, a VLAN, a VF in another network namespace, or a VFIO device that a process holds open. Give MTL another port."
		return 1
	fi
	if [ -z "$(port_vfs "$1")" ]; then
		mac=$(port_mac "${bdf}")
		[ -n "${mac}" ] || mac=$(sed -n 's/.* mac=\([^ ]*\).*/\1/p' <<<"${kept}")
	fi
	echo "$1${id:+ ${id}}${mac:+ mac=${mac}}"
}

# port_bdfs <BDF[:N]>: "<BDF> <driver>" of each device that MTL uses on the
# port: the VFs for BDF:N, else the port itself.
port_bdfs() {
	local bdf virtfn vf
	bdf=$(port_bdf "$1")
	if [ -n "$(port_vfs "$1")" ]; then
		for virtfn in "${SYS_ROOT:-/sys}/bus/pci/devices/${bdf}"/virtfn*; do
			[ -e "${virtfn}" ] || continue
			vf=$(basename "$(readlink -f "${virtfn}")")
			echo "${vf} $(pci_driver "${vf}")"
		done
	else
		echo "${bdf} $(pci_driver "${bdf}")"
	fi
}

# merged_ports <entries>: the lines of ${HOST_CONF} and the new entries, one on each
# line, one time each by BDF and the last one wins: a new --port adds to the kept
# ports, and a run with none keeps them.
merged_ports() {
	{
		[ ! -f "${HOST_CONF}" ] || grep -v -e '^#' -e '^$' "${HOST_CONF}"
		[ -z "$1" ] || echo "$1"
	} | awk 'NF {split($1, f, ":"); bdf = f[1] ":" f[2] ":" f[3]; if (!(bdf in seen)) order[++n] = bdf
		$1 = $1; seen[bdf] = $0}
		END {for (i = 1; i <= n; i++) print seen[order[i]]}' | sort
}

# auto_ports: each port that MTL can take: an Intel port of the drivers that
# MTL supports (an ice PF, ixgbe, igc, an iavf VF in a VM, or a port on
# vfio-pci already) that the host does not use, with no interface UP. A VF
# of a PF of this host goes with its PF.
auto_ports() {
	local dev driver entry
	for dev in "${SYS_ROOT:-/sys}"/bus/pci/devices/*; do
		[ "$(cat "${dev}/vendor" 2>/dev/null)" = 0x8086 ] || continue
		[ ! -e "${dev}/physfn" ] || continue
		entry=${dev##*/}
		driver=$(pci_driver "${entry}")
		case "${driver}" in
		ice)
			[ "$(port_kind "${entry}")" = e800 ] || continue
			entry+=":6"
			;;
		ixgbe | igc | iavf) ;;
		vfio-pci) [[ "$(cat "${dev}/class")" == 0x0200* ]] || continue ;;
		*) continue ;;
		esac
		port_in_use "${entry}" netdev_up || echo "${dev##*/}"
	done
}

# apply_port <BDF[:N]>: binds one port of ${HOST_CONF}: BDF:N gets N VFs on
# vfio-pci, BDF goes to vfio-pci itself. Prints the BDFs that MTL then uses.
apply_port() {
	local bdf count numvfs
	port_format_ok "$1" || {
		log_error "$1: not a port (BDF or BDF:N)."
		return 1
	}
	bdf=$(port_bdf "$1")
	count=$(port_vfs "$1")
	[ -d "${SYS_ROOT:-/sys}/bus/pci/devices/${bdf}" ] || {
		log_error "${bdf}: no such PCI device."
		return 1
	}
	if [ -n "${count}" ]; then
		numvfs=$(cat "${SYS_ROOT:-/sys}/bus/pci/devices/${bdf}/sriov_numvfs" 2>/dev/null || echo 0)
		if [ "${numvfs}" != "${count}" ] || grep -qv ' vfio-pci$' <<<"$(port_bdfs "$1")"; then
			if port_in_use "$1"; then
				log_warning "${bdf}: the host or a process uses its VFs, so its ${numvfs} VFs stay, not ${count} on vfio-pci."
			else
				as_root "${script_folder}/mtl_nicctl.sh" create_vf "${bdf}" "${count}" >&2 </dev/null || return 1
			fi
		fi
	elif [ "$(pci_driver "${bdf}")" != vfio-pci ]; then
		if port_in_use "$1"; then
			log_error "${bdf} is in use by the host: it stays on its kernel driver."
			return 1
		fi
		as_root "${script_folder}/mtl_nicctl.sh" bind_pmd "${bdf}" >&2 </dev/null || return 1
	fi
	port_bdfs "$1" | cut -d' ' -f1
}

# --apply, from the boot service: wait for the drivers, then bind each port.
# The boot has no address or route yet, so the PCI ID and the MAC address of a
# plain port are the checks that a card change did not move another NIC (the
# SSH NIC) to the BDF.
apply_ports() {
	local port id mac now bdf dev bdfs fault=0 deadline=$((SECONDS + 60)) netdev_wait
	[ -f "${HOST_CONF}" ] || return 0
	while read -r port id mac _ <&3 || [ -n "${port}" ]; do
		[[ -z "${port}" || "${port}" == "#"* ]] && continue
		bdf=$(port_bdf "${port}")
		now=$(port_id "${bdf}")
		if [ -z "${id}" ]; then
			log_error "Port ${port}: ${HOST_CONF} gives no PCI ID, so MTL does not bind it: a card change can move the bus numbers. Give the port again with --port."
			fault=1
			continue
		elif [ "${id}" != "${now}" ]; then
			log_error "Port ${port}: the PCI device is ${now:-missing}, not ${id}: a card change can move the bus numbers. MTL does not bind it; give the port again with --port."
			fault=1
			continue
		fi
		dev=${SYS_ROOT:-/sys}/bus/pci/devices/${bdf}
		while [ -d "${dev}" ] && [ ! -e "${dev}/driver" ] && [ "${SECONDS}" -lt "${deadline}" ]; do
			sleep 1
		done
		# A kernel NIC driver makes its interface after the probe (iavf some
		# seconds later). Bind it when that is done, not in the middle; an iavf
		# that cannot talk to its PF makes none, so do not wait long.
		case "$(pci_driver "${bdf}")" in
		ice | iavf | ixgbe | igc)
			netdev_wait=$((SECONDS + 5 < deadline ? SECONDS + 5 : deadline))
			while [ -z "$(ls -A "${dev}/net" 2>/dev/null)" ] && [ "${SECONDS}" -lt "${netdev_wait}" ]; do
				sleep 1
			done
			;;
		esac
		now=$(port_mac "${bdf}")
		if [[ "${mac}" == mac=* && -n "${now}" && "${now}" != "${mac#mac=}" ]]; then
			log_error "Port ${port}: its interface has the MAC address ${now}, not ${mac#mac=}: another card of the same model can be at the BDF. MTL does not bind it; give the port again with --port."
			fault=1
			continue
		fi
		# With no interface, the MAC check cannot run: only a port that MTL already has is safe.
		if [[ "${mac}" == mac=* && -z "${now}" && "$(pci_driver "${bdf}")" != vfio-pci ]]; then
			log_error "Port ${port}: it has no interface, so MTL cannot check its MAC address ${mac#mac=}. MTL does not bind it; read 'mtl_nicctl list all', then give the port again with --port."
			fault=1
			continue
		fi
		if bdfs=$(apply_port "${port}"); then
			log_info "Port ${port}: MTL uses $(xargs <<<"${bdfs}")"
		else
			log_error "Port ${port}: not bound."
			fault=1
		fi
	done 3<"${HOST_CONF}"
	return "${fault}"
}

# unit_path <path>: the path for ExecStart=, with % and $ escaped for systemd.
unit_path() {
	local path=${1//%/%%}
	echo "${path//\$/\$\$}"
}

# trusted_file <path>: root owns the file and each directory above it, and no
# group or other user can write them: a root unit can run it.
trusted_file() {
	local path info
	path=$(readlink -f -- "$1") || return 1
	while :; do
		info=$(stat -c '%u %a' -- "${path}" 2>/dev/null) || return 1
		[ "${info%% *}" = 0 ] && (((8#${info#* } & 8#022) == 0)) || return 1
		[ "${path}" != / ] || return 0
		path=$(dirname -- "${path}")
	done
}

# untrusted <path>: log that a root unit does not run <path>.
untrusted() {
	log_error "$1 must be owned by root and writable by root only, also each directory above it, because a root service runs it. The script makes no service for it. Install MTL in the system with build.sh."
}

install_units() {
	local self manager fault=0 manager_ok=0
	PORTS_UNIT_OK=0
	self=$(command -v mtl_host_setup || true)
	# The unit runs the file that trusted_file checks, not a link to it.
	[ -z "${self}" ] || self=$(readlink -f -- "${self}")
	if [ -n "${PORTS}" ] && [ -z "${self}" ]; then
		log_error "No installed mtl_host_setup in PATH, so the boot does not bind the ports. Install MTL in the system with build.sh, then run mtl_host_setup again. For this boot only: sudo $(readlink -f "${BASH_SOURCE[0]}") --apply"
		fault=1
	elif [ -n "${PORTS}" ] && ! trusted_file "${self}"; then
		untrusted "${self}"
		fault=1
	elif [ -n "${PORTS}" ]; then
		cat <<EOF | as_root tee "${PORTS_UNIT}" >/dev/null
[Unit]
Description=MTL: bind the NIC ports of ${HOST_CONF} to the DPDK PMD
# Early in the boot, before the network: no default dependencies, or the
# implicit After=sysinit.target makes an ordering cycle with cloud-init.
DefaultDependencies=no
After=local-fs.target systemd-udev-trigger.service systemd-modules-load.service
Wants=network-pre.target
Before=network-pre.target shutdown.target
Conflicts=shutdown.target

[Service]
Type=oneshot
RemainAfterExit=yes
TimeoutStartSec=600
ExecStart="$(unit_path "${self}")" --apply

[Install]
WantedBy=multi-user.target
EOF
		PORTS_UNIT_OK=1
	fi
	manager=$(command -v MtlManager || true)
	[ -z "${manager}" ] || manager=$(readlink -f -- "${manager}")
	if [ -n "${manager}" ] && ! trusted_file "${manager}"; then
		untrusted "${manager}"
		fault=1
	elif [ -n "${manager}" ]; then
		cat <<EOF | as_root tee "${MANAGER_UNIT}" >/dev/null
[Unit]
Description=MTL Manager: shares the CPU cores between the MTL processes
After=network.target

[Service]
ExecStart="$(unit_path "${manager}")"
Restart=on-failure

[Install]
WantedBy=multi-user.target
EOF
		manager_ok=1
	else
		log_warning "No MtlManager in PATH: build MTL first (build.sh). The script makes no MtlManager service."
	fi
	as_root systemctl daemon-reload
	if [ "${PORTS_UNIT_OK}" = 1 ] && ! as_root systemctl enable -q mtl-ports.service; then
		log_error "systemctl enable mtl-ports.service failed."
		fault=1
	fi
	if [ "${manager_ok}" = 1 ] && ! as_root systemctl enable -q --now mtl-manager.service; then
		log_error "systemctl enable --now mtl-manager.service failed."
		fault=1
	fi
	return "${fault}"
}

# --check: one line for each part; 0 when each one is ready.
check() {
	local faults=0 user args port id bdfs vfs numvfs now kept
	user=$(mtl_user)
	report() {
		if [ "$2" = ok ]; then log_success "$1"; else
			log_warning "$1"
			faults=$((faults + 1))
		fi
	}
	if firmware_iommu; then report "BIOS: the IOMMU is on" ok; else report "BIOS: no IOMMU (DMAR or IVRS table): turn on VT-d or AMD-Vi" no; fi
	args=$(missing_iommu_args)
	if [ -z "${args}" ] && iommu_active; then report "Kernel: the IOMMU is active" ok; else report "Kernel: the IOMMU is not active (missing: ${args:-none, reboot})" no; fi
	if id -nG "${user}" | tr ' ' '\n' | grep -qx vfio && [ -f "${VFIO_RULES}" ]; then
		report "VFIO: ${user} is in the group vfio" ok
	else report "VFIO: ${user} has no VFIO access" no; fi
	now=$(cat "$(hugepages_sys)" 2>/dev/null || echo 0)
	kept=$(kept_hugepages)
	if [ -z "${kept}" ]; then
		report "Hugepages: ${now} of 2 MiB, not kept after a reboot" no
	elif [ "${now}" -lt "${kept}" ]; then
		report "Hugepages: ${now} of the ${kept} of 2 MiB that a reboot gives" no
	else report "Hugepages: ${now} of 2 MiB, kept after a reboot" ok; fi
	if [ -f "${HOST_CONF}" ]; then
		while read -r port id _ || [ -n "${port}" ]; do
			[[ -z "${port}" || "${port}" == "#"* ]] && continue
			now=$(port_id "$(port_bdf "${port}")")
			if [ -z "${id}" ]; then
				report "Port ${port}: no PCI ID, so the boot does not bind it: give the port again with --port" no
				continue
			elif [ "${id}" != "${now}" ]; then
				report "Port ${port}: the PCI device is ${now:-missing}, not ${id}: give the port again with --port" no
				continue
			fi
			bdfs=$(port_bdfs "${port}")
			vfs=$(port_vfs "${port}")
			numvfs=$(cat "${SYS_ROOT:-/sys}/bus/pci/devices/$(port_bdf "${port}")/sriov_numvfs" 2>/dev/null || echo 0)
			if [ -n "${vfs}" ] && [ "${numvfs}" != "${vfs}" ]; then
				report "Port ${port}: ${numvfs} VFs, not ${vfs}: sudo systemctl restart mtl-ports.service" no
			elif [ -n "${bdfs}" ] && ! grep -qv ' vfio-pci$' <<<"${bdfs}"; then
				report "Port ${port}: MTL uses $(cut -d' ' -f1 <<<"${bdfs}" | tr '\n' ' ')" ok
			else
				report "Port ${port}: not on vfio-pci ($(tr '\n' ' ' <<<"${bdfs:-no VFs}")): sudo systemctl restart mtl-ports.service" no
			fi
		done <"${HOST_CONF}"
		if systemctl is-enabled -q mtl-ports.service 2>/dev/null; then
			report "Boot: mtl-ports.service binds the ports" ok
		else report "Boot: the ports are not bound at boot: mtl-ports.service is not enabled" no; fi
	else report "Ports: none; give them with --port" no; fi
	if systemctl is-active -q mtl-manager.service 2>/dev/null; then report "MtlManager: the service runs" ok; else report "MtlManager: the service does not run" no; fi
	[ "${faults}" -eq 0 ]
}

main() {
	local option hugepages=${MTL_HUGEPAGES:-} explicit=0 user args port ports="" bdfs="" reboot=0 fault=0
	PORTS=$(tr ',' ' ' <<<"${MTL_PORTS:-}")
	NEED_RELOGIN=0
	while [ "$#" -gt 0 ]; do
		option=$1
		case "${option}" in
		-p | --port)
			[ "$#" -ge 2 ] || {
				log_error "${option} needs a BDF"
				exit 1
			}
			PORTS+=" $2"
			shift
			;;
		--hugepages)
			if [ "$#" -lt 2 ] || ! [[ "$2" =~ ^[0-9]+$ ]]; then
				log_error "${option} needs a number"
				exit 1
			fi
			hugepages=$2
			shift
			;;
		--check)
			check
			exit $?
			;;
		--apply)
			apply_ports || exit 1
			exit 0
			;;
		-h | --help)
			show_help
			exit 0
			;;
		*)
			log_error "Unknown option: ${option}"
			show_help
			exit 1
			;;
		esac
		shift
	done
	[[ "${hugepages}" =~ ^[0-9]*$ ]] || {
		log_error "MTL_HUGEPAGES=${hugepages}: give a number"
		exit 1
	}
	require_commands ip:iproute2 udevadm:udev systemctl:systemd usermod:passwd groupadd:passwd getent:libc-bin || exit 1
	user=$(mtl_user)

	if [[ " ${PORTS} " == *" auto "* ]]; then
		PORTS=$(xargs <<<"${PORTS//auto/} $(auto_ports | tr '\n' ' ')")
		log_info "Ports: auto selects ${PORTS:-none}"
	fi
	for port in ${PORTS}; do
		port=$(port_entry "${port}") || exit 1
		ports+="${port}"$'\n'
	done
	PORTS=$(merged_ports "${ports%$'\n'}")
	if [ -n "${PORTS}" ] && ! (mtl_dpdk_tools_path && command_exists dpdk-devbind.py); then
		log_error "No dpdk-devbind.py of DPDK, which binds the ports. Build DPDK with mtl_build_dpdk.sh, or set MTL_INSTALL_PREFIX."
		exit 1
	fi

	if firmware_iommu; then
		args=$(missing_iommu_args)
		if [ -n "${args}" ]; then
			log_info "Kernel command line: add ${args% }"
			set_iommu_args "${args}"
			reboot=1
		elif ! iommu_active; then
			reboot=1
		fi
	elif [ -n "${PORTS}" ]; then
		log_error "The firmware gives no IOMMU (no ACPI DMAR or IVRS table). Turn on VT-d (Intel) or AMD-Vi (AMD) in the BIOS, then run ${script_name} again."
		log_error "In a VM, give the VM a virtual IOMMU, for example 'machine: q35,viommu=intel' on Proxmox."
		exit 1
	else
		log_warning "The firmware gives no IOMMU: MTL can run only its kernel socket or AF_XDP backends. For the DPDK PMD, turn on VT-d (Intel) or AMD-Vi (AMD) in the BIOS (in a VM, a virtual IOMMU), then run ${script_name} again with --port."
	fi

	log_info "VFIO access for ${user}"
	set_vfio_access "${user}"
	[ -z "${hugepages}" ] || explicit=1
	hugepages=$(hugepages_count "${hugepages}")
	log_info "Hugepages: ${hugepages} of 2 MiB"
	set_hugepages "${hugepages}" "${explicit}"

	if [ -n "${PORTS}" ]; then
		as_root mkdir -p "${HOST_CONF%/*}"
		echo "${PORTS}" | as_root tee "${HOST_CONF}" >/dev/null
	fi
	install_units || fault=1

	if [ "${reboot}" = 0 ] && [ "${PORTS_UNIT_OK}" = 1 ]; then
		if ! as_root systemctl restart mtl-ports.service; then
			log_error "mtl-ports.service did not bind each port: journalctl -b -u mtl-ports.service"
			fault=1
		fi
		while read -r port _; do
			bdfs+=" $(port_bdfs "${port}" | cut -d' ' -f1 | xargs)"
		done <<<"${PORTS}"
	fi

	if [ "${fault}" = 0 ]; then
		log_success "The host setup is done. It stays after a reboot."
	else
		log_error "The host setup is not complete: see the errors above."
	fi
	if [ "${reboot}" = 1 ]; then
		log_warning "Reboot now to turn on the IOMMU: sudo reboot. After the reboot, the ports are bound by themselves."
	elif [ "${NEED_RELOGIN}" = 1 ]; then
		log_warning "Log out and in again (or run 'newgrp vfio'), so that ${user} is in the VFIO group."
	fi
	[ -z "${bdfs// /}" ] || log_info "MTL ports:${bdfs}"
	return "${fault}"
}

(return 0 2>/dev/null) && sourced=1 || sourced=0
if [ "${sourced}" -eq 0 ]; then
	main "$@"
fi
