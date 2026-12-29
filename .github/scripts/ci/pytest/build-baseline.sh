#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation
#
# Builds the two versions that a performance run compares, both on this host with the
# same tools: the ref BASELINE in .compare/a, the commit of the checkout in .compare/b
# (doc/development/perf_compare.md). The next checkout removes .compare.

set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/../../../.."

root=$PWD
prefix=${root}/.local_install
work=${root}/.compare
lib=lib/x86_64-linux-gnu
# As build.sh: a program finds the libraries of its own tree, also after the move.
# The first two paths are for bin/, the last one is for the libraries.
rpath="-Wl,--disable-new-dtags,-rpath,\$ORIGIN/../${lib}:\$ORIGIN/../../dpdk/${lib}:\$ORIGIN/../../../dpdk/${lib}"

move_trees() {
	mkdir -p "$2"
	rm -rf "$2/dpdk" "$2/mtl"
	mv "$1/dpdk" "$1/mtl" "$2/"
}

# Commit $1 into $2. It builds at .local_install, because DPDK keeps that path.
build() {
	local src=${work}/src pc=${prefix}/dpdk/${lib}/pkgconfig libs
	rm -rf "$src" && mkdir -p "$src"
	git archive "$1" | tar -x -C "$src"
	# The build script of this checkout, so that an older version builds the same way.
	cp script/mtl_build_dpdk.sh script/mtl_common.sh "${src}/script/"
	# An older versions.env has no DPDK_MTL_MINOR_VER.
	DPDK_MTL_MINOR_VER='' MTL_INSTALL_PREFIX=${prefix}/mtl \
		bash "${src}/script/mtl_build_dpdk.sh" -f
	LDFLAGS=$rpath PKG_CONFIG_PATH=$pc meson setup "${src}/build" "$src" \
		--prefix="${prefix}/mtl" -Dbuildtype=release
	ninja -C "${src}/build" install
	# The tools of the account can need its own LD_LIBRARY_PATH.
	libs=${prefix}/mtl/${lib}:${prefix}/dpdk/${lib}${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}
	LDFLAGS=$rpath LD_LIBRARY_PATH=$libs PKG_CONFIG_PATH=${prefix}/mtl/${lib}/pkgconfig:$pc \
		meson setup "${src}/build-rxtxapp" "${src}/tests/tools/RxTxApp" -Dbuildtype=release
	LD_LIBRARY_PATH=$libs ninja -C "${src}/build-rxtxapp"
	install -D "${src}/build-rxtxapp/RxTxApp" "${prefix}/mtl/bin/RxTxApp"
	move_trees "$prefix" "$2"
	rm -rf "$src"
}

name=${BASELINE:?BASELINE is required}
# No option, and no comma, which separates the names in --compare_names.
[[ $name =~ ^[A-Za-z0-9][A-Za-z0-9._/~^-]*$ ]] || {
	echo "::error::The baseline is no branch, tag or SHA: ${name@Q}" >&2
	exit 1
}
a=$(git rev-parse --verify --quiet "origin/${name}^{commit}" ||
	git rev-parse --verify --quiet "${name}^{commit}") || {
	echo "::error::The baseline is no branch, tag or SHA of this repository: ${name}" >&2
	exit 1
}
b=$(git rev-parse HEAD)

rm -rf "$work"
move_trees "$prefix" "${work}/job"
trap 'move_trees "${work}/job" "$prefix"' EXIT
build "$a" "${work}/a"
if [[ $a == "$b" ]]; then cp -a "${work}/a" "${work}/b"; else build "$b" "${work}/b"; fi

{
	echo "COMPARE_BUILDS=${work}/a,${work}/b"
	echo "COMPARE_NAMES=${name} ${a:0:9},${MTL_BRANCH:-HEAD} ${b:0:9}"
} >>"${GITHUB_ENV:?GITHUB_ENV is required}"
