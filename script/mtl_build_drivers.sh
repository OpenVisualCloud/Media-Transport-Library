#!/bin/bash

# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2025 Intel Corporation

set -euo pipefail

script_name="$(basename "${BASH_SOURCE[0]}")"
script_folder="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck disable=SC1091
. "${script_folder}/mtl_common.sh"

show_help() {
	cat <<EOF
Usage: ${script_name} [OPTIONS]

Build drivers used by Media Transport Library.
By default, all driver flows are built.

REQUIRED PACKAGES (Debian/Ubuntu):
	gcc make tar gzip wget linux-headers-\$(uname -r)
	patch, for an ICE version with a folder in patches/ice_drv/

OPTIONS:
	--driver <ice|igc|ixgbe>	Build only the selected driver flow
	--disable-ice			Do not build the ICE driver flow (E810, E830)
	--disable-igc			Do not install the IGC driver (I225, I226)
	--disable-ixgbe			Do not install the IXGBE driver (E610, X540, X550)
	--build-only			Compile ICE and leave the built .ko in place,
					without installing or loading it
	--ice-version <version>		ICE version (default: ${ICE_VER})
	--ice-download-id <id>		Intel download mirror ID (default: ${ICE_DMID})
	--force				Rebuild ICE
	-h, --help			Show this help message

ENVIRONMENT:
	MTL_INSTALL_PREFIX	Install into this tree instead of the system, as every
				build script of this repository does. A kernel module
				cannot go in a prefix and be loaded, so the .ko goes
				to <prefix parent>/ice/<kernel release>/<architecture>
				and nothing is installed or reloaded.
	FORCE_ICE_REBUILD	Set to 1 to rebuild ICE, as --force does
	CC			C compiler of the ICE build (default: cc)
	NPROC			Parallel build jobs (default: the CPU count)

EXAMPLES:
	${script_name}				# Build and install all drivers
	${script_name} --driver igc		# Install the in-tree IGC driver only
	${script_name} --driver ixgbe		# Install the in-tree IXGBE driver only
	${script_name} --driver ice --force	# Rebuild and reload ICE
EOF
}

# Refuse a version before ICE_RELEASE_MIN_VER that has no patch folder, ahead of
# the installed-driver check, so that an installed build of it is not taken either.
check_ice_version() {
	local patch_root="${REPO_DIR}/patches/ice_drv"
	if [[ ! -d "${patch_root}/${ICE_VER}" ]] && ! ice_version_is_release "${ICE_VER}"; then
		log_error "No ICE patches for version ${ICE_VER}, which a version before ${ICE_RELEASE_MIN_VER} needs."
		log_error "Available ICE versions: $(find -L "${patch_root}" -mindepth 1 -maxdepth 1 -type d -printf '%f\n' 2>/dev/null | sort -V | paste -sd' '), ${ICE_RELEASE_MIN_VER} and later"
		exit 1
	fi
}

# secure_boot_on: the firmware enforces Secure Boot, so the kernel refuses an
# unsigned module ("Key was rejected by service"). The EFI variable needs no
# root and no package: 4 bytes of attributes, then the state.
secure_boot_on() {
	local var=${SYS_ROOT:-/sys}/firmware/efi/efivars/SecureBoot-8be4df61-93ca-11d2-aa0d-00e098032b8c
	[ -r "${var}" ] && [ "$(od -An -t u1 -j 4 -N 1 "${var}" | tr -d ' ')" = 1 ]
}

# ice_netdevs_in_use: print each ice interface that the host uses (netdev_in_use).
# A reload of ice takes the network of such an interface away, and a static
# netplan address does not come back after it.
ice_netdevs_in_use() {
	local net driver
	for net in "${SYS_ROOT:-/sys}"/class/net/*; do
		driver=$(readlink -f "${net}/device/driver" 2>/dev/null) || continue
		[ "${driver##*/}" = ice ] || continue
		if netdev_in_use "${net##*/}"; then
			echo "${net##*/}"
		fi
	done
	return 0
}

