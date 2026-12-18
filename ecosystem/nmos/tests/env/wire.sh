#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
#
# The network namespace of the DPDK tests (e2e/test_dpdk.py). Each ST 2022-7 leg is a
# bridge with two veth pairs: dtx sends on vtx<n> and drx receives on vrx<n>, both on
# dpdk_af_packet ports; the bridge ports are ta<n> and ra<n>. The bridge floods (no
# IGMP snooping). The af_packet PMD bypasses the qdisc of its own interface, so the
# tests put tc netem on ra<n>, the way to drx, and capture ta<n> (what dtx sent) and
# vrx<n> (what drx got).
#
#   dtx vtx0 ── ta0 [br0] ra0 ── vrx0 drx      red
#   dtx vtx1 ── ta1 [br1] ra1 ── vrx1 drx      blue
set -euo pipefail

rm -f /tmp/wire.ready # the mark of the healthcheck (compose.yaml)
for i in 0 1; do
	ip link add "br${i}" type bridge mcast_snooping 0
	ip link add "vtx${i}" type veth peer name "ta${i}"
	ip link add "vrx${i}" type veth peer name "ra${i}"
	ip link set "ta${i}" master "br${i}"
	ip link set "ra${i}" master "br${i}"
	ip addr add "198.18.4${i}.11/24" dev "vtx${i}"
	ip addr add "198.18.4${i}.12/24" dev "vrx${i}"
	for dev in "br${i}" "ta${i}" "ra${i}" "vtx${i}" "vrx${i}"; do
		ip link set "${dev}" up
	done
done
touch /tmp/wire.ready
exec sleep infinity
