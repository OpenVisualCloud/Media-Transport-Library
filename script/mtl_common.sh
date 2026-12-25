#!/bin/bash

# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2024 Intel Corporation

REPO_DIR="$(readlink -f "$(dirname -- "${BASH_SOURCE[0]}")/..")"
BUILD_DIR="${BUILD_DIR:-${REPO_DIR}/_build}"
DRIVERS_DIR="${DRIVERS_DIR:-/opt/intel/drivers}"
VERSIONS_ENV_PATH="${REPO_DIR}/versions.env"

if [ -f "$VERSIONS_ENV_PATH" ]; then
	# shellcheck disable=SC1090
	. "$VERSIONS_ENV_PATH"
else
	echo "ERROR: versions.env file not found at $VERSIONS_ENV_PATH." >&2
	exit 1
fi

PM="${PM:-apt-get}"
KERNEL_VERSION="${KERNEL_VERSION:-$(uname -r)}"
TZ="${TZ:-Europe/Warsaw}"
NPROC="${NPROC:-$(nproc)}"

if ! grep "/root/.local/bin" <<<"${PATH}" >/dev/null 2>&1; then
	PATH="/root/.local/bin:/root/bin:/root/usr/bin:${PATH}"
	PKG_CONFIG_PATH="/usr/lib/pkgconfig:/usr/local/lib/pkgconfig:/usr/lib64/pkgconfig:/usr/local/lib/x86_64-linux-gnu/pkgconfig:${PKG_CONFIG_PATH:-}"
fi

BOLD="${BOLD:-\e[1;}"
REGULAR="${REGULAR:-\e[0;}"
RED="${RED:-31m}"
GREEN="${GREEN:-32m}"
YELLOW="${YELLOW:-33m}"
BLUE="${BLUE:-34m}"
EndCl='\e[m'

function log_message() {
	local type="${1}"
	shift
	local HEADER="${type}: "
	local FOOTER=""
	# case $(echo $type | tr '[:upper:]' '[:lower:]') in
	if [ -z "${DISABLE_COLOR_PRINT:-}" ]; then
		FOOTER='\e[0m'
		case "${type}" in
		ERROR) HEADER="${REGULAR}${RED}${type}:  ${BOLD}${RED}" ;;
		WARN | WARNING) HEADER="${REGULAR}${BLUE}${type}: ${BOLD}${YELLOW}" ;;
		SUCC | SUCCESS) HEADER="${REGULAR}${BLUE}${type}: ${BOLD}${GREEN}" ;;
		INFO | *) HEADER="${REGULAR}${BLUE}${type}: ${BOLD}${BLUE}" ;;
		esac
	fi
	echo -e "${HEADER}$*${FOOTER}" >&2
}

function log_info() { log_message "INFO" "$*"; }
function log_success() { log_message "SUCCESS" "$*"; }
function log_warning() { log_message "WARNING" "$*"; }
function log_error() { log_message "ERROR" "$*"; }

function get_user_input_confirm() {
	local confirm
	local confirm_string
	local confirm_default="${1:-0}"
	confirm_string=("(N)o" "(Y)es")

	echo -en "${REGULAR}${BLUE}CHOOSE:${BOLD}${BLUE} (Y)es/(N)o [default: ${confirm_string[$confirm_default]}]: ${EndCl}" >&2
	read -r confirm
	if [[ -z "$confirm" ]]; then
		confirm="$confirm_default"
	else
		{ [[ $confirm == [yY] ]] || [[ $confirm == [yY][eE][sS] ]]; } && confirm="1" || confirm="0"
	fi
	echo "${confirm}"
}

function get_user_input_def_yes() {
	get_user_input_confirm 1
}

function get_user_input_def_no() {
	get_user_input_confirm 0
}

function get_filename() {
	local path="$1"
	echo "${path##*/}"
}

function get_dirname() {
	local path="$1"
	echo "${path%/*}/"
}

function get_extension() {
	local filename
	filename="$(get_filename "${1}")"
	echo "${filename#*.}"
}

function check_extension() {
	local filename="$1"
	local extension="$2"
	if [ "${filename}" == "${filename%"${extension}"}" ]; then
		echo "0"
	else
		echo "1"
	fi
}

function get_basename() {
	local filename
	filename="$(get_filename "${1}")"
	echo "${filename%%.*}"
}

# Extracts namespace and repository part from valid GitHub URL passed as argument.
#  input: valid GitHub repository URL
# output: two element string array, space separated
function get_github_elements() {
	local path_part
	local path_elements
	path_part="${1#*://github.com/}"
	mapfile -t -d'/' path_elements <<<"${path_part}"
	if [[ "${#path_elements[@]}" -lt "2" ]]; then
		log_error "Invalid link passed to get_github_elements method."
		return 1
	fi
	echo "${path_elements[0]} ${path_elements[1]}"
}

