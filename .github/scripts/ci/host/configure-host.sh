#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation

set -euo pipefail

root_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)

case "$1" in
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
