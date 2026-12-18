#!/bin/bash

# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation

set -euo pipefail

script_name="$(basename "${BASH_SOURCE[0]}")"
script_folder="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck disable=SC1091
. "${script_folder}/mtl_common.sh"
# shellcheck disable=SC1091
. "${REPO_DIR}/ecosystem/nmos/versions.env"

show_help() {
	cat <<EOF
Usage: ${script_name} [OPTIONS] [deps|unit]

Build the NMOS node of ecosystem/nmos and the libraries that it needs: the C++
REST SDK of cpprest-lts with its WebSocket++, and nmos-cpp, at the commits of
ecosystem/nmos/versions.env. The script downloads their GitHub archives into
script/build/nmos-deps, checks them against the SHA-256 of that file, applies
the patches of patches/cpprestsdk and patches/nmos-cpp, builds them and
installs them into the prefix with their licence files, unless the prefix
already has them at these commits and with these patches. Then it builds the
component and installs libmtl_nmos.a,
mtl/mtl_nmos.h, the reference application mtl_nmos_node and the third-party
notices into the prefix, /usr/local by default.

	deps	Only build and install the libraries, not the component.
	unit	Only build and run the unit tests of the component, with no install
		of the component. The libraries are built first when the prefix
		lacks them.

REQUIRED PACKAGES (Debian/Ubuntu):
	./mtl_install_dependencies.sh nmos
	MTL must already be installed (build.sh), except for deps.

OPTIONS:
	-p, --prefix DIR	Install into DIR (default: /usr/local)
	-b, --build-dir DIR	The meson build directory of the component (default:
				script/build/nmos, script/build/nmos_unit for unit)
	-r, --registry		Also build and install the nmos-cpp examples, of which
				the tests of ecosystem/nmos/tests run nmos-cpp-registry
	-a, --asan		Build the component with AddressSanitizer
	-t, --test-hooks	Compile the failure injection of the tests into the
				library. Only for the tests: never ship such a build
	-n, --no-install	Build the component, do not install it
	-J, --jobs JOBS		Parallel build jobs (default: ${NPROC})
	-f, --force		Download the archives and build the libraries again
	-h, --help		Show this help message

ENVIRONMENT:
	MTL_INSTALL_PREFIX	Find MTL there, and install into its nmos sibling
	CFLAGS, CXXFLAGS, LDFLAGS
				Flags of the cpprest-lts and nmos-cpp builds; the script adds the
				hardening flags of doc/getting_started/build_advanced.md to them
	MTL_HARDENING		0 builds cpprest-lts and nmos-cpp without the hardening
				flags (default: 1)

EXAMPLES:
	${script_name}
	${script_name} --registry deps
	MTL_INSTALL_PREFIX=\$PWD/.local_install/mtl ${script_name} unit	# into .local_install/nmos
EOF
}

# fetch_archive <url> <sha256> <name> <dest>: the archive of <url> in the
# download directory, checked against <sha256>, unpacked into an empty <dest>.
fetch_archive() {
	local url=$1 sum=$2 name=$3 dest=$4 force=$5 archive

	archive="${deps_dir}/${name}.tar.gz"
	if [ "${force}" -eq 1 ] || [ ! -f "${archive}" ]; then
		download_file "${url}" "${archive}"
	fi
	if ! echo "${sum}  ${archive}" | sha256sum --quiet -c -; then
		log_error "${archive} does not match its SHA-256 in ecosystem/nmos/versions.env: ${url}"
		rm -f "${archive}"
		exit 1
	fi
	rm -rf "${dest}"
	mkdir -p "${dest}"
	tar -xzf "${archive}" -C "${dest}" --strip-components=1
}

