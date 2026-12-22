#!/bin/bash

# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation

set -euo pipefail

script_name="$(basename "${BASH_SOURCE[0]}")"
script_folder="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck disable=SC1091
. "${script_folder}/mtl_common.sh"

SYSFS_PCI_DEVICES="${SYS_ROOT:-/sys}/bus/pci/devices"
UNIT_DIR=/etc/systemd/system
GRUB_DROPIN=/etc/default/grub.d/mtl-isolation.cfg
SYSCTL_FILE=/etc/sysctl.d/90-mtl-numa-balancing.conf
INSTALL_DIR=/usr/local/share/mtl/script
SNIPPET_DIR=/var/lib/vz/snippets

show_help() {
	cat <<EOF
Usage: ${script_name} <command> [args]

Prepare a Linux KVM host for a Windows VM that runs MTL on E810 or E830
ports (doc/platforms/windows_vm.md). The Windows installer of MTL sets up the
guest; this script does the host part. A port is a PCI address
(0000:af:00.0) or an interface name.

REQUIRED PACKAGES (Debian/Ubuntu):
	iproute2 kmod pciutils util-linux (taskset), systemd

OPTIONS:
	-h, --help	Show this help message

Commands:
	check <pf>...	Read only. For each PF: the driver and its version
			against ICE_VER of versions.env, the SR-IOV capability,
			the NUMA node and its CPUs, each VF (MAC, VLAN, trust,
			spoof check, RSS LUT, driver), and the host settings
			that stop vCPUs (kernel.numa_balancing, isolcpus).
	vfs <pf> <n> [--vlan <id>] [--mac <5 bytes>]
			Make n VFs on the PF: each with a fixed MAC
			<5 bytes>:<VF number> (default 02:00:<bus>:<device>:0<function>),
			trust on, spoof check off, and the port VLAN <id>
			(the VM sends untagged; the PF adds the tag). Bind each VF
			to vfio-pci and give it a 512-entry RSS LUT. A VF that a
			VM holds stops the command.
	unit <pf> <n> [--vlan <id>] [--mac <5 bytes>]
			Install and start mtl-win-vfs-<interface>.service: it
			runs "vfs" at each boot, before the VMs start
			(pve-guests.service, libvirtd.service).
	unit <pf> --remove
			Stop and remove that unit. The VFs stay.
	isolate <cpus>	Keep the host off the CPUs of the VM: add nohz_full,
			rcu_nocbs and isolcpus=managed_irq,domain for <cpus> and
			their SMT siblings, and irqaffinity for each other CPU, in
			${GRUB_DROPIN}, then update-grub (or
			proxmox-boot-tool refresh). Also kernel.numa_balancing = 0.
			Restart the host to apply it.
	isolate --remove
			Remove these settings. Restart the host to apply it.
	pin <vmid> <pf> <n>
			Proxmox VE: write ${SNIPPET_DIR}/mtl-pin-<vmid>.sh, a
			hookscript that pins vCPU i of VM <vmid> to its own host
			CPU on the NUMA node of the PF (the first thread of the
			last n cores of the node), and the other QEMU threads to
			the SMT siblings of the 4 cores before them. It prints the
			qm set line for the memory (bound to the same node), the
			affinity and the hookscript.
	vm <vmid> [--ivshmem]
			Proxmox VE: give VM <vmid> the CPU line of the VM guide
			(the Hyper-V enlightenments hv_synic, hv_stimer,
			hv_tlbflush and hv_frequencies with hv_time, hv_relaxed,
			hv_vapic and hv_spinlocks, and cpu-pm=on), and a virtio-net
			management NIC in place of an e1000 one (same MAC; the
			guest needs the NetKVM driver of virtio-win). --ivshmem
			adds the ivshmem-plain device that mtl-ptp-shared-memory-pub
			writes (/run/mtl-ptp/vm<vmid>). Start that tool before the VM,
			as QEMU does not make the directory. Restart the VM to apply it.

ENVIRONMENT:
	SYS_ROOT	The root of sysfs (default: /sys)

EXAMPLES:
	${script_name} check 0000:15:00.0
	sudo ${script_name} vfs ens33f0np0 2 --vlan 151 --mac 02:00:15:09:01
	sudo ${script_name} unit ens33f0np0 2 --vlan 151 --mac 02:00:15:09:01
	sudo ${script_name} pin 191 0000:15:00.0 16
	sudo ${script_name} isolate 32-47
	sudo ${script_name} vm 191 --ivshmem
EOF
}