# Load the installed ice module. On an Ubuntu kernel without its extra modules,
# ice misses the symbols of gnss, and modprobe gives "Unknown symbol".
load_ice() {
	as_root modprobe ice && return 0
	if as_root dmesg 2>/dev/null | tail -20 | grep -q 'ice: Unknown symbol gnss'; then
		log_error "ice needs the gnss module of linux-modules-extra-$(uname -r). Run ./script/mtl_install_dependencies.sh ice, then this script again."
	elif secure_boot_on; then
		log_error "modprobe ice failed: Secure Boot is on, and the kernel refuses an unsigned ice module. Sign it with your MOK key."
	else
		log_error "modprobe ice failed. Read 'sudo dmesg | tail' for the cause."
	fi
	return 1
}
build_ice() {
	local archive_name="ice-${ICE_VER}.tar.gz"
	local patch_dir="${REPO_DIR}/patches/ice_drv/${ICE_VER}"
	local github_archive=0
	local patch_file module installed busy=""
	local tools=(make:make "${CC:-cc}:gcc" tar:tar gzip:gzip)

	if [[ -d "${patch_dir}" ]]; then
		tools+=(patch:patch)
	fi

	installed=$(modinfo -F version ice 2>/dev/null || true)
	if [[ "${BUILD_ONLY}" == "false" && "${FORCE}" == "false" ]] &&
		[[ "$(modinfo -n ice 2>/dev/null)" == *"/updates/"* ]] &&
		ice_driver_version_ok "${installed}" "${ICE_VER}"; then
		log_success "ICE driver version ${installed} is already installed. Skipping rebuild."
		grep -q "^ice " /proc/modules || load_ice
		return
	fi

	# Before the download: depmod takes the module of updates/ before the in-tree
	# one, so an unsigned module that the kernel refuses leaves the E810 and E830
	# ports with no driver, also after a reboot.
	if [[ "${BUILD_ONLY}" == "false" ]] && secure_boot_on; then
		log_error "Secure Boot is on: the kernel refuses the ice module that this script builds, and the E810 and E830 ports would have no driver. Sign the module with your MOK key, or leave ice out (SETUP_BUILD_AND_INSTALL_DRIVERS=0 of mtl_install.sh, or --driver igc or ixgbe)."
		exit 1
	fi

	cd "${script_folder}"
	if [[ -d "ice-${ICE_VER}" ]]; then
		if [[ "${FORCE}" == "true" || "${BUILD_ONLY}" == "true" ]]; then
			rm -rf "ice-${ICE_VER}"
		else
			log_error "ice-${ICE_VER} already exists. Use --force to replace it."
			exit 1
		fi
	fi

	if [[ ! -f "${archive_name}" ]] || ! gzip -t "${archive_name}" >/dev/null 2>&1; then
		tools+=(wget:wget)
	fi
	require_commands "${tools[@]}" || exit 1

	if [[ -f "${archive_name}" ]] && gzip -t "${archive_name}" >/dev/null 2>&1; then
		log_info "Found valid local archive ${archive_name}, skipping download."
		if tar -tzf "${archive_name}" | grep "^ethernet-linux-ice" >/dev/null; then
			github_archive=1
		fi
	else
		rm -f "${archive_name}"
		wget --connect-timeout=15 --tries=3 "https://downloadmirror.intel.com/${ICE_DMID}/${archive_name}" -O "${archive_name}" || true
		if [[ ! -f "${archive_name}" ]] || ! gzip -t "${archive_name}" >/dev/null 2>&1; then
			rm -f "${archive_name}"
			wget --connect-timeout=15 --tries=3 "https://github.com/intel/ethernet-linux-ice/archive/refs/tags/v${ICE_VER}.tar.gz" -O "${archive_name}" || true
			if [[ -f "${archive_name}" ]] && gzip -t "${archive_name}" >/dev/null 2>&1; then
				github_archive=1
			else
				log_error "Failed to download a valid ${archive_name}."
				rm -f "${archive_name}"
				exit 1
			fi
		fi
	fi

	tar xzf "${archive_name}"
	rm -f "${archive_name}"
	if [[ "${github_archive}" -eq 1 && -d "ethernet-linux-ice-${ICE_VER}" ]]; then
		mv "ethernet-linux-ice-${ICE_VER}" "ice-${ICE_VER}"
	fi
	[[ -d "ice-${ICE_VER}" ]] || {
		log_error "Failed to extract ${archive_name}."
		exit 1
	}

	pushd "ice-${ICE_VER}" >/dev/null
	if [[ -d "${patch_dir}" ]]; then
		for patch_file in "${patch_dir}"/*.patch; do
			# --batch: a patch that does not fit this release must fail the build, not
			# stop on "File to patch:" and wait for a terminal nobody is watching.
			patch -p1 --batch --no-backup-if-mismatch -i "${patch_file}" || {
				log_error "Failed to apply $(basename "${patch_file}") to ice-${ICE_VER}."
				exit 1
			}
		done
	fi
	make -C src -j"${NPROC}" CC="${CC:-cc}"
	if [[ "${BUILD_ONLY}" == "false" ]]; then
		as_root make -C src install
		busy=$(ice_netdevs_in_use | paste -sd ' ')
		if [[ -n "${busy}" ]]; then
			log_warning "The host network uses ${busy}, so ice is not reloaded: ice ${ICE_VER} loads at the next boot."
		else
			# A host without an E800 NIC, such as a VM, has no ice to unload.
			for module in irdma ice; do
				if grep -q "^${module} " /proc/modules; then
					as_root rmmod "${module}"
				fi
			done
			load_ice
		fi
	fi
	popd >/dev/null
	# A prefix takes the module, so the tree has done its job. Plain --build-only
	# leaves the tree where the caller can collect it, and an install has the
	# driver and does not need the tree either.
	if [[ -n "${BUNDLE_DIR}" ]]; then
		install -D -m 0644 "${script_folder}/ice-${ICE_VER}/src/ice.ko" "${BUNDLE_DIR}/ice.ko"
		log_success "Installed ${BUNDLE_DIR}/ice.ko"
		rm -rf "ice-${ICE_VER}"
	elif [[ "${BUILD_ONLY}" == "true" ]]; then
		log_success "Built ${script_folder}/ice-${ICE_VER}/src/ice.ko"
	else
		install_ice_kernel_hook "ice-${ICE_VER}"
		rm -rf "ice-${ICE_VER}"
		if [[ -n "${busy}" ]]; then
			log_success "ICE driver ${ICE_VER} installed; it loads at the next boot"
		else
			log_success "ICE driver ${ICE_VER} installed and loaded"
		fi
	fi
}

# A new kernel needs its own build of the out-of-tree ice, and Intel gives no
# DKMS package. Keep the patched source tree and a kernel hook that builds it
# for each kernel that the package manager installs: Debian and Ubuntu run
# /etc/kernel/postinst.d for the kernel, and /etc/kernel/header_postinst.d when
# its headers come later. A failed build never stops the kernel install.
ICE_SRC_ARCHIVE=/var/lib/mtl/ice-src.tar.gz

# ice_hook_script <archive>: print the kernel hook that builds ice from <archive>.
ice_hook_script() {
	cat <<EOF
#!/bin/sh
# MTL (${script_name}): build the out-of-tree ice driver for a new kernel.
ver="\$1"
src="$1"
[ -n "\$ver" ] && [ -f "\$src" ] || exit 0
# Without the headers, the hook of the headers package runs this again.
[ -d "/lib/modules/\$ver/build" ] || exit 0
ls /lib/modules/"\$ver"/updates/drivers/net/ethernet/intel/ice/ice.ko* >/dev/null 2>&1 && exit 0
log="/var/log/mtl-ice-\$ver.log"
tmp=\$(mktemp -d)
if tar -xzf "\$src" -C "\$tmp" && make -C "\$tmp"/ice-*/src BUILD_KERNEL="\$ver" install >"\$log" 2>&1; then
	# A kernel with CONFIG_GNSS=m links ice to its gnss.ko, of linux-modules-extra.
	if grep -q '^CONFIG_GNSS=m' "/boot/config-\$ver" 2>/dev/null && ! modinfo -k "\$ver" gnss >/dev/null 2>&1; then
		echo "MTL: ice for \$ver does not load without gnss: install linux-modules-extra-\$ver" >&2
	else
		echo "MTL: built the ice driver for \$ver"
	fi
else
	echo "MTL: the ice build for \$ver failed, see \$log" >&2
fi
rm -rf "\$tmp"
exit 0
EOF
}

