#!/bin/bash

# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation

# build_ffmpeg.sh - build FFmpeg with the MTL devices (ecosystem/ffmpeg_plugin)
# on Windows, and ffplay as a viewer of the received stream.
#
# Run it in the MSYS2 UCRT64 shell, from the MTL tree, after the release
# build of doc/platforms/windows_build.md: it takes MTL from the MSYS2 prefix. It
# downloads FFmpeg release/<FFMPEG_VERSION of versions.env>, puts the MTL
# devices and the patches of ecosystem/ffmpeg_plugin/<version> in it, and
# installs ffmpeg, ffprobe, ffplay and the FFmpeg DLLs into the output
# folder. FFmpeg stays LGPL (no --enable-gpl). package.sh --ffmpeg
# <dir>/install puts them in the installer as an optional component.
#
# Needs: pacboy -S SDL2:p openh264:p, and pacman -S make nasm diffutils patch unzip.
#
# Usage: windows/scripts/build_ffmpeg.sh [--out <dir>] [--jobs <n>]
#
#   --out   Output folder (default: build_ffmpeg). The FFmpeg tree is in
#           <dir>/src, the install in <dir>/install.
#   --jobs  Parallel make jobs (default: the number of CPUs).

set -euo pipefail

die() {
	echo "build_ffmpeg.sh: $*" >&2
	exit 1
}

out=build_ffmpeg
jobs="$(nproc)"
while [ $# -gt 0 ]; do
	case "$1" in
	--out) out="$2" && shift ;;
	--jobs) jobs="$2" && shift ;;
	-h | --help) sed -n '6,24p' "$0" | sed 's/^# \{0,1\}//' && exit 0 ;;
	*) die "unknown argument: $1 (see --help)" ;;
	esac
	shift
done

[ -n "${MSYSTEM_PREFIX:-}" ] || die "run this in the MSYS2 UCRT64 shell"
if [ ! -f versions.env ] || [ ! -d ecosystem/ffmpeg_plugin ]; then die "run this from the MTL tree"; fi
pkg-config --exists mtl || die "no mtl.pc: run ./build.sh release first"
for p in sdl2 openh264; do pkg-config --exists "$p" || die "no $p: pacboy -S SDL2:p openh264:p"; done
for c in make nasm unzip patch; do command -v "$c" >/dev/null || die "no $c: pacman -S make nasm unzip patch"; done
# shellcheck source=/dev/null
. ./versions.env
plugin=ecosystem/ffmpeg_plugin
[ -d "$plugin/$FFMPEG_VERSION" ] || die "no MTL patches for FFmpeg $FFMPEG_VERSION in $plugin"

mkdir -p "$out"
archive="$out/FFmpeg-release-$FFMPEG_VERSION.zip"
[ -s "$archive" ] || curl -fsSL --retry 3 -o "$archive" \
	"https://github.com/FFmpeg/FFmpeg/archive/refs/heads/release/$FFMPEG_VERSION.zip" ||
	die "cannot download FFmpeg $FFMPEG_VERSION"
# A clean tree each run, so each patch applies to the release source.
src="$out/src"
rm -rf "$src" "$out/FFmpeg-release-$FFMPEG_VERSION"
unzip -q "$archive" -d "$out"
mv "$out/FFmpeg-release-$FFMPEG_VERSION" "$src"
# Without VERSION, ffbuild/version.sh gives the git version of the MTL tree.
cp -f "$src/RELEASE" "$src/VERSION"
cp -f "$plugin"/mtl_*.c "$plugin"/mtl_*.h "$src/libavdevice/"
for p in "$plugin/$FFMPEG_VERSION"/*.patch; do
	echo "build_ffmpeg.sh: patch $(basename "$p")"
	patch -d "$src" -p1 --batch --no-backup-if-mismatch -i "$(realpath "$p")" >/dev/null
done

install="$(realpath -m "$out/install")"
rm -rf "$install"
# --disable-w32threads: the MTL devices use pthreads, as MTL does.
(cd "$src" && ./configure --prefix="$install" --enable-shared --disable-static \
	--enable-sdl2 --enable-ffplay --disable-w32threads \
	--enable-libopenh264 --enable-encoder=libopenh264 --enable-mtl \
	--disable-doc --disable-debug) >"$out/configure.log" 2>&1 ||
	{
		tail -20 "$src/ffbuild/config.log"
		die "configure failed: $out/configure.log"
	}
make -C "$src" -j "$jobs" >"$out/make.log" 2>&1 || {
	grep -E 'error|Error' "$out/make.log" | head -20
	die "make failed: $out/make.log"
}
make -C "$src" install >"$out/install.log" 2>&1 || die "make install failed: $out/install.log"

# The DLLs of MSYS2 that the programs load (SDL2 loads SDL3.dll at run time,
# as package.sh says), so that the folder runs with no MSYS2 on the PATH. The
# MTL and DPDK DLLs stay in the MTL bin folder of the installer.
deps="$({ ldd "$install"/bin/*.exe "$install"/bin/*.dll || true; } | awk '$3 ~ "^'"$MSYSTEM_PREFIX"'/bin/" { print $3 }' | sort -u)"
[ -f "$MSYSTEM_PREFIX/bin/SDL3.dll" ] && deps="$(printf '%s\n%s\n' "$deps" "$MSYSTEM_PREFIX/bin/SDL3.dll" | sort -u)"
for dll in $deps; do
	case "$(basename "$dll")" in libmtl.dll) ;; *) cp -n "$dll" "$install/bin/" ;; esac
done
# libmtl.dll imports wpcap.dll, the runtime of npcap. With no npcap, the
# libpcap.dll of MSYS2 takes its place for this check, as in package.sh. The
# copy is last in PATH, so the wpcap.dll of npcap comes first. A missing DLL
# can open a dialog that stops the program, so the check has a time limit.
pcap="$out/pcap"
rm -rf "$pcap"
mkdir -p "$pcap"
[ -f "$MSYSTEM_PREFIX/bin/libpcap.dll" ] && cp "$MSYSTEM_PREFIX/bin/libpcap.dll" "$pcap/wpcap.dll"
PATH="$install/bin:$PATH:$pcap" timeout 120 "$install/bin/ffmpeg.exe" -hide_banner -devices 2>/dev/null |
	grep -q mtl_st20p || die "$install/bin/ffmpeg.exe has no mtl_st20p device"
echo "build_ffmpeg.sh: FFmpeg $FFMPEG_VERSION with the MTL devices in $install"