function get_github_namespace() {
	cut -d' ' -f1 <<<"$(get_github_elements "$1")"
}

function get_github_repo() {
	cut -d' ' -f2 <<<"$(get_github_elements "$1")"
}

# Adds sufix to base of filename from full path.
# input[1]: string sufix to be added
# input[2]: path string to be modified
#   output: [path]/[file_base][id].[extension]
function get_filepath_add_sufix() {
	local dir_path
	local file_base
	local file_ext
	local file_sufix="${1}"
	local file_path="${2}"
	dir_path="$(get_dirname "${file_path}")"
	file_base="$(get_basename "${file_path}")"
	file_ext="$(get_extension "${file_path}")"
	echo "${dir_path}${file_base}${file_sufix}.${file_ext}"
}

function command_exists {
	command -v "$@" >/dev/null 2>&1
}

# Runs the command as root. Each argument stays one argument, so a path with
# a space is safe. Stdin goes to the command, so "... | as_root tee FILE" works.
function as_root() {
	local effective_user_id="${EUID:-$(id -u)}"

	if [ "${effective_user_id}" -eq 0 ]; then
		"$@"
	elif command_exists sudo; then
		sudo -E "$@"
	elif command_exists su; then
		su -c "$(printf '%q ' "$@")"
	else
		log_error "This command must be run as root [EUID=0]: $*"
		log_error "- current [EUID=${effective_user_id}]."
		log_error "- 'sudo' nor 'su' commands were found in PATH."
		log_error "Re-run the script as sudo or install sudo pkg."
		exit 1
	fi
}

# Usage: require_commands <command>[:<package>]...
# Logs the package of each command that is not in PATH, and returns 1 if one
# is missing. A script calls it before it downloads or deletes anything.
function require_commands() {
	local item missing=()

	for item in "$@"; do
		command_exists "${item%%:*}" || missing+=("${item#*:}")
	done
	[ "${#missing[@]}" -eq 0 ] && return 0
	log_error "Required packages are missing:"
	printf '  %s\n' "${missing[@]}" >&2
	return 1
}

# netdev_in_use <interface>: the host uses it: a bridge or a bond (a master), a
# VLAN or a macvlan on it (an upper), a global address, or the default route.
netdev_in_use() {
	local net=${SYS_ROOT:-/sys}/class/net/$1 routes
	[ -e "${net}/master" ] || compgen -G "${net}/upper_*" >/dev/null && return 0
	[ -z "$(ip -o addr show dev "$1" scope global 2>/dev/null)" ] || return 0
	routes=$({ ip route show default && ip -6 route show default; } 2>/dev/null || true)
	awk -v dev="$1" '{for (i = 1; i < NF; i++) if ($i == "dev" && $(i + 1) == dev) found = 1} END {exit !found}' <<<"${routes}"
}

# Puts the DPDK tools of the MTL prefix first in PATH: the dpdk sibling of the
# prefix (MTL_INSTALL_PREFIX, <repo>/.local_install/mtl, or the prefix of an
# installed tool), then <prefix>/bin of an installed tool, which the PATH of
# sudo can miss (secure_path on RHEL has no /usr/local/bin).
function mtl_dpdk_tools_path() {
	local installed="" prefix dir

	case "${REPO_DIR}" in
	*/share/mtl) installed=${REPO_DIR%/share/mtl} ;;
	esac
	prefix=${MTL_INSTALL_PREFIX:-${installed:-${REPO_DIR}/.local_install/mtl}}
	for dir in ${installed:+"${installed}/bin"} "$(dirname -- "${prefix}")/dpdk/bin"; do
		[ ! -d "${dir}" ] || PATH="${dir}:${PATH}"
	done
}

# Usage: require_pkg_config <module>[:<package>]...
# Logs the package of each pkg-config module that is not installed, and
# returns 1 if one is missing.
function require_pkg_config() {
	local item missing=()

	require_commands pkg-config:pkg-config || return 1
	for item in "$@"; do
		pkg-config --exists "${item%%:*}" || missing+=("${item#*:}")
	done
	[ "${#missing[@]}" -eq 0 ] && return 0
	log_error "Required packages are missing:"
	printf '  %s\n' "${missing[@]}" >&2
	return 1
}

# Usage: prefix_writable <dir>
# Creates <dir> when it does not exist, and succeeds when the current user may
# write to it: an install goes there as this user, otherwise through as_root.
function prefix_writable() {
	mkdir -p "$1" 2>/dev/null && [ -w "$1" ]
}

# Prints the library directory that meson uses below a prefix, by the rule of
# its default_libdir(): lib/<multiarch> from dpkg-architecture on Debian and
# Ubuntu (lib/x86_64-linux-gnu), lib64 where /usr/lib64 is a directory (Rocky,
# RHEL), else lib.
function multiarch_libdir() {
	local multiarch=""
	if [ -f /etc/debian_version ]; then
		multiarch=$(dpkg-architecture -qDEB_HOST_MULTIARCH 2>/dev/null || true)
	fi
	if [ -n "${multiarch}" ]; then
		echo "lib/${multiarch}"
	elif [ -d /usr/lib64 ] && [ ! -L /usr/lib64 ]; then
		echo lib64
	else
		echo lib
	fi
}