install_ice_kernel_hook() {
	local tree=$1 dir
	[[ -d /etc/kernel/postinst.d ]] || return 0
	make -C "${tree}/src" clean >/dev/null
	as_root mkdir -p "${ICE_SRC_ARCHIVE%/*}"
	tar -czf - "${tree}" | as_root tee "${ICE_SRC_ARCHIVE}" >/dev/null
	for dir in /etc/kernel/postinst.d /etc/kernel/header_postinst.d; do
		as_root mkdir -p "${dir}"
		ice_hook_script "${ICE_SRC_ARCHIVE}" | as_root tee "${dir}/zz-mtl-ice" >/dev/null
		as_root chmod 0755 "${dir}/zz-mtl-ice"
	done
	log_info "Installed the kernel hook zz-mtl-ice: each new kernel gets ice ${ICE_VER}"
}

# build_intree <module> <NICs>: install the kernel package that holds the in-tree
# driver <module>, when the kernel has no such module. igc (I225, I226) and
# ixgbe (E610, X540, X550) need no out-of-tree build: DPDK binds the port to
# vfio-pci, and the kernel driver only shows the port and its link before that.
build_intree() {
	local module=$1 nics=$2
	if modinfo "${module}" >/dev/null 2>&1; then
		log_success "In-tree ${module} driver (${nics}) is already installed at $(modinfo -n "${module}")."
		return
	fi

	if [[ "${BUILD_ONLY}" == "true" ]]; then
		log_warning "BUILD_ONLY is true. Skipping the ${module} driver installation."
		return
	fi

	if [[ -z "${DRIVER_PACKAGE}" ]]; then
		log_error "No ${module} driver package configured for ${ID}."
		exit 1
	fi

	log_info "Installing the in-tree ${module} driver package ${DRIVER_PACKAGE} from the ${ID} repository."
	install_packages "${DRIVER_PACKAGE}"
	if ! modinfo "${module}" >/dev/null 2>&1; then
		log_error "The ${module} driver is unavailable after installing ${DRIVER_PACKAGE}."
		exit 1
	fi
}