# The PCI address of port $1 (a PCI address or an interface name).
port_bdf() {
	if [ -e "${SYSFS_PCI_DEVICES}/$1" ]; then
		echo "$1"
	elif [ -e "${SYS_ROOT:-/sys}/class/net/$1/device" ]; then
		basename "$(readlink -f "${SYS_ROOT:-/sys}/class/net/$1/device")"
	else
		log_error "$1 is not a PCI address or an interface name of a PCI port"
		return 1
	fi
}

# The interface name of PCI device $1, or nothing.
bdf_netdev() {
	local d
	for d in "${SYSFS_PCI_DEVICES}/$1"/net/*; do
		[ -e "$d" ] && basename "$d" && return 0
	done
	return 0
}

# The ICE version of versions.env, or nothing.
ice_ver() {
	sed -n 's/^ICE_VER=//p' "${REPO_DIR}/versions.env" 2>/dev/null || true
}

# Prints "<cpu> <core key>" for each CPU of NUMA node $1, by CPU number.
node_cpus() {
	local c t
	for c in "${SYS_ROOT:-/sys}"/devices/system/node/node"$1"/cpu[0-9]*; do
		t="$c/topology"
		echo "${c##*cpu} $(cat "$t/physical_package_id")-$(cat "$t/core_id")"
	done | sort -n
}

check_pf() {
	local bdf drv ver node want vf v total netdev
	bdf=$(port_bdf "$1") || return 1
	netdev=$(bdf_netdev "$bdf")
	drv=$(basename "$(readlink -f "${SYSFS_PCI_DEVICES}/${bdf}/driver" 2>/dev/null)" 2>/dev/null || echo none)
	node=$(cat "${SYSFS_PCI_DEVICES}/${bdf}/numa_node")
	log_info "${bdf}${netdev:+ (${netdev})}: driver ${drv}, NUMA node ${node}"
	if [ "$drv" = ice ]; then
		ver=$(cat /sys/module/ice/version 2>/dev/null || modinfo -F version ice 2>/dev/null || true)
		want=$(ice_ver)
		if [ -z "$ver" ] || [ "$ver" = "$(uname -r)" ]; then
			log_warning "${bdf}: the in-tree ice driver gives a VF no rate limit and no flow rules; use ice ${want} (script/mtl_build_drivers.sh)"
		elif ice_driver_version_ok "$ver" "$want"; then
			log_success "${bdf}: ice ${ver}, as versions.env"
		else
			log_warning "${bdf}: ice ${ver}, versions.env gives ${want}"
		fi
	fi
	if [ -e "${SYSFS_PCI_DEVICES}/${bdf}/sriov_totalvfs" ]; then
		total=$(cat "${SYSFS_PCI_DEVICES}/${bdf}/sriov_totalvfs")
		log_success "${bdf}: SR-IOV, ${total} VFs at most, $(cat "${SYSFS_PCI_DEVICES}/${bdf}/sriov_numvfs") now"
	else
		log_warning "${bdf}: no SR-IOV capability. Check SR-IOV in the firmware setup and the NIC configuration" \
			"(Virtualization Mode). Else give the PF to the VM (doc/platforms/windows_vm.md)."
	fi
	log_info "NUMA node ${node} CPUs: $(cat "${SYS_ROOT:-/sys}/devices/system/node/node${node}/cpulist" 2>/dev/null)"
	for vf in "${SYSFS_PCI_DEVICES}/${bdf}"/virtfn*; do
		[ -e "$vf" ] || continue
		v=$(basename "$(readlink -f "$vf")")
		log_info "  VF ${vf##*virtfn} ${v}: driver $(basename "$(readlink -f "$vf/driver" 2>/dev/null)" 2>/dev/null || echo none)," \
			"RSS LUT $(cat "$vf/rss_lut_vf_attr" 2>/dev/null || echo -)"
	done
	if [ -n "$netdev" ]; then
		ip link show "$netdev" | sed -n 's/^ *\(vf [0-9]*\) .*link\/ether \([0-9a-f:]*\).*/\1 \2 &/p' |
			sed 's/ *vf [0-9]* *link\/ether [0-9a-f:]* brd [0-9a-f:]*,* */ /' | while read -r line; do log_info "  ${line}"; done
	fi
}

