#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation

set -euo pipefail

cd "$(dirname "${BASH_SOURCE[0]}")/../../../.."
root_dir=$PWD

failures=0
fail() {
	echo "::error file=$1::$2"
	failures=$((failures + 1))
}

# Print "<line number>:<text>" of each line of $1 that is not a comment or in a here-document.
code_lines() {
	awk '
		heredoc != "" { if ($0 ~ "^\t*" heredoc "$") heredoc = ""; next }
		/^[[:space:]]*#/ { next }
		{
			print NR ":" $0
			if (match($0, /<<-?[[:space:]]*["\047]?[A-Za-z_]+/)) {
				heredoc = substr($0, RSTART, RLENGTH)
				sub(/^<<-?[[:space:]]*["\047]?/, "", heredoc)
			}
		}
	' "$1"
}

# shellcheck disable=SC2016
check_static() {
	local file="$1" name line out rc=0
	name=$(basename "$file")

	[[ "${name}" == mtl_*.sh ]] || fail "$file" "the name does not start with mtl_"

	[ "$(head -n 1 "$file")" = "#!/bin/bash" ] || fail "$file" "the first line is not #!/bin/bash"
	grep -q '^# SPDX-License-Identifier: BSD-3-Clause$' "$file" || fail "$file" "no SPDX line"
	grep -qx 'set -euo pipefail' "$file" || fail "$file" "no 'set -euo pipefail' line"
	grep -qx 'script_name="$(basename "${BASH_SOURCE\[0\]}")"' "$file" || fail "$file" "no script_name line"
	# An installed script reached through a link (mtl_nicctl.sh) resolves it first.
	grep -qx -e 'script_folder="$(cd -- "$(dirname -- "${BASH_SOURCE\[0\]}")" \&\& pwd)"' \
		-e 'script_folder="$(dirname -- "$(readlink -f -- "${BASH_SOURCE\[0\]}")")"' "$file" ||
		fail "$file" "no script_folder line"
	grep -qE '^\. "\$\{script_folder\}/mtl_common\.sh"$' "$file" || fail "$file" "does not source mtl_common.sh"
	grep -q '^show_help() {$' "$file" || fail "$file" "no show_help()"
	grep -q '^main() {$' "$file" || fail "$file" "no main()"
	grep -qx '(return 0 2>/dev/null) && sourced=1 || sourced=0' "$file" || fail "$file" "no sourced guard"
	if [ "$(tail -n 1 "$file")" != "fi" ] || [ "$(tail -n 2 "$file" | head -n 1)" != '	main "$@"' ]; then
		fail "$file" "does not end with the main call of the sourced guard"
	fi

	# A quoted message that tells the user to use sudo is not a sudo command.
	while IFS=: read -r line _; do
		fail "$file" "line ${line}: raw sudo, use as_root"
	done < <(code_lines "$file" | grep -E '^[0-9]+:([^#"'\'']*[;&|(`[:space:]])?sudo\s')
	while IFS=: read -r line _; do
		fail "$file" "line ${line}: message to stderr, use log_*"
	done < <(code_lines "$file" | grep -E '^[0-9]+:\s*(echo|printf)\b.*>&2')
	while IFS=: read -r line _; do
		fail "$file" "line ${line}: local copy of a helper of mtl_common.sh"
	done < <(grep -nE '^(function\s+)?(run_as_root|as_root|log_info|log_error|log_warning|command_exists)\s*\(\)' "$file")

	out=$(bash "$file" -h 2>/dev/null) || rc=$?
	[ "$rc" -eq 0 ] || fail "$file" "-h exits ${rc}"
	[[ "$(head -n 1 <<<"$out")" == "Usage: ${name}"* ]] || fail "$file" "-h does not print 'Usage: ${name}'"

	rc=0
	bash "$file" --no-such-option >/dev/null 2>&1 </dev/null || rc=$?
	[ "$rc" -ne 0 ] || fail "$file" "an unknown option exits 0"

	out=$(bash -c '. "$1" && echo sourced-ok' _ "$file" 2>&1) || true
	[ "$out" = "sourced-ok" ] || fail "$file" "sourcing the script prints or exits: ${out:0:200}"
}

while read -r file; do
	echo "--- ${file}"
	check_static "$file"
done < <(
	find script -maxdepth 1 -type f -name '*.sh' ! -name mtl_common.sh | sort | xargs grep -L '^# MTL deprecated name:'
)

out=$(mktemp -d)
bash script/mtl_hash_sources.sh -o "${out}/root"
(cd /tmp && bash "${root_dir}/script/mtl_hash_sources.sh" -o "${out}/tmp")
grep -q '=' "${out}/root" || fail script/mtl_hash_sources.sh "-o writes no key=value line"
cmp -s "${out}/root" "${out}/tmp" || fail script/mtl_hash_sources.sh "the hashes change with the current directory"
# The cache key computed before a build must equal the hash after it writes untracked files.
mkdir -p tests/tools/RxTxApp/build_hash_test
echo untracked >tests/tools/RxTxApp/build_hash_test/output.o
bash script/mtl_hash_sources.sh -o "${out}/build"
rm -rf tests/tools/RxTxApp/build_hash_test
cmp -s "${out}/root" "${out}/build" || fail script/mtl_hash_sources.sh "an untracked build output changes the hashes"
rm -rf "${out:?}"

test_jpegxs_helpers() {
	local work config source_dir
	work=$(mktemp -d)
	config="${work}/kahawai.json"
	source_dir="${work}/source"
	cp kahawai.json "${config}"
	chmod 0644 "${config}"
	bash -c '. script/mtl_common.sh; register_plugin "$1" st22_svt_jpegxs "$2" >/dev/null' \
		_ "${config}" /opt/jpegxs/lib/libst_plugin_st22_svt_jpeg_xs.so ||
		fail script/mtl_common.sh "cannot update the plugin registry"
	python3 - "${config}" <<'PY' || fail script/mtl_common.sh "plugin registry update is incorrect"
import json
import sys

plugins = [item for item in json.load(open(sys.argv[1]))["plugins"] if item["name"] == "st22_svt_jpegxs"]
assert sum(item["enabled"] for item in plugins) == 1
assert next(item for item in plugins if item["enabled"])["path"] == "/opt/jpegxs/lib/libst_plugin_st22_svt_jpeg_xs.so"
PY
	[ "$(stat -c '%a' "${config}")" = 644 ] || fail script/mtl_common.sh "plugin registry mode changed"
	# build.sh creates the registry of a local install.
	bash -c '. script/mtl_common.sh; register_plugin "$1" st22_sample "$2" >/dev/null' \
		_ "${work}/conf/kahawai.json" /opt/mtl/lib/libst_plugin_st22_sample.so ||
		fail script/mtl_common.sh "cannot create the plugin registry"
	python3 - "${work}/conf/kahawai.json" <<'PY' || fail script/mtl_common.sh "created plugin registry is incorrect"
import json
import sys

assert json.load(open(sys.argv[1])) == {
    "plugins": [{"enabled": 1, "name": "st22_sample", "path": "/opt/mtl/lib/libst_plugin_st22_sample.so"}]
}
PY

	mkdir "${source_dir}"
	touch "${source_dir}/sentinel"
	if bash script/mtl_build_jpegxs.sh --source-dir "${source_dir}" >"${work}/source.log" 2>&1; then
		fail script/mtl_build_jpegxs.sh "accepted a source directory without CMakeLists.txt"
	fi
	grep -q 'Source directory does not contain CMakeLists.txt' "${work}/source.log" ||
		fail script/mtl_build_jpegxs.sh "did not validate the explicit source directory"
	[ -f "${source_dir}/sentinel" ] || fail script/mtl_build_jpegxs.sh "deleted the explicit source directory"
	rm -rf "${work:?}"
}

test_jpegxs_helpers

# The ICE version rule that mtl_build_drivers.sh, mtl_host_common.sh and
# activate-ice.sh share: "<driver version> <ICE version> <accepted: yes or no>".
test_ice_version_rule() {
	local driver ver want got refusal
	while read -r driver ver want; do
		got=no
		if bash -c '. script/mtl_common.sh; ice_driver_version_ok "$1" "$2"' _ "${driver}" "${ver}"; then
			got=yes
		fi
		[ "${got}" = "${want}" ] ||
			fail script/mtl_common.sh "ice_driver_version_ok '${driver}' '${ver}' is ${got}, not ${want}"
	done <<'CASES'
2.7.6 2.7.6 yes
Kahawai_2.7.6 2.7.6 no
2.10.1 2.10.1 yes
Kahawai_2.6.7 2.6.7 yes
Kahawai_1.13.7_20240220 1.13.7 yes
2.6.7 2.6.7 no
Kahawai_2.6.6 2.6.7 no
Kahawai_2.6.8 2.6.8 yes
2.6.8 2.6.8 no
CASES
	# The message, not any failure: a host without kernel headers fails as well.
	refusal=$(bash script/mtl_build_drivers.sh --driver ice --build-only --ice-version 2.6.8 2>&1 || true)
	grep -q 'No ICE patches for version 2.6.8' <<<"${refusal}" ||
		fail script/mtl_build_drivers.sh "did not refuse ICE 2.6.8, which is before 2.7.6 and has no patch folder"
}

test_ice_version_rule

# A fake /sys: the Secure Boot EFI variable (4 bytes of attributes, then the
# state) and two ice interfaces, one of them in a bond (a master).
test_ice_install_guards() {
	local sys out var=firmware/efi/efivars/SecureBoot-8be4df61-93ca-11d2-aa0d-00e098032b8c
	local check='. script/mtl_build_drivers.sh && if secure_boot_on; then echo on; else echo off; fi'
	sys=$(mktemp -d)
	out=$(SYS_ROOT=${sys} bash -c "${check}" 2>&1) || true
	[ "${out}" = off ] || fail script/mtl_build_drivers.sh "secure_boot_on with no EFI variable: ${out}"
	mkdir -p "${sys}/${var%/*}"
	printf '\x06\x00\x00\x00\x01' >"${sys}/${var}"
	out=$(SYS_ROOT=${sys} bash -c "${check}" 2>&1) || true
	[ "${out}" = on ] || fail script/mtl_build_drivers.sh "secure_boot_on with Secure Boot on: ${out}"
	printf '\x06\x00\x00\x00\x00' >"${sys}/${var}"
	out=$(SYS_ROOT=${sys} bash -c "${check}" 2>&1) || true
	[ "${out}" = off ] || fail script/mtl_build_drivers.sh "secure_boot_on with Secure Boot off: ${out}"

	mkdir -p "${sys}/bus/pci/drivers/ice" "${sys}/class/net/bond0" "${sys}/devices/a" "${sys}/devices/b" "${sys}/class/net/mtlfake0" "${sys}/class/net/mtlfake1"
	ln -s "${sys}/bus/pci/drivers/ice" "${sys}/devices/a/driver"
	ln -s "${sys}/bus/pci/drivers/ice" "${sys}/devices/b/driver"
	ln -s "${sys}/devices/a" "${sys}/class/net/mtlfake0/device"
	ln -s "${sys}/devices/b" "${sys}/class/net/mtlfake1/device"
	ln -s "${sys}/class/net/bond0" "${sys}/class/net/mtlfake1/master"
	out=$(SYS_ROOT=${sys} bash -c '. script/mtl_build_drivers.sh && ice_netdevs_in_use' 2>&1) || true
	[ "${out}" = mtlfake1 ] || fail script/mtl_build_drivers.sh "ice_netdevs_in_use gives '${out}', not mtlfake1"
	rm -rf "${sys}"
}

test_ice_install_guards

# "<MTL_LCORE_ARGUMENT> <isolated> <nohz_full> <CPUs named as missing, or ->".
test_lcores() {
	local sys lcores isolated nohz want out
	sys=$(mktemp -d)
	mkdir -p "${sys}/devices/system/cpu"
	while read -r lcores isolated nohz want; do
		echo "${isolated}" >"${sys}/devices/system/cpu/isolated"
		echo "${nohz}" >"${sys}/devices/system/cpu/nohz_full"
		out=$(MTL_LCORE_ARGUMENT=${lcores#unset} SYS_ROOT=${sys} \
			bash .github/scripts/ci/host/configure-host.sh lcores 2>&1 >/dev/null) || true
		[[ ${want} = - && -z ${out} || ${out} == "CPUs ${want} of "* ]] ||
			fail .github/scripts/ci/host/configure-host.sh "lcores ${lcores} ${isolated} ${nohz}: '${out}'"
	done <<'CASES'
54-55,118 54-63,118-127 54-63,118-127 -
53-55 54-63 50-63 53
54-58 54-63 54-57 58
54-55 54-63 (null) 54,55
unset 0 (null) -
CASES
	rm -rf "${sys}"
}

test_lcores

# A fake /sys and host.conf: a kept plain port on vfio-pci, a kept E810 PF with
# 4 VFs, and a kept igc port that the host now uses in a bond.
test_host_setup_kept_ports() {
	local sys dev out
	sys=$(mktemp -d)
	mkdir -p "${sys}/bus/pci/drivers/vfio-pci" "${sys}/bus/pci/drivers/ice" "${sys}/bus/pci/drivers/igc" "${sys}/class/net/bond0"
	for dev in 0000:32:00.0:125c:vfio-pci 0000:af:00.0:1592:ice 0000:33:00.0:125c:igc; do
		IFS=: read -r a b c id drv <<<"${dev}"
		mkdir -p "${sys}/bus/pci/devices/${a}:${b}:${c}"
		echo 0x8086 >"${sys}/bus/pci/devices/${a}:${b}:${c}/vendor"
		echo "0x${id}" >"${sys}/bus/pci/devices/${a}:${b}:${c}/device"
		ln -s "${sys}/bus/pci/drivers/${drv}" "${sys}/bus/pci/devices/${a}:${b}:${c}/driver"
	done
	echo 8 >"${sys}/bus/pci/devices/0000:af:00.0/sriov_totalvfs"
	mkdir -p "${sys}/class/net/mtlfake2"
	ln -s "${sys}/bus/pci/devices/0000:33:00.0" "${sys}/class/net/mtlfake2/device"
	ln -s "${sys}/class/net/bond0" "${sys}/class/net/mtlfake2/master"
	echo aa:bb:cc:dd:ee:02 >"${sys}/class/net/mtlfake2/address"
	printf '%s\n' "0000:32:00.0 8086:125c mac=aa:bb:cc:dd:ee:01" "0000:af:00.0:4 8086:1592" \
		"0000:33:00.0 8086:125c mac=aa:bb:cc:dd:ee:01" >"${sys}/host.conf"
	entry() { SYS_ROOT=${sys} bash -c ". script/mtl_host_setup.sh && HOST_CONF=${sys}/host.conf && port_entry $1" 2>&1 || true; }
	out=$(entry 0000:32:00.0)
	[ "${out}" = "0000:32:00.0 8086:125c mac=aa:bb:cc:dd:ee:01" ] ||
		fail script/mtl_host_setup.sh "port_entry of a kept port on vfio-pci loses its MAC: ${out}"
	out=$(entry 0000:af:00.0)
	[ "${out}" = "0000:af:00.0:4 8086:1592" ] || fail script/mtl_host_setup.sh "port_entry of a kept PF with 4 VFs: ${out}"
	out=$(entry 0000:33:00.0)
	grep -q 'is in use by the host' <<<"${out}" ||
		fail script/mtl_host_setup.sh "port_entry takes a kept port that the host uses: ${out}"
	rm -rf "${sys}"
}

test_host_setup_kept_ports

# mtl_nicctl moves a port to the kernel only from a DPDK driver: an ice PF with
# no interface here (another network namespace) stays on ice.
test_nicctl_dpdk_driver() {
	local work out
	work=$(mktemp -d)
	# shellcheck disable=SC2016 # $DRV expands in the stand-in, not here.
	printf '#!/bin/sh\necho "0000:af:00.0 E810 if= drv=$DRV unused=vfio-pci"\n' >"${work}/dpdk-devbind.py"
	chmod +x "${work}/dpdk-devbind.py"
	for case in ice:no vfio-pci:yes; do
		out=$(DRV=${case%:*} PATH="${work}:${PATH}" bash -c '. script/mtl_nicctl.sh && bdf=0000:af:00.0 && if on_dpdk_driver; then echo yes; else echo no; fi' 2>&1) || true
		[ "${out}" = "${case#*:}" ] || fail script/mtl_nicctl.sh "on_dpdk_driver for drv=${case%:*}: ${out}"
	done
	rm -rf "${work}"
}

test_nicctl_dpdk_driver

# Root writes each file, so the file that the account cannot write is a missing one.
# Three DSA devices of node 0 on vfio-pci; /dev/vfio/8 is of another account.
test_dma_get() {
	local sys group out
	sys=$(mktemp -d)
	mkdir -p "${sys}/vfio-pci"
	for group in 7 8 9; do
		mkdir -p "${sys}/pci/0000:0${group}:01.0" "${sys}/groups/${group}"
		echo 0x8086 >"${sys}/pci/0000:0${group}:01.0/vendor"
		echo 0x0b25 >"${sys}/pci/0000:0${group}:01.0/device"
		echo 0 >"${sys}/pci/0000:0${group}:01.0/numa_node"
		ln -s "${sys}/vfio-pci" "${sys}/pci/0000:0${group}:01.0/driver"
		ln -s "${sys}/groups/${group}" "${sys}/pci/0000:0${group}:01.0/iommu_group"
		[ "${group}" = 8 ] || touch "${sys}/${group}"
	done
	out=$(bash -c '. script/mtl_dma_setup.sh && SYSFS_PCI_DEVICES=$1/pci VFIO_DIR=$1 && main get 0000:07:01.0' _ "${sys}" 2>&1) || true
	[ "${out}" = 0000:07:01.0,0000:09:01.0 ] || fail script/mtl_dma_setup.sh "get gives '${out}'"
	rm -rf "${sys}"
}

test_dma_get

# Prints the flags that hardening_flags of mtl_common.sh sets for CC $1, CFLAGS $2,
# CPPFLAGS $3 and MTL_HARDENING $4 (default: 1, whatever the caller exports).
dependency_flags() {
	CC=$1 CFLAGS=$2 CPPFLAGS=$3 MTL_HARDENING=${4-1} bash -c '. script/mtl_common.sh && hardening_flags && echo "${HARDENING_CFLAGS}|${HARDENING_LDFLAGS}"' 2>&1
}

# The stand-in compiler takes each flag and applies level 3, or 2 with -DMTL_GCC11.
test_dependency_hardening_flags() {
	local work out cc max value
	local compile='-fstack-protector-strong -fstack-clash-protection -fcf-protection=full'
	local link='-Wl,-z,relro -Wl,-z,now -Wl,-z,noexecstack'
	work=$(mktemp -d)
	printf '#!/bin/sh\ncase " $* " in *" -DMTL_GCC11 "*) echo "#define __USE_FORTIFY_LEVEL 2" ;; *) echo "#define __USE_FORTIFY_LEVEL 3" ;; esac\n' >"${work}/cc"
	chmod +x "${work}/cc"
	out=$(dependency_flags "${work}/cc -m64" "" "") || true
	[ "${out}" = "${compile} -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=3|${link}" ] ||
		fail script/mtl_common.sh "hardening_flags with a CC of two words: ${out}"
	out=$(dependency_flags "${work}/cc" "-DMTL_GCC11" "") || true
	[ "${out}" = "${compile} -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=2|${link}" ] ||
		fail script/mtl_common.sh "hardening_flags takes level 3 where the compiler applies 2: ${out}"
	out=$(dependency_flags "${work}/cc" "-O2 -D_FORTIFY_SOURCE=2" "") || true
	[ "${out}" = "${compile}|${link}" ] || fail script/mtl_common.sh "hardening_flags adds a level to the one of CFLAGS: ${out}"
	out=$(dependency_flags "${work}/cc" "-O2" "-Wp,-D_FORTIFY_SOURCE=3") || true
	[ "${out}" = "${compile}|${link}" ] || fail script/mtl_common.sh "hardening_flags adds a level to the one of CPPFLAGS: ${out}"
	out=$(dependency_flags "${work}/cc" "-O2 -g -O0" "") || true
	[ "${out}" = "${compile}|${link}" ] || fail script/mtl_common.sh "hardening_flags adds a level to an -O0 build: ${out}"
	out=$(dependency_flags "${work}/cc" "-O1 -fsanitize=address" "") || true
	[ "${out}" = "${compile}|${link}" ] || fail script/mtl_common.sh "hardening_flags adds a level to a sanitizer build: ${out}"
	out=$(dependency_flags "${work}/cc" "-O0" "-Os") || true
	[ "${out}" = "${compile} -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=3|${link}" ] ||
		fail script/mtl_common.sh "hardening_flags takes no -O of CPPFLAGS after CFLAGS: ${out}"
	if dependency_flags "${work}/missing" "" "" >/dev/null; then
		fail script/mtl_common.sh "hardening_flags passes without a compiler"
	fi
	out=$(dependency_flags "${work}/cc" "" "" 0) || true
	if [ "${out##*$'\n'}" != "|" ] || [[ ${out} != *"MTL_HARDENING=0: the dependency is built without the hardening flags"* ]]; then
		fail script/mtl_common.sh "hardening_flags sets flags, or doesn't warn, with MTL_HARDENING=0: ${out}"
	fi
	for value in 1 ""; do
		out=$(dependency_flags "${work}/cc" "" "" "${value}") || true
		[ "${out}" = "${compile} -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=3|${link}" ] ||
			fail script/mtl_common.sh "hardening_flags with MTL_HARDENING='${value}': ${out}"
	done
	if dependency_flags "${work}/cc" "" "" 2 >/dev/null; then
		fail script/mtl_common.sh "hardening_flags takes MTL_HARDENING=2"
	fi
	rm -rf "${work:?}"
	# A real compiler gets the highest level that it applies.
	for cc in gcc clang; do
		command -v "${cc}" >/dev/null || continue
		max=$("${cc}" -O2 -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=3 -include string.h -dM -E -x c /dev/null |
			sed -n 's/^#define __USE_FORTIFY_LEVEL //p')
		out=$(dependency_flags "${cc}" "" "") || true
		[[ ${out} == *" -D_FORTIFY_SOURCE=${max}|"* ]] || fail script/mtl_common.sh "hardening_flags gives ${cc} another level than ${max}: ${out}"
	done
}

test_dependency_hardening_flags

bash script/mtl_check_dpdk_patches.sh || fail script/mtl_check_dpdk_patches.sh "the DPDK patches do not apply clean"
bash script/mtl_build_ebpf_xdp.sh --check build || echo "mtl_build_ebpf_xdp.sh --check build: the host does not have each package"

if [ "$failures" -ne 0 ]; then
	echo "${failures} fault(s)." >&2
	exit 1
fi
echo "All scripts have the common structure."
