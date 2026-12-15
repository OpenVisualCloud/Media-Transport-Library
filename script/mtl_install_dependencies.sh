#!/bin/bash

# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation

set -euo pipefail

script_name="$(basename "${BASH_SOURCE[0]}")"
script_folder="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck disable=SC1091
. "${script_folder}/mtl_common.sh"

show_help() {
	cat <<EOF
Usage: ${script_name} [OPTIONS] [COMPONENT...]

Install the Ubuntu packages that the MTL build needs, then the packages of each
COMPONENT. Run it as your own user: it uses sudo to install.

COMPONENT is one of:
	ice		Linux headers and extra modules (gnss) of the running kernel,
			for mtl_build_drivers.sh
	ebpf_xdp	Build packages of mtl_build_ebpf_xdp.sh
	gpu_direct	Level Zero ${ONE_API_GPU_VER}, built from source
	ffmpeg		FFmpeg plugin build packages
	jpegxs		JPEG XS plugin build packages
	avcodec		ST 2110-22 avcodec plugin build packages
	gstreamer	GStreamer plugin build packages
	nmos		NMOS component build packages, for mtl_build_nmos.sh
	obs		OBS Studio plugin build packages
	python		Python binding build packages, for mtl_build_python.sh
	rust		Rust binding build packages
	readpcap	MTL readpcap tool build packages

REQUIRED PACKAGES (Debian/Ubuntu):
	sudo, when the script does not run as root

OPTIONS:
	-h, --help	Show this help message

ENVIRONMENT:
	NPROC		Parallel build jobs of gpu_direct (default: the CPU count)
	CC, CXX, CFLAGS, CXXFLAGS, LDFLAGS
			The compilers and flags of the Level Zero build of gpu_direct;
			the script adds the hardening flags of doc/getting_started/build_advanced.md to them
	MTL_HARDENING	0 builds Level Zero without the hardening flags (default: 1)

EXAMPLES:
	${script_name}			# The MTL build packages only
	${script_name} ice ebpf_xdp	# Also the ICE driver and eBPF/XDP packages
EOF
}

install_gpu_direct() {
	local tgz="oneapi.tgz"

	install_packages file
	wget "${ONE_API_REPO}" -O "${tgz}"
	tar -xzf "${tgz}"
	rm "${tgz}"
	pushd "level-zero-${ONE_API_GPU_VER}" >/dev/null
	rm -rf build
	mkdir build
	pushd build >/dev/null
	# The compiler hardening of doc/getting_started/build_advanced.md. The flags given here replace the
	# CFLAGS, CXXFLAGS and LDFLAGS that cmake reads otherwise, so they take them in.
	# cmake reads no CPPFLAGS.
	CPPFLAGS='' hardening_flags || exit 1
	# shellcheck disable=SC2153 # hardening_flags() of mtl_common.sh sets both
	cmake .. -D CMAKE_BUILD_TYPE=Release \
		"-DCMAKE_C_FLAGS=${CFLAGS:+${CFLAGS} }${HARDENING_CFLAGS}" \
		"-DCMAKE_CXX_FLAGS=${CXXFLAGS:+${CXXFLAGS} }${HARDENING_CFLAGS}" \
		"-DCMAKE_SHARED_LINKER_FLAGS=${LDFLAGS:+${LDFLAGS} }${HARDENING_LDFLAGS}" \
		"-DCMAKE_EXE_LINKER_FLAGS=${LDFLAGS:+${LDFLAGS} }${HARDENING_LDFLAGS}"
	cmake --build . --target package -j"${NPROC}"
	as_root cmake --build . --target install -j"${NPROC}"
	command_exists ldconfig && as_root ldconfig
	popd >/dev/null
	popd >/dev/null
	rm -rf "level-zero-${ONE_API_GPU_VER}"
}

