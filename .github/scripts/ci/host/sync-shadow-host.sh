#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
#
# Copies the build and the scripts of this host to the shadow host, at the same
# path, stops the application that a cancelled job left there, makes its ports
# stable again, as task cleanup does on this host, and binds its DMA devices.

set -euo pipefail

root_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)
remote="${SHADOW_USER}@${SHADOW_IP}"
ssh_options=(-o StrictHostKeyChecking=accept-new -o BatchMode=yes -o ConnectTimeout=30)

# shellcheck disable=SC2029
ssh "${ssh_options[@]}" "$remote" "mkdir -p '${root_dir}'"
rsync -azR --delete -e "ssh ${ssh_options[*]}" \
	"${root_dir}/./.local_install" \
	"${root_dir}/./script" \
	"${root_dir}/./.github/scripts" \
	"${root_dir}/./tests" \
	"${root_dir}/./versions.env" "${remote}:${root_dir}/"
# shellcheck disable=SC2029
ssh "${ssh_options[@]}" "$remote" "killall -q -KILL RxTxApp RxTxApp_main
	bash -lc \"'${root_dir}/.github/scripts/ci/host/stabilize-nics.sh'\" &&
	bash '${root_dir}/script/mtl_dma_setup.sh' reset"
