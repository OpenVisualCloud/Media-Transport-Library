#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation

set -euo pipefail

root_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)
local_install="${root_dir}/.local_install"

case "$1" in
dpdk-plugins)
	# EAL loads the drivers from the pmds path baked into librte_eal when it exists,
	# so a link that an earlier CI version left there loads another tree's drivers.
	eal=$(find "${local_install}/dpdk" -name 'librte_eal.so.*' -print -quit)
	test -n "$eal"
	baked=$(grep -a -o -m1 -E '/[^"'"'"' ]*/dpdk/pmds-[0-9.]+' "$eal" || true)
	if [ -n "$baked" ] && [ -L "$baked" ]; then
		echo "${baked} is a stale link to DPDK drivers; remove it" >&2
		exit 1
	fi
	;;
make-executable)
	find "$local_install" -type f \( -name '*.so*' -o -path '*/bin/*' \) -exec chmod +x {} +
	;;
environment)
	jpeg_pc=$(find "${local_install}/jpegxs" -name SvtJpegxs.pc -print -quit)
	test -n "$jpeg_pc"
	# A fresh registry, so no entry of an earlier job's plugins survives.
	gst_registry="${RUNNER_TEMP:-/tmp}/gstreamer-registry.bin"
	rm -f "$gst_registry"
	{
		echo "GST_PLUGIN_PATH=${local_install}/gstreamer/gstreamer-1.0${GST_PLUGIN_PATH:+:$GST_PLUGIN_PATH}"
		echo "GST_REGISTRY=${gst_registry}"
		# The plugin registry build.sh wrote, restored with the MTL cache.
		echo "KAHAWAI_CFG_PATH=${local_install}/conf/kahawai.json"
		echo "PKG_CONFIG_PATH=$(dirname "$jpeg_pc"):${local_install}/dpdk/lib/x86_64-linux-gnu/pkgconfig:${local_install}/mtl/lib/x86_64-linux-gnu/pkgconfig"
	} >>"$GITHUB_ENV"
	printf '%s\n' "${local_install}/mtl/bin" "${local_install}/ffmpeg/bin" \
		"${local_install}/dpdk/bin" >>"$GITHUB_PATH"
	;;
lcores)
	# A host without isolated CPUs, such as a performance host, sets no MTL_LCORE_ARGUMENT.
	[ -n "${MTL_LCORE_ARGUMENT:-}" ] || {
		echo "MTL_LCORE_ARGUMENT is not set: the tests use any CPU"
		exit 0
	}
	cpus() { tr , '\n' <<<"$1" | while IFS=- read -r first last; do seq "$first" "${last:-$first}"; done | sort; }
	lcores=$(cpus "$MTL_LCORE_ARGUMENT")
	for list in isolated nohz_full; do
		missing=$(comm -23 <(echo "$lcores") <(cpus "$(<"${SYS_ROOT:-/sys}/devices/system/cpu/${list}")" 2>/dev/null) | paste -sd,)
		[ -z "$missing" ] || {
			echo "CPUs ${missing} of MTL_LCORE_ARGUMENT are not in /sys/devices/system/cpu/${list}" >&2
			exit 1
		}
	done
	;;
stray-libraries)
	# The install carries libmtl, DPDK, SVT-JPEG-XS and the plugins and finds
	# them relative to itself. A copy of one of them in a system directory is
	# what a tool that is not ours, or a stale linker cache, would find first.
	# Refuse to run beside one; the install needs no ldconfig.
	stray=$(find /lib /usr/lib /usr/lib64 /usr/local/lib /usr/local/lib64 \
		"${HOME:-/root}/.local/share/gstreamer-1.0/plugins" -maxdepth 3 \
		\( -name 'libmtl.so*' -o -name 'librte_eal.so*' -o -name 'libSvtJpegxs.so*' \
		-o -name 'libgstmtl_*.so' -o -name 'libst_plugin_st22_*.so' \) 2>/dev/null || true)
	if [ -n "$stray" ]; then
		{
			echo "stray copies of the install's libraries on this host; remove them:"
			while IFS= read -r line; do echo "  ${line}"; done <<<"$stray"
		} >&2
		exit 1
	fi
	echo "stray libraries: none"
	;;
shadow)
	# The tree the SUT validated, and the scripts that validate and prepare a host,
	# at the same path: the shadow host runs exactly what the SUT runs.
	# script/mtl_common.sh reads versions.env and patches/ice_drv for the ICE version
	# check of activate-ice.sh.
	remote="${SHADOW_USER:?SHADOW_USER is required}@${SHADOW_IP:?SHADOW_IP is required}"
	ssh_options=(-o StrictHostKeyChecking=accept-new -o BatchMode=yes -o ConnectTimeout=30)
	# shellcheck disable=SC2029
	ssh "${ssh_options[@]}" "$remote" "mkdir -p '${root_dir}'"
	rsync -azR --delete -e "ssh ${ssh_options[*]}" \
		"${root_dir}/./.local_install" \
		"${root_dir}/./script" \
		"${root_dir}/./patches/ice_drv" \
		"${root_dir}/./tests" \
		"${root_dir}/./.github/scripts/ci/cache" \
		"${root_dir}/./.github/scripts/ci/host" \
		"${root_dir}/./versions.env" "${remote}:${root_dir}/"
	# shellcheck disable=SC2029
	ssh "${ssh_options[@]}" "$remote" "cd '${root_dir}' &&
		bash .github/scripts/ci/host/activate-ice.sh && bash script/mtl_dma_setup.sh reset"
	;;
*)
	echo "unknown configure-host mode: $1" >&2
	exit 2
	;;
esac