# apply_patches <name> <commit> <dest>: patches/<name>/<first 8 characters of
# <commit>>/*.patch on the sources in <dest>, in name order. GNU patch applies a
# hunk whose lines have moved at an offset, or with fuzz, and still exits 0: such
# a patch was written for other sources, so any "Hunk" line of its output fails.
apply_patches() {
	local name=$1 commit=$2 dest=$3 patch_file out

	for patch_file in "${REPO_DIR}/patches/${name}/${commit:0:8}"/*.patch; do
		[ -f "${patch_file}" ] || continue
		log_info "Apply ${patch_file#"${REPO_DIR}/"}"
		if ! out=$(patch -d "${dest}" -p1 -N --fuzz=0 --no-backup-if-mismatch -i "${patch_file}" 2>&1) ||
			grep -q '^Hunk #' <<<"${out}"; then
			log_error "${patch_file#"${REPO_DIR}/"} does not apply as it is to ${name} ${commit:0:8}:"
			echo "${out}" >&2
			exit 1
		fi
	done
}

# cmake_install <source> <build> <prefix> <jobs> <cmake option>...: a Release
# build with the hardening flags, installed into <prefix>. Position independent:
# the component links the static libraries of nmos-cpp into PIE programs, also
# where gcc does not make PIE by default (Rocky Linux, RHEL).
cmake_install() {
	local source=$1 build=$2 prefix=$3 jobs=$4
	local -a install_cmd=()
	shift 4

	CPPFLAGS='' hardening_flags || exit 1
	rm -rf "${build}"
	# shellcheck disable=SC2153 # hardening_flags() of mtl_common.sh sets both
	cmake -S "${source}" -B "${build}" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
		-DCMAKE_INSTALL_PREFIX="${prefix}" -DCMAKE_PREFIX_PATH="${prefix}" \
		"-DCMAKE_C_FLAGS=${CFLAGS:+${CFLAGS} }${HARDENING_CFLAGS}" \
		"-DCMAKE_CXX_FLAGS=${CXXFLAGS:+${CXXFLAGS} }${HARDENING_CFLAGS}" \
		"-DCMAKE_SHARED_LINKER_FLAGS=${LDFLAGS:+${LDFLAGS} }${HARDENING_LDFLAGS}" \
		"-DCMAKE_EXE_LINKER_FLAGS=${LDFLAGS:+${LDFLAGS} }${HARDENING_LDFLAGS}" "$@"
	cmake --build "${build}" -j "${jobs}"
	prefix_writable "${prefix}" || install_cmd=(as_root)
	"${install_cmd[@]}" cmake --install "${build}"
	rm -rf "${build}"
}

# build_deps <prefix> <jobs> <registry> <force>: cpprest-lts with WebSocket++,
# then nmos-cpp, unless the stamp of the prefix names the same commits and
# patches.
build_deps() {
	local prefix=$1 jobs=$2 registry=$3 force=$4 src="${deps_dir}/src" stamp want sum examples=OFF
	local -a install_cmd=() patches=()

	shopt -s nullglob
	patches=("${REPO_DIR}/patches/cpprestsdk/${CPPREST_LTS_VER:0:8}"/*.patch
		"${REPO_DIR}/patches/nmos-cpp/${NMOS_CPP_VER:0:8}"/*.patch)
	shopt -u nullglob
	sum=$(cat /dev/null "${patches[@]}" | sha256sum)
	stamp="${prefix}/share/mtl_nmos/nmos-deps.env"
	want="CPPREST_LTS_VER=${CPPREST_LTS_VER} WEBSOCKETPP_LTS_VER=${WEBSOCKETPP_LTS_VER} NMOS_CPP_VER=${NMOS_CPP_VER} patches=${sum%% *} registry=${registry}"
	if [ "${force}" -eq 0 ] && [ -f "${stamp}" ]; then
		case "$(cat "${stamp}")" in
		"${want}" | "${want/registry=0/registry=1}")
			log_info "${prefix} has cpprest-lts ${CPPREST_LTS_VER:0:8} and nmos-cpp ${NMOS_CPP_VER:0:8}, not building them"
			return 0
			;;
		esac
	fi
	require_commands cmake:cmake ninja:ninja-build "${CXX:-c++}:g++" tar:tar sha256sum:coreutils patch:patch || exit 1
	mkdir -p "${deps_dir}"

	log_info "Build WebSocket++ ${WEBSOCKETPP_LTS_VER:0:8} and cpprest-lts ${CPPREST_LTS_VER:0:8} into ${prefix}"
	fetch_archive "${WEBSOCKETPP_LTS_REPO}" "${WEBSOCKETPP_LTS_SHA256}" "websocketpp-${WEBSOCKETPP_LTS_VER}" \
		"${src}/websocketpp" "${force}"
	cmake_install "${src}/websocketpp" "${deps_dir}/build-websocketpp" "${prefix}" "${jobs}"
	# The archive of cpprest-lts has no submodules: its WebSocket++ is the one above.
	fetch_archive "${CPPREST_LTS_REPO}" "${CPPREST_LTS_SHA256}" "cpprestsdk-${CPPREST_LTS_VER}" \
		"${src}/cpprestsdk" "${force}"
	apply_patches cpprestsdk "${CPPREST_LTS_VER}" "${src}/cpprestsdk"
	cmake_install "${src}/cpprestsdk/Release" "${deps_dir}/build-cpprestsdk" "${prefix}" "${jobs}" \
		-DWERROR=OFF -DBUILD_TESTS=OFF -DBUILD_SAMPLES=OFF

	[ "${registry}" -eq 0 ] || examples=ON
	log_info "Build nmos-cpp ${NMOS_CPP_VER:0:8} into ${prefix}"
	fetch_archive "${NMOS_CPP_REPO}" "${NMOS_CPP_SHA256}" "nmos-cpp-${NMOS_CPP_VER}" "${src}/nmos-cpp" "${force}"
	apply_patches nmos-cpp "${NMOS_CPP_VER}" "${src}/nmos-cpp"
	# nlohmann-json and jwt-cpp are the copies that nmos-cpp supplies (nlohmann-json
	# 3.12.0), not the system ones.
	cmake_install "${src}/nmos-cpp/Development" "${deps_dir}/build-nmos-cpp" "${prefix}" "${jobs}" \
		-DNMOS_CPP_USE_CONAN=OFF -DNMOS_CPP_USE_SUPPLIED_JSON_SCHEMA_VALIDATOR=ON \
		-DNMOS_CPP_USE_SUPPLIED_JWT_CPP=ON -DNMOS_CPP_BUILD_TESTS=OFF \
		-DNMOS_CPP_BUILD_EXAMPLES="${examples}"

	# The installs of the libraries leave out their licence and notice files.
	prefix_writable "${prefix}" || install_cmd=(as_root)
	"${install_cmd[@]}" install -D -m 644 -t "${prefix}/share/doc/websocketpp" "${src}/websocketpp/COPYING"
	"${install_cmd[@]}" install -D -m 644 -t "${prefix}/share/doc/cpprestsdk" \
		"${src}/cpprestsdk/license.txt" "${src}/cpprestsdk/ThirdPartyNotices.txt"
	"${install_cmd[@]}" install -D -m 644 -t "${prefix}/share/doc/nmos-cpp" \
		"${src}/nmos-cpp/LICENSE" "${src}/nmos-cpp/NOTICE"
	rm -rf "${src}"

	"${install_cmd[@]}" mkdir -p "${stamp%/*}"
	echo "${want}" | "${install_cmd[@]}" tee "${stamp}" >/dev/null
	case "${prefix}" in
	/usr | /usr/*) command_exists ldconfig && as_root ldconfig ;;
	esac
	return 0
}

main() {
	local prefix="" build_dir="" jobs="${NPROC}" registry=0 asan=false hooks=false install=1
	local force=0 mode=all option local_base="" mtl_pc component="${REPO_DIR}/ecosystem/nmos" link_args
	local -a install_cmd=() libdirs=()

	while [ "$#" -gt 0 ]; do
		option=$1
		case "${option}" in
		-p | --prefix | -b | --build-dir | -J | --jobs)
			[ "$#" -ge 2 ] || {
				log_error "${option} needs a value"
				exit 1
			}
			case "${option}" in
			-p | --prefix) prefix=$2 ;;
			-b | --build-dir) build_dir=$2 ;;
			*) jobs=$2 ;;
			esac
			shift
			;;
		-r | --registry) registry=1 ;;
		-a | --asan) asan=true ;;
		-t | --test-hooks) hooks=true ;;
		-n | --no-install) install=0 ;;
		-f | --force) force=1 ;;
		deps | unit) mode=${option} ;;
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
	case "${jobs}" in *[!0-9]* | 0 | "")
		log_error "Jobs must be a positive integer: ${jobs}"
		exit 1
		;;
	esac

	if [ -z "${prefix}" ]; then
		if [ -n "${MTL_INSTALL_PREFIX:-}" ]; then
			local_base="$(dirname "${MTL_INSTALL_PREFIX}")"
			prefix="${local_base}/nmos"
		else
			prefix=/usr/local
		fi
	fi
	prefix=$(realpath -m "${prefix}")
	deps_dir="${script_folder}/build/nmos-deps"

	build_deps "${prefix}" "${jobs}" "${registry}" "${force}"
	[ "${mode}" != deps ] || {
		log_success "cpprest-lts and nmos-cpp are installed in ${prefix}"
		return 0
	}

	require_commands meson:meson ninja:ninja-build "${CXX:-c++}:g++" || exit 1
	# A local install keeps MTL beside the prefix; the system install takes it from
	# the pkg-config path.
	if [ -n "${local_base}" ]; then
		mtl_pc=$(find "${local_base}/mtl" -name mtl.pc -type f -print -quit 2>/dev/null || true)
		[ -n "${mtl_pc}" ] || {
			log_error "MTL must be installed beside ${prefix}: ${local_base}/mtl"
			exit 1
		}
		export PKG_CONFIG_PATH="${mtl_pc%/*}:${PKG_CONFIG_PATH:-}"
	fi
	require_pkg_config "mtl:MTL (build and install it with build.sh)" || exit 1
	# nmos-cpp installs CMake packages, and the static libraries that its package
	# leaves out (the JSON schema validator) in <prefix>/lib.
	export CMAKE_PREFIX_PATH="${prefix}${CMAKE_PREFIX_PATH:+:${CMAKE_PREFIX_PATH}}"
	export LIBRARY_PATH="${prefix}/lib${LIBRARY_PATH:+:${LIBRARY_PATH}}"

	if [ -z "${build_dir}" ]; then
		build_dir="${script_folder}/build/nmos"
		[ "${mode}" != unit ] || build_dir+=_unit
	fi
	# The install runs without ldconfig or LD_LIBRARY_PATH, as the other local
	# installs: mtl_nmos_node records the directories of libmtl and libcpprest
	# relative to itself. DT_RPATH, not RUNPATH, so that LD_LIBRARY_PATH cannot
	# point it at another copy.
	libdirs=("$(pkg-config --variable=libdir mtl)" "${prefix}/lib")
	link_args="${LDFLAGS:+${LDFLAGS} }$(origin_rpath_args "${prefix}/bin" "${libdirs[@]}")"
	# A meson build directory is set up again from scratch.
	[ ! -d "${build_dir}/meson-private" ] || rm -rf "${build_dir}"
	meson setup "${build_dir}" "${component}" --prefix "${prefix}" \
		-Denable_asan="${asan}" -Dtest_hooks="${hooks}" -Denable_tests=true \
		"-Dc_link_args=${link_args}" "-Dcpp_link_args=${link_args}"
	if [ "${mode}" = unit ]; then
		# The unit tests need the MTL headers only: no libmtl, no DPDK.
		meson compile -C "${build_dir}" -j "${jobs}" mtl_nmos_unit
		# for libcpprest, when the prefix is not in the path of the loader
		LD_LIBRARY_PATH="${prefix}/lib${LD_LIBRARY_PATH:+:${LD_LIBRARY_PATH}}" \
			meson test -C "${build_dir}" --no-rebuild --print-errorlogs
		log_success "The unit tests of the NMOS component passed"
		return 0
	fi
	meson compile -C "${build_dir}" -j "${jobs}"
	if [ "${install}" -eq 1 ]; then
		prefix_writable "${prefix}" || install_cmd=(as_root)
		"${install_cmd[@]}" meson install -C "${build_dir}" --no-rebuild
		log_success "The NMOS component is installed in ${prefix}"
	else
		log_success "The NMOS component is built in ${build_dir}"
	fi
}

(return 0 2>/dev/null) && sourced=1 || sourced=0
if [ "${sourced}" -eq 0 ]; then
	main "$@"
fi