check_host() {
	local balance
	balance=$(cat /proc/sys/kernel/numa_balancing 2>/dev/null || echo 0)
	if [ "$balance" != 0 ]; then
		log_warning "kernel.numa_balancing is ${balance}: its scan stops the vCPU threads; set it to 0 in /etc/sysctl.d/"
	else
		log_success "kernel.numa_balancing is 0"
	fi
	if grep -qE '(^| )(isolcpus|nohz_full)=' /proc/cmdline; then
		log_success "kernel command line: $(grep -oE '(isolcpus|nohz_full)=[^ ]*' /proc/cmdline | tr '\n' ' ')"
	else
		log_warning "no isolcpus or nohz_full on the kernel command line: the host can run on the CPUs of the VM"
	fi
}

# True when a process holds the VFIO group of PCI device $1 (a VM uses it).
vfio_held() {
	local group
	group=$(basename "$(readlink -f "${SYSFS_PCI_DEVICES}/$1/iommu_group")")
	[ -n "$(find /proc/[0-9]*/fd \( -lname "/dev/vfio/${group}" -o -lname "/dev/vfio/noiommu-${group}" \) -print -quit 2>/dev/null || true)" ]
}

# Give VF $1 on vfio-pci a 512-entry RSS LUT (out-of-tree ice only).
vf_lut_512() {
	local attr="${SYSFS_PCI_DEVICES}/$1/rss_lut_vf_attr"
	[ -e "$attr" ] || return 0
	[ "$(cat "$attr")" = 512 ] && return 0
	{ echo 512 >"$attr"; } 2>/dev/null || log_warning "$1 keeps its small RSS LUT and at most 16 queue pairs"
}