# Usage: register_plugin <kahawai.json> <name> <plugin path>
# Enables the plugin at its absolute path as the one entry called <name> of
# the plugin registry, and creates the registry if it does not exist yet.
function register_plugin() {
	python3 - "$@" <<'PY'
import json
import os
import pathlib
import stat
import sys
import tempfile

config = pathlib.Path(sys.argv[1])
name = sys.argv[2]
plugin_path = str(pathlib.Path(sys.argv[3]).resolve())
if config.exists():
    config_mode = stat.S_IMODE(config.stat().st_mode)
    data = json.loads(config.read_text())
else:
    config.parent.mkdir(parents=True, exist_ok=True)
    config_mode = 0o644
    data = {}
plugins = data.setdefault("plugins", [])
matches = [index for index, item in enumerate(plugins) if item.get("name") == name]
if matches:
    selected = next((index for index in matches if plugins[index].get("path") == plugin_path), matches[0])
    for index in matches:
        plugins[index]["enabled"] = int(index == selected)
    plugins[selected]["path"] = plugin_path
else:
    plugins.append({"enabled": 1, "name": name, "path": plugin_path})
fd, temporary = tempfile.mkstemp(prefix=config.name + ".", dir=config.parent)
os.chmod(temporary, config_mode)
try:
    with os.fdopen(fd, "w") as output:
        json.dump(data, output, indent=4)
        output.write("\n")
    os.replace(temporary, config)
finally:
    if os.path.exists(temporary):
        os.unlink(temporary)
PY
	log_success "Enabled ${2} in ${1}: ${3}"
}

