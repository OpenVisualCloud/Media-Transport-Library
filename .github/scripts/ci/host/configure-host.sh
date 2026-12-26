#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation

set -euo pipefail

root_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)
local_install="${root_dir}/.local_install"

case "$1" in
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
shadow)
	# The tree the SUT validated, and the scripts that validate and prepare a host,
	# at the same path: the shadow host runs exactly what the SUT runs.
	remote="${SHADOW_USER}@${SHADOW_IP}"
	ssh_options=(-o StrictHostKeyChecking=accept-new -o BatchMode=yes -o ConnectTimeout=30)
	# shellcheck disable=SC2029
	ssh "${ssh_options[@]}" "$remote" "mkdir -p '${root_dir}'"
	rsync -azR --delete -e "ssh ${ssh_options[*]}" \
		"${root_dir}/./.local_install" \
		"${root_dir}/./script" \
		"${root_dir}/./tests" \
		"${root_dir}/./.github/scripts/ci/cache" \
		"${root_dir}/./.github/scripts/ci/host" \
		"${root_dir}/./versions.env" "${remote}:${root_dir}/"
	# shellcheck disable=SC2029
	ssh "${ssh_options[@]}" "$remote" "bash '${root_dir}/script/mtl_dma_setup.sh' reset"
	;;
*)
	echo "unknown configure-host mode: $1" >&2
	exit 2
	;;
esac