make_vfs() {
	local bdf=$1 n=$2 vlan=$3 mac=$4 netdev i vf old
	netdev=$(bdf_netdev "$bdf")
	[ -n "$netdev" ] || {
		log_error "${bdf} has no interface: bind it to its kernel driver first"
		return 1
	}
	[ -e "${SYSFS_PCI_DEVICES}/${bdf}/sriov_numvfs" ] || {
		log_error "${bdf} has no SR-IOV capability (${script_name} check ${bdf})"
		return 1
	}
	if [ -z "$mac" ]; then
		mac=$(awk -F'[:.]' '{ printf "02:00:%s:%s:0%s", $2, $3, $4 }' <<<"$bdf")
	fi
	[[ "$mac" =~ ^([0-9a-fA-F]{2}:){4}[0-9a-fA-F]{2}$ ]] || {
		log_error "--mac takes 5 bytes, for example 02:00:15:09:01"
		return 1
	}
	old=$(cat "${SYSFS_PCI_DEVICES}/${bdf}/sriov_numvfs")
	if [ "$old" != "$n" ]; then
		for vf in "${SYSFS_PCI_DEVICES}/${bdf}"/virtfn*; do
			[ -e "$vf" ] || continue
			if vfio_held "$(basename "$(readlink -f "$vf")")"; then
				log_error "a process (a VM?) holds $(basename "$(readlink -f "$vf")"): stop it first"
				return 1
			fi
		done
		[ "$old" = 0 ] || echo 0 >"${SYSFS_PCI_DEVICES}/${bdf}/sriov_numvfs"
		echo "$n" >"${SYSFS_PCI_DEVICES}/${bdf}/sriov_numvfs"
	fi
	ip link set "$netdev" up
	for ((i = 0; i < n; i++)); do
		vf=$(basename "$(readlink -f "${SYSFS_PCI_DEVICES}/${bdf}/virtfn${i}")")
		if vfio_held "$vf"; then
			log_info "VF ${i} ${vf}: a VM holds it, no change"
			continue
		fi
		ip link set "$netdev" vf "$i" mac "${mac}:$(printf '%02x' "$i")" trust on spoofchk off vlan "${vlan:-0}"
		if [ "$(basename "$(readlink -f "${SYSFS_PCI_DEVICES}/${vf}/driver" 2>/dev/null)" 2>/dev/null)" != vfio-pci ]; then
			modprobe vfio-pci
			echo vfio-pci >"${SYSFS_PCI_DEVICES}/${vf}/driver_override"
			[ ! -e "${SYSFS_PCI_DEVICES}/${vf}/driver" ] || echo "$vf" >"${SYSFS_PCI_DEVICES}/${vf}/driver/unbind"
			echo "$vf" >/sys/bus/pci/drivers_probe
		fi
	done
	# The unbind of iavf resets the VF about 150 ms later, and ice 2.7.6 takes no
	# lock for a LUT write that the reset takes: wait for it.
	sleep 2
	for ((i = 0; i < n; i++)); do
		vf=$(basename "$(readlink -f "${SYSFS_PCI_DEVICES}/${bdf}/virtfn${i}")")
		vfio_held "$vf" || vf_lut_512 "$vf"
		log_success "VF ${i} ${vf}: MAC ${mac}:$(printf '%02x' "$i"), VLAN ${vlan:-none}, trust on, spoof check off," \
			"$(basename "$(readlink -f "${SYSFS_PCI_DEVICES}/${vf}/driver")"), RSS LUT $(cat "${SYSFS_PCI_DEVICES}/${vf}/rss_lut_vf_attr" 2>/dev/null || echo -)"
	done
}