main() {
	local component meta extra

	for component in "$@"; do
		case "${component}" in
		ice | ebpf_xdp | gpu_direct | ffmpeg | jpegxs | avcodec | gstreamer | nmos | obs | python | rust | readpcap) ;;
		-h | --help)
			show_help
			exit 0
			;;
		*)
			log_error "Unknown component: ${component}"
			show_help
			exit 1
			;;
		esac
	done
	if [ "${ID:-}" != ubuntu ]; then
		log_error "OS not supported: ${ID:-unknown}. Use Ubuntu, or install the packages of doc/getting_started/build_advanced.md section 3."
		exit 2
	fi

	as_root apt-get update
	install_packages git gcc meson ninja-build python3 python3-pip python3-pyelftools python3-venv pkg-config \
		libnuma-dev libjson-c-dev libpcap-dev libgtest-dev libgmock-dev libssl-dev systemtap-sdt-dev \
		llvm clang libsdl2-dev libsdl2-ttf-dev cmake linuxptp ethtool make patch unzip wget
	# clang -target bpf of the manager reads gnu/stubs-32.h. The Recommends of
	# libc6-dev-i386 bring gcc-multilib, which removes an installed cross compiler.
	install_packages --no-install-recommends libc6-dev-i386
	# netsniff-ng recommends ntpsec, and apt then removes systemd-timesyncd.
	install_packages --no-install-recommends netsniff-ng

	for component in "$@"; do
		log_info "Installing the ${component} packages"
		case "${component}" in
		ice)
			install_packages "linux-headers-$(uname -r)"
			# The ice module needs gnss, which a cloud or minimal kernel
			# (linux-image-virtual) leaves in linux-modules-extra.
			if apt-cache show "linux-modules-extra-$(uname -r)" >/dev/null 2>&1; then
				install_packages "linux-modules-extra-$(uname -r)"
			fi
			# linux-image-virtual brings each new kernel with no linux-modules-extra,
			# so the ice of the kernel hook cannot load there. linux-image-extra-virtual
			# brings it with each kernel.
			for meta in $(dpkg-query -W -f '${db:Status-Abbrev} ${Package}\n' 'linux-image-virtual*' 2>/dev/null | awk '$1 == "ii" {print $2}'); do
				extra=${meta/linux-image-virtual/linux-image-extra-virtual}
				! apt-cache show "${extra}" >/dev/null 2>&1 || install_packages "${extra}"
			done
			;;
		ebpf_xdp) install_packages make m4 zlib1g-dev libelf-dev libcap-ng-dev libcap2-bin gcc-multilib ;;
		gpu_direct) install_gpu_direct ;;
		ffmpeg) install_packages nasm unzip patch patchelf ;;
		jpegxs) install_packages cmake yasm nasm build-essential ;;
		avcodec) install_packages libavcodec-dev libavutil-dev ;;
		gstreamer)
			install_packages libunwind-dev gstreamer1.0-plugins-base libgstreamer-plugins-base1.0-dev \
				gstreamer1.0-plugins-good gstreamer1.0-tools gstreamer1.0-libav libgstreamer1.0-dev
			;;
		nmos)
			# cpprest-lts and nmos-cpp with their patches, and the Avahi libdns_sd
			# that nmos-cpp links
			install_packages g++ patch zlib1g-dev \
				libavahi-compat-libdnssd-dev libboost-dev libboost-atomic-dev libboost-chrono-dev \
				libboost-date-time-dev libboost-filesystem-dev libboost-random-dev libboost-regex-dev \
				libboost-system-dev libboost-thread-dev
			;;
		obs) install_packages libobs-dev ;;
		python)
			install_packages swig automake yacc python3-dev python3-setuptools
			;;
		rust) install_packages cargo rustc ;;
		readpcap) install_packages libpcap-dev ;;
		esac
	done
	log_success "All dependencies installed."
}

(return 0 2>/dev/null) && sourced=1 || sourced=0
if [ "${sourced}" -eq 0 ]; then
	main "$@"
fi
