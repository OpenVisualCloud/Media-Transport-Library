#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
#
# Entry point of a node container: node.sh <name> <arguments of mtl_nmos_test_node>.
# kernel:red and kernel:blue name the interface of each network, as Docker gives
# the interface names in an order of its own. The files of the node go to
# /run/nmos/<name>.*: the log, the stats, the IGMP groups and the ready mark.
# The log level is 2 (info) unless the arguments give another.

set -euo pipefail

name=$1
shift
ifname() {
	ip -o -4 addr show | awk -v net="$1" 'index($4, net) == 1 { print $2; exit }'
}
red=$(ifname 198.18.10.)
blue=$(ifname 198.18.20.)
args=()
for arg in "$@"; do
	arg=${arg//kernel:red/kernel:${red}}
	args+=("${arg//kernel:blue/kernel:${blue}}")
done
rm -f "/run/nmos/${name}.ready"
exec "/opt/nmos/${NMOS_NODE_BUILD}/mtl_nmos_test_node" --log-level 2 "${args[@]}" \
	--stats "/run/nmos/${name}.json" --igmp "/run/nmos/${name}.igmp" \
	--ready "/run/nmos/${name}.ready" >"/run/nmos/${name}.log" 2>&1
