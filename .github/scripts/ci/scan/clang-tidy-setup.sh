#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation

# Writes compile_commands.json for clang-tidy: libmtl with its unit and fuzz
# targets, and the meson projects that build on it or on its headers. DPDK
# comes from a cache of main or the build artifact in .local_install; the
# projects find
# MTL through the mtl-uninstalled.pc that meson setup writes, so MTL is never
# built.
set -euo pipefail

# Install only the build tools and -dev headers meson setup and dtrace need.
# Avoids runtime GStreamer/FFmpeg/codec packages (~145 MB) that slow mirrors stall on.
apt_opts=(-o Acquire::Retries=3 -o Acquire::http::Timeout=30)
sudo env DEBIAN_FRONTEND=noninteractive apt-get "${apt_opts[@]}" update -q
sudo env DEBIAN_FRONTEND=noninteractive apt-get "${apt_opts[@]}" install -y --no-install-recommends \
	meson ninja-build pkg-config clang \
	libnuma-dev libjson-c-dev libpcap-dev libgtest-dev libgmock-dev \
	libssl-dev systemtap-sdt-dev libsdl2-dev libsdl2-ttf-dev \
	libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev libobs-dev

# The .pc files name static libraries that this host does not have.
dpdk=$PWD/.local_install/dpdk/lib/x86_64-linux-gnu/pkgconfig
sed -i '/^Requires.private:/d' "$dpdk"/*.pc
export PKG_CONFIG_PATH=$PWD/build/meson-uninstalled:$dpdk CC=clang CXX=clang++

meson setup build -Denable_unit_tests=true -Denable_fuzzing=true
meson compile -C build usdt_provider_header
# The projects include <mtl/...>, the path of an installed MTL, and MTL is not
# installed here. mtl-uninstalled.pc gives each project -I for build, so
# build/mtl gives the headers in include that path. Without it, clang-tidy
# stops at the first <mtl/...>. The error is in a header, not in the checked
# source file, so cpp-linter does not report it, and the file passes unchecked.
ln -sfn ../include build/mtl
for project in app tests plugins ld_preload manager tests/tools/RxTxApp ecosystem/gstreamer_plugin \
	tests/tools/gstreamer_tools ecosystem/obs_mtl/linux-mtl tools/set_tai_offset; do
	meson setup "build/$(basename "$project")" "$project"
done
# Their basename, tests, is the build directory of the tests project above.
meson setup build/ffmpeg_plugin_tests ecosystem/ffmpeg_plugin/tests
meson setup build/gstreamer_plugin_tests ecosystem/gstreamer_plugin/tests
meson setup build/rxtxapp_tests tests/tools/RxTxApp/tests
jq -s add build/compile_commands.json build/*/compile_commands.json >compile_commands.json