# Usage: relocate_pkgconfig <prefix> [<module>...]
# Rewrites the .pc file of each <module> below <prefix>, or every .pc file
# there when no module is given, to describe its own location: the prefix
# becomes ${pcfiledir}/..., and a libdir, includedir or exec_prefix that
# FFmpeg and others write as an absolute path becomes ${prefix}/..., so that
# the tree can be moved and pkg-config still finds what it describes. A link,
# or a file with no prefix variable, is left as it is.
function relocate_pkgconfig() {
	local prefix=$1 pc relative absolute
	shift

	for pc in "${prefix}"/lib/pkgconfig/*.pc "${prefix}"/lib/*/pkgconfig/*.pc "${prefix}"/lib64/pkgconfig/*.pc; do
		[[ -f "${pc}" && ! -L "${pc}" ]] || continue
		grep -q '^prefix=' "${pc}" || continue
		[ "$#" -eq 0 ] || [[ " $* " == *" $(basename "${pc}" .pc) "* ]] || continue
		relative=$(realpath -m --relative-to="$(dirname "${pc}")" "${prefix}")
		sed -i "s#^prefix=.*#prefix=\${pcfiledir}/${relative}#" "${pc}"
		for absolute in "${prefix}" "$(realpath -m "${prefix}")"; do
			sed -i "s#^\(exec_prefix\|libdir\|includedir\)=${absolute}#\1=\${prefix}#" "${pc}"
		done
	done
}

# Usage: origin_rpath <dir of the binary> <library dir>...
# Prints the library directories relative to the binary ($ORIGIN), colon
# separated, for an rpath.
function origin_rpath() {
	local from=$1 dir rpath=""
	shift

	for dir in "$@"; do
		dir="\$ORIGIN/$(realpath -m --relative-to="${from}" "${dir}")"
		[[ ":${rpath}:" == *":${dir}:"* ]] || rpath+="${rpath:+:}${dir}"
	done
	echo "${rpath}"
}

# Usage: origin_rpath_args <dir of the binary> <library dir>...
# Prints linker flags that record each library directory relative to the
# binary ($ORIGIN), so that an install runs from wherever it is, without
# ldconfig or LD_LIBRARY_PATH, and can be moved as one tree. DT_RPATH rather
# than RUNPATH: the lookup then also covers what the libraries themselves
# load, and LD_LIBRARY_PATH cannot point it at another copy.
function origin_rpath_args() {
	local from=$1 dir args="-Wl,--disable-new-dtags"
	shift

	for dir in "$@"; do
		args+=",-rpath,\$ORIGIN/$(realpath -m --relative-to="${from}" "${dir}")"
	done
	echo "${args}"
}

# Sets HARDENING_CFLAGS and HARDENING_LDFLAGS for a dependency build: the
# hardening flags of the MTL meson projects, less the warning options, and their
# _FORTIFY_SOURCE rule, see doc/getting_started/build_advanced.md. MTL_HARDENING=0 leaves both empty.
function hardening_flags() {
	local flag defines level optimized=1 own=0 sanitized=0
	local -a compiler args
	local cflags="-fstack-protector-strong -fstack-clash-protection -fcf-protection=full"

	case ${MTL_HARDENING:-1} in
	0)
		log_warning "MTL_HARDENING=0: the dependency is built without the hardening flags"
		# shellcheck disable=SC2034 # the scripts that source this file read them
		HARDENING_CFLAGS='' HARDENING_LDFLAGS=''
		return 0
		;;
	1) ;;
	*)
		log_error "MTL_HARDENING must be 0 or 1, not ${MTL_HARDENING}"
		return 1
		;;
	esac
	read -ra compiler <<<"${CC:-cc}"
	read -ra args <<<"${CFLAGS:-} ${CPPFLAGS:-}"
	for flag in "${args[@]}"; do
		case ${flag} in
		-O0) optimized=0 ;;
		-O*) optimized=1 ;;
		*_FORTIFY_SOURCE*) own=1 ;;
		-fsanitize=*) sanitized=1 ;;
		esac
	done
	# The level that the compiler applies, as each meson.build asks for it.
	if [ "${optimized}" -eq 1 ] && [ "${own}" -eq 0 ] && [ "${sanitized}" -eq 0 ]; then
		defines=$("${compiler[@]}" "${args[@]}" -O2 -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=3 -include string.h -dM -E -x c /dev/null 2>/dev/null) || {
			log_error "hardening_flags: ${CC:-cc} cannot preprocess a C file: $("${compiler[@]}" "${args[@]}" -E -x c /dev/null 2>&1 >/dev/null | head -n 3)"
			return 1
		}
		level=2
		[[ ${defines} != *"#define __USE_FORTIFY_LEVEL 3"* ]] || level=3
		cflags+=" -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=${level}"
	fi
	# shellcheck disable=SC2034 # the scripts that source this file read them
	HARDENING_CFLAGS=${cflags} HARDENING_LDFLAGS="-Wl,-z,relro -Wl,-z,now -Wl,-z,noexecstack"
}

# Usage: download_file <url> <file>
# Fetches with curl, or wget when there is no curl, retrying a few times.
function download_file() {
	local url=$1 file=$2

	if command_exists curl; then
		curl --fail --location --retry 3 --connect-timeout 15 --max-time 600 \
			"${url}" --output "${file}"
	elif command_exists wget; then
		wget --tries=3 --timeout=600 "${url}" -O "${file}"
	else
		log_error "Required package is missing: curl or wget"
		return 1
	fi
}

# Usage: require_resolved_libraries <file> <libdir>...
# Checks with ldd that <file> resolves every shared library, and that the
# libraries this repository builds or bundles -- libmtl, DPDK, SVT-JPEG-XS,
# FFmpeg, openh264, the GStreamer plugins -- resolve under one of the given
# <libdir>s: the install the file was linked against, not a copy elsewhere.
# Both sides are compared as plain paths: an $ORIGIN rpath and a relocated
# .pc file give ones with ../ in them.
function require_resolved_libraries() {
	local file=$1 line lib path dir ok failed=0 output
	shift

	command_exists ldd || return 0
	output=$(ldd "${file}" 2>&1) || {
		log_error "${file}: ldd fails: ${output}"
		return 1
	}
	while IFS= read -r line; do
		lib=${line%% =>*}
		lib=${lib##[[:space:]]}
		case "${line}" in
		*"not found"*)
			log_error "${file}: ${lib} not found"
			failed=1
			continue
			;;
		esac
		case "${lib}" in
		libmtl.so* | librte_*.so* | libSvtJpegxs.so* | libopenh264.so* | libgstmtl_*.so* | \
			libavcodec.so* | libavdevice.so* | libavfilter.so* | libavformat.so* | libavutil.so* | \
			libswresample.so* | libswscale.so* | libpostproc.so*) ;;
		*) continue ;;
		esac
		path=${line#*=> }
		path=$(realpath -m "${path%% (*}")
		ok=0
		for dir in "$@"; do
			[[ ${path} == "$(realpath -m "${dir}")"/* ]] && ok=1
		done
		if [ "${ok}" -eq 0 ]; then
			log_error "${file}: ${lib} resolves to ${path}, not under: $*"
			failed=1
		fi
	done <<<"${output}"
	[ "${failed}" -eq 0 ] || return 1
	log_info "${file##*/}: shared libraries resolve inside the install"
}

# Usage: require_root [<what>]
# Returns 1 with an error when the shell does not run as root.
function require_root() {
	[ "${EUID:-$(id -u)}" -eq 0 ] && return 0
	log_error "${1:-${script_name:-This script}} needs root. Run it with sudo."
	return 1
}

