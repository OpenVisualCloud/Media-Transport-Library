#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
#
# Stops the test processes, removes the RAM disks of a killed run, and makes the
# ports of MTL_TEST_PORTS stable again (stabilize-nics.sh). With SHADOW_IP it does
# the same on the shadow host: the end of a job does not stop an application that
# the job started there over SSH.
#
# cleanup.sh local: only this host.

set -uo pipefail

host_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
root_dir=$(cd "$host_dir/../../../.." && pwd)

cleanup_local() {
	local watch
	watch="/tmp/mtl_compare_watch_$(id -un).pid"
	killall -SIGKILL gtest.sh mtl_nicctl.sh KahawaiTest ffmpeg gst-launch-1.0 RxTxApp RxTxApp_main
	killall -SIGINT pytest MtlManager phc2sys ptp4l netsniff-ng
	# The suite runs as "python -m pytest"; [-] keeps pkill off its own command line.
	pkill -INT -f '[-]m pytest'
	# The process that a cancelled performance run left: it counts the memory traffic, and
	# in a comparison of two builds it also moves the threads of each RxTxApp.
	if [ -O "$watch" ]; then
		kill "$(cat "$watch")"
		rm -f "$watch"
	fi
	sleep 2
	rm -rf "/dev/shm/mtl-$(id -un)"
	bash "$host_dir/stabilize-nics.sh"
}

# The scripts go first: the shadow host can have none yet, or those of another branch.
# Its login shell sets its MTL_TEST_PORTS.
cleanup_shadow() {
	local remote="${SHADOW_USER}@${SHADOW_IP}"
	local ssh_options=(-o StrictHostKeyChecking=accept-new -o BatchMode=yes -o ConnectTimeout=30)
	# shellcheck disable=SC2029
	ssh "${ssh_options[@]}" "$remote" "mkdir -p '${root_dir}'" &&
		rsync -azR --delete -e "ssh ${ssh_options[*]}" "${root_dir}/./.github/scripts" "${remote}:${root_dir}/" &&
		ssh "${ssh_options[@]}" "$remote" "bash -lc \"'${root_dir}/.github/scripts/ci/host/cleanup.sh' local\""
}

cleanup_local
rc=$?
if [ "${1:-}" != local ] && [ -n "${SHADOW_IP:-}" ]; then
	echo "Cleanup of the shadow host ${SHADOW_IP}"
	cleanup_shadow || {
		echo "Error: the cleanup of the shadow host ${SHADOW_IP} failed" >&2
		rc=1
	}
fi
exit "$rc"