# Usage: need_value <option> <number of arguments left>
need_value() {
	[[ "$2" -ge 2 ]] && return 0
	log_error "$1 requires a value"
	show_help
	exit 1
}

main() {
	BUILD_ICE=true
	BUILD_IGC=true
	BUILD_IXGBE=true
	BUILD_ONLY=false
	FORCE=false
	if [[ "${FORCE_ICE_REBUILD:-0}" == "1" ]]; then
		FORCE=true
	fi

	while [[ $# -gt 0 ]]; do
		case "$1" in
		--driver)
			need_value "$1" "$#"
			case "$2" in
			ice | igc | ixgbe)
				BUILD_ICE=false
				BUILD_IGC=false
				BUILD_IXGBE=false
				case "$2" in
				ice) BUILD_ICE=true ;;
				igc) BUILD_IGC=true ;;
				ixgbe) BUILD_IXGBE=true ;;
				esac
				;;
			*)
				log_error "Unsupported driver '$2'. Use ice, igc or ixgbe."
				show_help
				exit 1
				;;
			esac
			shift 2
			;;
		--disable-ice)
			BUILD_ICE=false
			shift
			;;
		--disable-igc)
			BUILD_IGC=false
			shift
			;;
		--disable-ixgbe)
			BUILD_IXGBE=false
			shift
			;;
		--build-only)
			BUILD_ONLY=true
			shift
			;;
		--ice-version)
			need_value "$1" "$#"
			ICE_VER="$2"
			shift 2
			;;
		--ice-download-id)
			need_value "$1" "$#"
			ICE_DMID="$2"
			shift 2
			;;
		--force)
			FORCE=true
			shift
			;;
		-h | --help)
			show_help
			exit 0
			;;
		*)
			log_error "Unknown argument: $1"
			show_help
			exit 1
			;;
		esac
	done

	# The prefix is what makes the module the deliverable instead of the running
	# driver: the host that builds a .ko is not always the host that loads it, and CI
	# caches it per kernel release. Same sibling-directory shape as mtl_build_dpdk.sh.
	BUNDLE_DIR=""
	if [[ -n "${MTL_INSTALL_PREFIX:-}" ]]; then
		BUNDLE_DIR="$(dirname "${MTL_INSTALL_PREFIX}")/ice/$(uname -r)/$(uname -m)"
		BUILD_ONLY=true
	fi

	if [[ "${BUILD_ICE}" == "false" && "${BUILD_IGC}" == "false" && "${BUILD_IXGBE}" == "false" ]]; then
		log_error "All driver flows are disabled."
		exit 1
	fi

	# Before the download: an out-of-tree module needs the headers of the kernel it is
	# built for, and make reports that as a missing target deep in the driver tree.
	if [[ "${BUILD_ICE}" == "true" ]]; then
		check_ice_version
		test -d "/lib/modules/$(uname -r)/build" || {
			log_error "kernel headers are missing for $(uname -r): install linux-headers-$(uname -r)"
			exit 1
		}
		build_ice
	fi
	if [[ "${BUILD_IGC}" == "true" ]]; then
		build_intree igc "I225, I226"
	fi
	if [[ "${BUILD_IXGBE}" == "true" ]]; then
		build_intree ixgbe "E610, X540, X550"
	fi
}

(return 0 2>/dev/null) && sourced=1 || sourced=0
if [ "${sourced}" -eq 0 ]; then
	main "$@"
fi