# Usage: require_writable <file>...
# Returns 1 with an error when the account cannot write one of the files. The
# files of a new VF get their owner from a udev rule, so it waits up to 5 s.
function require_writable() {
	local file try

	for file in "$@"; do
		for ((try = 0; try < 50; try++)); do
			[ ! -w "${file}" ] || continue 2
			sleep 0.1
		done
		log_error "$(id -un) cannot write ${file}. Give the account this right (doc/development/ci_runner_setup.md), or run the script as root."
		return 1
	done
}

# Usage: require_net_admin
# Returns 1 with an error when the shell has no CAP_NET_ADMIN (bit 12).
function require_net_admin() {
	local caps
	caps=$(awk '/^CapEff:/ {print $2}' /proc/self/status)
	((0x${caps} >> 12 & 1)) && return 0
	log_error "$(id -un) has no CAP_NET_ADMIN. Give the account this right (doc/development/ci_runner_setup.md), or run the script as root."
	return 1
}

# Loads vfio-pci when it is not loaded. Only root can.
function require_vfio_pci() {
	[ ! -d /sys/module/vfio_pci ] || return 0
	require_root "vfio-pci is not loaded, and to load it" && modprobe vfio-pci
}

# From ICE_RELEASE_MIN_VER on, MTL runs on the ICE release unpatched. An earlier
# version needs patches/ice_drv/<version>, whose last patch renames the driver
# Kahawai_<version>, some with a date suffix.
ICE_RELEASE_MIN_VER=2.7.6

# True when ICE version $1 is ICE_RELEASE_MIN_VER or later.
function ice_version_is_release() {
	[ -n "$1" ] && [ "$(printf '%s\n%s\n' "${ICE_RELEASE_MIN_VER}" "$1" | sort -V | head -n 1)" = "${ICE_RELEASE_MIN_VER}" ]
}

# True when $1, the version an ice module reports, is what MTL builds of ICE
# version $2: Kahawai_<version>* for an earlier version or one with a patch
# folder, else exactly <version>. An empty $2 matches nothing.
function ice_driver_version_ok() {
	if [ -z "$2" ]; then
		return 1
	elif ! ice_version_is_release "$2" || [ -d "${REPO_DIR}/patches/ice_drv/$2" ]; then
		[[ "$1" == "Kahawai_$2"* ]]
	else
		[ "$1" = "$2" ]
	fi
}

function github_api_call() {
	url=$1
	shift
	GITHUB_API_URL=https://api.github.com
	INPUT_OWNER=$(echo "${url#"${GITHUB_API_URL}/repos/"}" | cut -f1 -d'/')
	INPUT_REPO=$(echo "${url#"${GITHUB_API_URL}/repos/"}" | cut -f2 -d'/')
	API_SUBPATH="${url#"${GITHUB_API_URL}/repos/${INPUT_OWNER}/${INPUT_REPO}/"}"
	if [ -z "${INPUT_GITHUB_TOKEN:-}" ]; then
		echo >&2 "Set the INPUT_GITHUB_TOKEN env variable first."
		return
	fi

	echo >&2 "GITHUB_API_URL=$GITHUB_API_URL"
	echo >&2 "INPUT_OWNER=$INPUT_OWNER"
	echo >&2 "INPUT_REPO=$INPUT_REPO"
	echo >&2 "API_SUBPATH=$API_SUBPATH"
	echo >&2 "curl --fail-with-body -sSL \"${GITHUB_API_URL}/repos/${INPUT_OWNER}/${INPUT_REPO}/${API_SUBPATH}\" -H \"Authorization: Bearer ${INPUT_GITHUB_TOKEN}\" -H 'Accept: application/vnd.github.v3+json' -H 'Content-Type: application/json' $*"

	if API_RESPONSE=$(curl --fail-with-body -sSL \
		"${GITHUB_API_URL}/repos/${INPUT_OWNER}/${INPUT_REPO}/${API_SUBPATH}" \
		-H "Authorization: Bearer ${INPUT_GITHUB_TOKEN}" \
		-H 'Accept: application/vnd.github.v3+json' \
		-H 'Content-Type: application/json' \
		"$@"); then
		echo "${API_RESPONSE}"
	else
		echo >&2 "GitHub API call failed."
		echo >&2 "${API_RESPONSE}"
		return
	fi
}