install_unit() {
	local bdf=$1 netdev unit args
	netdev=$(bdf_netdev "$bdf")
	[ -n "$netdev" ] || {
		log_error "${bdf} has no interface"
		return 1
	}
	unit="mtl-win-vfs-${netdev}.service"
	shift
	if [ "${1:-}" = --remove ]; then
		systemctl disable --now "$unit" 2>/dev/null || true
		rm -f "${UNIT_DIR}/${unit}"
		systemctl daemon-reload
		log_success "removed ${unit}; the VFs stay"
		return 0
	fi
	install_script_copy
	args=$(printf ' %q' "$bdf" "$@")
	cat >"${UNIT_DIR}/${unit}" <<EOF
# Made by ${script_name} unit: the VFs of ${netdev} (${bdf}) for the Windows VMs of MTL.
[Unit]
Description=MTL VFs of ${netdev} for Windows VMs
After=systemd-modules-load.service sys-subsystem-net-devices-${netdev}.device
Wants=sys-subsystem-net-devices-${netdev}.device
Before=pve-guests.service libvirtd.service

[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=${INSTALL_DIR}/${script_name} vfs${args}

[Install]
WantedBy=multi-user.target
EOF
	systemctl daemon-reload
	systemctl enable --now "$unit"
	log_success "${unit} runs '${script_name} vfs${args}' at each boot"
}

# The unit runs a copy; mtl_common.sh of the copy reads versions.env one folder up.
install_script_copy() {
	mkdir -p "$INSTALL_DIR"
	install -m 0755 "${script_folder}/${script_name}" "${INSTALL_DIR}/${script_name}"
	install -m 0644 "${script_folder}/mtl_common.sh" "${INSTALL_DIR}/mtl_common.sh"
	install -m 0644 "${REPO_DIR}/versions.env" "${INSTALL_DIR%/script}/versions.env"
}

# "8-11,20" -> one CPU number per line
cpu_list_expand() {
	local part
	for part in ${1//,/ }; do
		if [[ "$part" =~ ^([0-9]+)-([0-9]+)$ ]]; then
			seq "${BASH_REMATCH[1]}" "${BASH_REMATCH[2]}"
		elif [[ "$part" =~ ^[0-9]+$ ]]; then
			echo "$part"
		else
			return 1
		fi
	done
}

# CPU numbers on stdin -> "8-11,20"
cpu_list_compress() {
	sort -n -u | awk 'NR == 1 { a = b = $1; next } $1 == b + 1 { b = $1; next }
		{ printf "%s%s", sep, (a == b ? a : a "-" b); sep = ","; a = b = $1 }
		END { if (NR) printf "%s%s\n", sep, (a == b ? a : a "-" b) }'
}

refresh_boot() {
	if [ -e /etc/kernel/proxmox-boot-uuids ]; then
		proxmox-boot-tool refresh
	else
		update-grub
	fi
}

isolate_cpus() {
	local cpus=$1 c all iso other
	if [ "$cpus" = --remove ]; then
		rm -f "$GRUB_DROPIN" "$SYSCTL_FILE"
		refresh_boot
		log_success "removed ${GRUB_DROPIN} and ${SYSCTL_FILE}: restart the host to apply it"
		return 0
	fi
	all=$(cpu_list_expand "$(cat "${SYS_ROOT:-/sys}/devices/system/cpu/online")")
	iso=$(cpu_list_expand "$cpus") || {
		log_error "isolate takes a CPU list, for example 32-47"
		return 1
	}
	iso=$(for c in $iso; do
		grep -qx "$c" <<<"$all" || {
			log_error "CPU $c is not online"
			return 1
		}
		cpu_list_expand "$(cat "${SYS_ROOT:-/sys}/devices/system/cpu/cpu${c}/topology/thread_siblings_list")"
	done | cpu_list_compress) || return 1
	if grep -qx 0 < <(cpu_list_expand "$iso"); then
		log_error "do not isolate CPU 0 or its sibling: the host needs it"
		return 1
	fi
	other=$(comm -23 <(sort <<<"$all") <(cpu_list_expand "$iso" | sort) | cpu_list_compress)
	mkdir -p "$(dirname "$GRUB_DROPIN")"
	cat >"$GRUB_DROPIN" <<EOF
# Made by ${script_name} isolate ${cpus}: the host stays off the CPUs of the VM
# (doc/platforms/windows_vm.md). ${script_name} isolate --remove removes it.
GRUB_CMDLINE_LINUX="\$GRUB_CMDLINE_LINUX nohz_full=${iso} rcu_nocbs=${iso} isolcpus=managed_irq,domain,${iso} irqaffinity=${other}"
EOF
	printf '# Made by %s: the NUMA balancing scan stops the vCPU threads.\nkernel.numa_balancing = 0\n' \
		"$script_name" >"$SYSCTL_FILE"
	sysctl -q -p "$SYSCTL_FILE"
	refresh_boot
	log_success "isolated ${iso} (irqaffinity ${other}) in ${GRUB_DROPIN}: restart the host to apply it"
	log_info "After the restart: cat /sys/devices/system/cpu/nohz_full /sys/devices/system/cpu/isolated"
}

write_pin() {
	local vmid=$1 bdf=$2 n=$3 node cores=() keys key cpu i vcpus=() emu=() file
	if ! [[ "$vmid" =~ ^[0-9]+$ && "$n" =~ ^[1-9][0-9]*$ ]]; then
		log_error "pin takes <vmid> <pf> <number of vCPUs>"
		return 1
	fi
	node=$(cat "${SYSFS_PCI_DEVICES}/${bdf}/numa_node")
	[ "$node" -ge 0 ] || node=0
	# The cores of the node in order, and the CPUs of each core.
	declare -A threads=()
	while read -r cpu key; do
		[ -n "${threads[$key]:-}" ] || cores+=("$key")
		threads[$key]="${threads[$key]:-} ${cpu}"
	done < <(node_cpus "$node")
	[ "${#cores[@]}" -ge $((n + 6)) ] || {
		log_error "NUMA node ${node} has ${#cores[@]} cores: too few for ${n} vCPUs, 4 QEMU cores and 2 host cores"
		return 1
	}
	keys=("${cores[@]:${#cores[@]}-n}")
	for key in "${keys[@]}"; do
		read -r cpu _ <<<"${threads[$key]}"
		vcpus+=("$cpu")
	done
	for key in "${cores[@]:${#cores[@]}-n-4:4}"; do
		read -r cpu i <<<"${threads[$key]}"
		emu+=("${i:-$cpu}")
	done
	file="${SNIPPET_DIR}/mtl-pin-${vmid}.sh"
	mkdir -p "$SNIPPET_DIR"
	cat >"$file" <<EOF
#!/bin/bash
# Made by ${script_name} pin ${vmid} ${bdf} ${n}: vCPU i of VM ${vmid} to its own host CPU
# of NUMA node ${node} (the node of ${bdf}), the other QEMU threads to ${emu[*]}.
cpus=(${vcpus[*]})
other=$(tr ' ' ',' <<<"${emu[*]}")
[ "\$2" = post-start ] || exit 0
pid=\$(cat "/var/run/qemu-server/\$1.pid" 2>/dev/null) || exit 0
for _ in \$(seq 1 30); do
	[ "\$(grep -l -E '^CPU [0-9]+/KVM\$' /proc/"\$pid"/task/*/comm 2>/dev/null | wc -l)" -ge \${#cpus[@]} ] && break
	sleep 1
done
for c in /proc/"\$pid"/task/*/comm; do
	t=\${c%/comm}; t=\${t##*/}
	if [[ \$(cat "\$c") =~ ^CPU\ ([0-9]+)/KVM\$ ]]; then
		taskset -pc "\${cpus[\${BASH_REMATCH[1]}]}" "\$t" >/dev/null
	else
		taskset -pc "\$other" "\$t" >/dev/null
	fi
done
logger -t mtl-pin "VM \$1: vCPUs on \${cpus[*]}, other threads on \$other"
EOF
	chmod 0755 "$file"
	log_success "wrote ${file}: vCPU 0-$((n - 1)) on ${vcpus[*]}, QEMU threads on ${emu[*]}"
	log_info "Then: qm set ${vmid} --cores ${n} --numa 1 --numa0 cpus=0-$((n - 1)),hostnodes=${node},memory=<MB>,policy=bind" \
		"--balloon 0 --affinity $(tr ' ' ',' <<<"${vcpus[*]} ${emu[*]}") --hookscript local:snippets/mtl-pin-${vmid}.sh"
}

# The CPU line of the VM guide: -cpu of the args replaces the one of Proxmox VE.
VM_CPU_ARGS="-cpu host,-cet-ibt,-cet-ss,hv_ipi,hv_relaxed,hv_reset,hv_runtime,hv_spinlocks=0x1fff,hv_time,hv_vapic,hv_vpindex,hv_synic,hv_stimer,hv_tlbflush,hv_frequencies,+kvm_pv_eoi,+kvm_pv_unhalt -overcommit cpu-pm=on"

set_vm() {
	local vmid=$1 ivshmem=$2 args old net
	if ! [[ "$vmid" =~ ^[0-9]+$ ]]; then
		log_error "vm takes <vmid> [--ivshmem]"
		return 1
	fi
	command -v qm >/dev/null || {
		log_error "no qm: the vm command is for Proxmox VE"
		return 1
	}
	args="$VM_CPU_ARGS"
	if [ "$ivshmem" = 1 ]; then
		args+=" -object memory-backend-file,id=mtlptp,share=on,mem-path=/run/mtl-ptp/vm${vmid},size=1M"
		args+=" -device ivshmem-plain,memdev=mtlptp"
	fi
	old=$(qm config "$vmid" | sed -n 's/^args: //p')
	[ -z "$old" ] || [ "$old" = "$args" ] || log_warning "VM ${vmid}: replaces args: ${old}"
	qm set "$vmid" --args "$args" >/dev/null
	log_success "VM ${vmid}: args ${args}"
	net=$(qm config "$vmid" | sed -n 's/^net0: //p')
	if [[ "$net" == e1000* ]]; then
		qm set "$vmid" --net0 "virtio=${net#*=}" >/dev/null
		log_success "VM ${vmid}: net0 $(qm config "$vmid" | sed -n 's/^net0: //p') (was ${net})"
		log_info "Install the NetKVM driver of virtio-win.iso in the guest before the restart"
	else
		log_info "VM ${vmid}: net0 ${net:-none}, no change"
	fi
	[ "$ivshmem" != 1 ] || log_info "Start mtl-ptp-shared-memory-pub before the VM: it makes /run/mtl-ptp"
	log_info "Restart VM ${vmid} to apply it: qm shutdown ${vmid} && qm start ${vmid}"
}

main() {
	local cmd="${1:-}" vlan="" mac="" bdf ivshmem
	case "$cmd" in
	-h | --help)
		show_help
		exit 0
		;;
	check | vfs | unit | pin | isolate | vm) shift ;;
	*)
		log_error "Unknown command or option: ${cmd:-none}"
		show_help >&2
		exit 1
		;;
	esac
	case "$cmd" in
	check)
		[ $# -ge 1 ] || {
			log_error "check takes one PF or more"
			exit 2
		}
		for bdf in "$@"; do check_pf "$bdf" || exit 1; done
		check_host
		;;
	vfs | unit)
		[ $# -ge 1 ] || {
			log_error "${cmd} takes a PF"
			exit 2
		}
		bdf=$(port_bdf "$1") || exit 1
		shift
		require_root "${script_name} ${cmd}" || exit 1
		if [ "$cmd" = unit ] && [ "${1:-}" = --remove ]; then
			install_unit "$bdf" --remove
			exit 0
		fi
		[[ "${1:-}" =~ ^[0-9]+$ ]] || {
			log_error "${cmd} takes the number of VFs after the PF"
			exit 2
		}
		local n=$1 args=("$1")
		shift
		while [ $# -gt 0 ]; do
			case "$1" in
			--vlan) vlan=${2:-} && shift ;;
			--mac) mac=${2:-} && shift ;;
			*)
				log_error "Unknown option: $1"
				exit 1
				;;
			esac
			shift
		done
		[ -z "$vlan" ] || [[ "$vlan" =~ ^[0-9]+$ && "$vlan" -ge 1 && "$vlan" -le 4094 ]] || {
			log_error "--vlan takes 1 to 4094"
			exit 1
		}
		[ -z "$vlan" ] || args+=(--vlan "$vlan")
		[ -z "$mac" ] || args+=(--mac "$mac")
		if [ "$cmd" = vfs ]; then
			make_vfs "$bdf" "$n" "$vlan" "$mac"
		else
			install_unit "$bdf" "${args[@]}"
		fi
		;;
	isolate)
		[ $# -eq 1 ] || {
			log_error "isolate takes a CPU list, or --remove"
			exit 2
		}
		require_root "${script_name} isolate" || exit 1
		isolate_cpus "$1"
		;;
	pin)
		[ $# -eq 3 ] || {
			log_error "pin takes <vmid> <pf> <number of vCPUs>"
			exit 2
		}
		require_root "${script_name} pin" || exit 1
		bdf=$(port_bdf "$2") || exit 1
		write_pin "$1" "$bdf" "$3"
		;;
	vm)
		if [ $# -eq 1 ]; then
			ivshmem=0
		elif [ $# -eq 2 ] && [ "$2" = --ivshmem ]; then
			ivshmem=1
		else
			log_error "vm takes <vmid> [--ivshmem]"
			exit 2
		fi
		require_root "${script_name} vm" || exit 1
		set_vm "$1" "$ivshmem"
		;;
	esac
}

(return 0 2>/dev/null) && sourced=1 || sourced=0
if [ "${sourced}" -eq 0 ]; then
	main "$@"
fi