function print_logo() {
	if [[ -z "${blue_code:-}" ]]; then
		local blue_code=(26 27 20 19 20 20 21 04 27 26 32 12 33 06 39 38 44 45)
	fi
	local IFS
	local logo_string
	local colorized_logo_string
	IFS=$'\n\t'
	logo_string="$(
		cat <<-EOF
			.-----------------------------------------------------------.
			|        *          .                    ..        .    *   |
			|       .                         .   .  .  .   .           |
			|                                    . .  *:. . .           |
			|                             .  .   . .. .         .       |
			|                    .     . .  . ...    .    .             |
			|  .              .  .  . .    . .  . .                     |
			|                   .    .     . ...   ..   .       .       |
			|            .  .    . *.   . .                             |
			|                   :.  .           .                       |
			|            .   .    .    .                                |
			|        .  .  .    . ^                                     |
			|       .  .. :.    . |             .               .       |
			|.   ... .            |                                     |
			| :.  . .   *.    We are here.              .               |
			|   .               .             *.                        |
			.©-Intel-Corporation--------------------ascii-author-unknown.
			=                                                           =
			=        88                                  88             =
			=        ""                ,d                88             =
			=        88                88                88             =
			=        88  8b,dPPYba,  MM88MMM  ,adPPYba,  88             =
			=        88  88P'   '"8a   88    a8P_____88  88             =
			=        88  88       88   88    8PP"""""""  88             =
			=        88  88       88   88,   "8b,   ,aa  88             =
			=        88  88       88   "Y888  '"Ybbd8"'  88             =
			=                                                           =
			=============================================================
		EOF
	)"

	colorized_logo_string=""
	for ((i = 0; i < ${#logo_string}; i++)); do
		colorized_logo_string+="\e[38;05;${blue_code[$(((i - (i / 64) * 64) / 4))]}m"
		colorized_logo_string+="${logo_string:$i:1}"
	done
	colorized_logo_string+='\e[m\n'

	echo -e "$colorized_logo_string" >&2
}

function print_logo_sequence() {
	set +x
	local wait_between_frames="${1:-0}"
	local wait_cmd=""
	if [ ! "${wait_between_frames}" = "0" ]; then
		wait_cmd="sleep ${wait_between_frames}"
	fi

	blue_code_fixed=(26 27 20 19 20 20 21 04 27 26 32 12 33 06 39 38 44 45)
	size=${#blue_code_fixed[@]}
	for ((move = 0; move < size; move++)); do
		blue_code=()
		for ((i = move; i < size; i++)); do
			blue_code+=("${blue_code_fixed[i]}")
		done
		for ((i = 0; i < move; i++)); do
			blue_code+=("${blue_code_fixed[i]}")
		done
		echo -en "\e[0;0H"
		print_logo
		${wait_cmd}
	done
}

function print_logo_anim() {
	set +x
	local number_of_sequences="${1:-2}"
	local wait_between_frames="${2:-0.025}"
	clear
	for ((pt = 0; pt < number_of_sequences; pt++)); do
		print_logo_sequence "${wait_between_frames}"
	done
}

function catch_error_print_debug() {
	local _last_command_height=""
	local -n _lineno="${1:-LINENO}"
	local -n _bash_lineno="${2:-BASH_LINENO}"
	local _last_command="${3:-${BASH_COMMAND}}"
	local _code="${4:-0}"
	local -a _output_array=()
	_last_command_height="$(wc -l <<<"${_last_command}")"

	_output_array+=(
		'---'
		"lines_history: [${_lineno} ${_bash_lineno[*]}]"
		"function_trace: [${FUNCNAME[*]}]"
		"exit_code: ${_code}"
	)

	if [[ "${#BASH_SOURCE[@]}" -gt '1' ]]; then
		_output_array+=('source_trace:')
		for _item in "${BASH_SOURCE[@]}"; do
			_output_array+=("  - ${_item}")
		done
	else
		_output_array+=("source_trace: [${BASH_SOURCE[*]}]")
	fi

	if [[ "${_last_command_height}" -gt '1' ]]; then
		_output_array+=(
			'last_command: ->'
			"${_last_command}"
		)
	else
		_output_array+=("last_command: ${_last_command}")
	fi

	_output_array+=('---')
	log_error "${_output_array[*]}"
}

# Calling this function executes ERR and SIGINT signals trapping. Triggered trap calls catch_error_print_debug and exit 1
function trap_error_print_debug() {
	log_info "Setting trap for errors handling"
	trap 'catch_error_print_debug "LINENO" "BASH_LINENO" "${BASH_COMMAND}" "${?}"; exit 1' SIGINT ERR
	log_info "Trap set successfuly."
}

# GITHUB_CREDENTIALS="username:password"
# URL construction: https://${GITHUB_CREDENTIALS}@github.com/${name}/archive/${version}.tar.gz
# $1 - name
# $2 - version
# $3 - dest_dir
function git_download_strip_unpack() {
	# Version can be commit sha or tag, examples:
	# version=d2515b90cc0ef651f6d0a6661d5a644490bfc3f3
	# version=refs/tags/v${JPEG_XS_VER}
	name="${1}"
	version="${2}"
	dest_dir="${3}"
	filename="$(get_filename "${version}")"
	[ -n "${GITHUB_CREDENTIALS:-}" ] && creds="${GITHUB_CREDENTIALS}@" || creds=""

	mkdir -p "${dest_dir}"
	curl -Lf "https://${creds}github.com/${name}/archive/${version}.tar.gz" -o "${dest_dir}/${filename}.tar.gz"
	tar -zx --strip-components=1 -C "${dest_dir}" -f "${dest_dir}/${filename}.tar.gz"
	rm -f "${dest_dir}/${filename}.tar.gz"
}

# Downloads and strip unpack a file from URL ($1) to a target directory ($2)
# $1 - URL to download
# $2 - destination directory to strip unpack the tar.gz
function wget_download_strip_unpack() {
	local filename
	local source_url="${1}"
	local dest_dir="${2}"
	filename="$(get_filename "${source_url}")"
	[ -n "${GITHUB_CREDENTIALS:-}" ] && creds="${GITHUB_CREDENTIALS}@" || creds=""

	mkdir -p "${dest_dir}"
	curl -Lf "${source_url}" -o "${dest_dir}/${filename}.tar.gz"
	tar -zx --strip-components=1 -C "${dest_dir}" -f "${dest_dir}/${filename}.tar.gz"
	rm -f "${dest_dir}/${filename}.tar.gz"
}

# Example usage:
#	PM="$(setup_package_manager)" && \
#	$PM install python3
function setup_package_manager() {
	TIBER_USE_PM="${PM:-${1:-}}"
	if [[ -x "$(command -v "$TIBER_USE_PM")" ]]; then
		export PM="${TIBER_USE_PM}"
	elif [[ -x "$(command -v yum)" ]]; then
		export PM='yum'
	elif [[ -x "$(command -v dnf)" ]]; then
		export PM='dnf'
	elif [[ -x "$(command -v apt-get)" ]]; then
		export PM='apt-get'
	elif [[ -x "$(command -v apt)" ]]; then
		export PM='apt'
	else
		log_error "No known pkg manager found. Try to re-run with variable, example:"
		log_error "export PM=\"apt\""
		return 1
	fi
	log_info "Setting pkg manager to ${PM}."
	echo "${PM}"
	return 0
}

function setup_distribution() {
	if [[ ! -f /etc/os-release ]]; then
		log_error "/etc/os-release not found. Cannot determine OS."
		return 1
	fi

	# shellcheck disable=SC1091
	. /etc/os-release
	ID_LIKE="${ID_LIKE:-}"

	# The apt-get install commands set DEBIAN_FRONTEND themselves, so a package
	# prompt, such as the time zone of tzdata, cannot stop them. sudo-rs, the
	# sudo of Ubuntu 26.04, ignores the "sudo -E" in as_root.
	case " ${ID} ${ID_LIKE} " in
	*" ubuntu "*)
		PACKAGE_MANAGER="apt-get"
		PACKAGE_INSTALL_COMMAND="env DEBIAN_FRONTEND=noninteractive apt-get install -y"
		# igc.ko is in linux-modules-extra up to Ubuntu 24.04. Ubuntu 26.04 has
		# no linux-modules-extra package: igc.ko is in linux-modules.
		DRIVER_PACKAGE="linux-modules-extra-${KERNEL_VERSION}"
		[ "${VERSION_ID%%.*}" -lt 26 ] 2>/dev/null || DRIVER_PACKAGE="linux-modules-${KERNEL_VERSION}"
		NUMA_DEVEL_PACKAGE="libnuma-dev"
		PYELFTOOLS_PACKAGE="python3-pyelftools"
		;;
	*" debian "*)
		PACKAGE_MANAGER="apt-get"
		PACKAGE_INSTALL_COMMAND="env DEBIAN_FRONTEND=noninteractive apt-get install -y"
		DRIVER_PACKAGE="linux-image-${KERNEL_VERSION}"
		NUMA_DEVEL_PACKAGE="libnuma-dev"
		PYELFTOOLS_PACKAGE="python3-pyelftools"
		;;
	*" centos "* | *" fedora "* | *" rhel "* | *" rockos "* | *" rocky "*)
		if command_exists dnf; then
			PACKAGE_MANAGER="dnf"
		else
			PACKAGE_MANAGER="yum"
		fi
		PACKAGE_INSTALL_COMMAND="${PACKAGE_MANAGER} install -y"
		DRIVER_PACKAGE="kernel-modules-core-${KERNEL_VERSION}"
		NUMA_DEVEL_PACKAGE="numactl-devel"
		PYELFTOOLS_PACKAGE="python3-pyelftools"
		;;
	*" suse "*)
		PACKAGE_MANAGER="zypper"
		PACKAGE_INSTALL_COMMAND="zypper --non-interactive install"
		DRIVER_PACKAGE=""
		NUMA_DEVEL_PACKAGE="libnuma-devel"
		PYELFTOOLS_PACKAGE="python3-pyelftools"
		;;
	*" arch "*)
		PACKAGE_MANAGER="pacman"
		PACKAGE_INSTALL_COMMAND="pacman --noconfirm -S"
		DRIVER_PACKAGE=""
		NUMA_DEVEL_PACKAGE="numactl"
		PYELFTOOLS_PACKAGE="python-pyelftools"
		;;
	*" alpine "*)
		PACKAGE_MANAGER="apk"
		PACKAGE_INSTALL_COMMAND="apk add"
		DRIVER_PACKAGE=""
		NUMA_DEVEL_PACKAGE="numactl-dev"
		PYELFTOOLS_PACKAGE="py3-elftools"
		;;
	*" void "*)
		PACKAGE_MANAGER="xbps-install"
		PACKAGE_INSTALL_COMMAND="xbps-install -Sy"
		DRIVER_PACKAGE=""
		NUMA_DEVEL_PACKAGE="numactl-devel"
		PYELFTOOLS_PACKAGE="python3-pyelftools"
		;;
	*)
		PACKAGE_MANAGER=""
		PACKAGE_INSTALL_COMMAND=""
		DRIVER_PACKAGE=""
		NUMA_DEVEL_PACKAGE=""
		PYELFTOOLS_PACKAGE=""
		;;
	esac

	PM="${PACKAGE_MANAGER}"
	export ID VERSION_ID ID_LIKE PM PACKAGE_MANAGER PACKAGE_INSTALL_COMMAND DRIVER_PACKAGE NUMA_DEVEL_PACKAGE PYELFTOOLS_PACKAGE
}

function install_packages() {
	local install_command

	if [[ -z "${PACKAGE_INSTALL_COMMAND}" ]]; then
		log_error "No package installation command configured for ${ID}."
		return 1
	fi

	read -r -a install_command <<<"${PACKAGE_INSTALL_COMMAND}"
	as_root "${install_command[@]}" "$@"
}

# Setup build dir and ffmpeg version/directory.
# FFMPEG_VER taken from environment or forced by 1st parameter
# Exports FFMPEG_DIR and FFMPEG_VER
function lib_setup_ffmpeg_dir_and_version() {
	FFMPEG_VER="${1:-${FFMPEG_VER:-${FFMPEG_VERSION:-}}}"
	FFMPEG_7_0_DIR="${FFMPEG_7_0_DIR:-ffmpeg-7-0}"
	FFMPEG_6_1_DIR="${FFMPEG_6_1_DIR:-ffmpeg-6-1}"

	if [[ "${FFMPEG_VER}" == "7.0" ]]; then
		FFMPEG_SUB_DIR="${FFMPEG_7_0_DIR}"
	elif [[ "${FFMPEG_VER}" == "6.1" ]]; then
		FFMPEG_SUB_DIR="${FFMPEG_6_1_DIR}"
	else
		log_error "Unsupported version of FFmpeg == '${FFMPEG_VER}'."
		log_error "Try again, choose one of '7.0', '6.1'."
		exit 2
	fi
	export FFMPEG_VER
	export FFMPEG_SUB_DIR
}

function exec_command() {
	# One of: yes|no|accept-new
	SSH_STRICT_HOST_KEY_CHECKING="accept-new"
	SSH_CMD="ssh -oStrictHostKeyChecking=${SSH_STRICT_HOST_KEY_CHECKING} -t -o"

	local values_returned=""
	local user_at_address=""
	[[ "$#" -eq "2" ]] && user_at_address="${2}"
	[[ "$#" -eq "3" ]] && user_at_address="${3}@${2}"

	if [ "$#" -eq "1" ]; then
		values_returned="$(eval "${1}")"
	elif [[ "$#" -eq "2" ]] || [[ "$#" -eq "3" ]]; then
		values_returned="$($SSH_CMD "RemoteCommand=eval \"${1}\"" "${user_at_address}" 2>/dev/null)"
	else
		log_error "Wrong arguments for exec_command(). Valid number is one of [1 2 3], got $#"
		return 1
	fi

	if [ -z "$values_returned" ]; then
		log_error "Unable to collect results or results are empty."
		return 1
	else
		echo "${values_returned}"
		return 0
	fi
}

function get_hostname() {
	exec_command 'hostname' "$@"
}

function get_intel_nic_device() {
	exec_command "lspci | grep 'Intel Corporation.*\(810\|X722\)'" "$@"
}

function get_default_route_nic() {
	exec_command "ip -json r show default | jq '.[0].dev' -r" "$@"
}

function get_cpu_arch() {
	local arch=""

	if ! arch="$(exec_command 'cat /sys/devices/cpu/caps/pmu_name' "$@")"; then echo "Got: $arch" && return 1; fi

	case $arch in
	icelake)
		log_info "Xeon IceLake CPU (icx)" 1>&2
		echo "icx"
		;;
	sapphire_rapids)
		log_info "Xeon Sapphire Rapids CPU (spr)" 1>&2
		echo "spr"
		;;
	skylake)
		log_info "Xeon SkyLake"
		echo "skl"
		;;
	*)
		log_error "Unsupported architecture: ${arch}. Please edit the script or setup the architecture manually."
		return 1
		;;
	esac
	return 0
}

setup_distribution ||
	{
		log_error "Failed to setup distribution. Please check the script or setup the distribution manually."
		return 1
	}
