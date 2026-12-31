# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation

# The GStreamer elements mtl_session_*, one plugin. It is installed beside the older ones of
# the directory above, and shares no name with them.
project('gstreamer_mtl_session_plugin', 'c', default_options: ['buildtype=release', 'warning_level=2'],
        version: run_command(find_program('cat'), files('../../../VERSION'), check: true).stdout().strip(), license : 'LGPL')

cc = meson.get_compiler('c')

# Compiler hardening, see doc/getting_started/build_advanced.md
add_project_arguments('-fstack-protector-strong', '-fstack-clash-protection', '-fcf-protection=full',
  '-Wformat', '-Wformat-security', '-Werror=format-security', '-Wimplicit-fallthrough', language : 'c')
if get_option('optimization') not in ['0', 'plain'] and get_option('b_sanitize') == 'none' and not ' '.join(get_option('c_args')).contains('_FORTIFY_SOURCE')
  fortify = cc.get_define('__USE_FORTIFY_LEVEL', prefix : '#include <string.h>',
    args : ['-O2', '-U_FORTIFY_SOURCE', '-D_FORTIFY_SOURCE=3']) == '3' ? '3' : '2'
  add_project_arguments('-U_FORTIFY_SOURCE', '-D_FORTIFY_SOURCE=' + fortify, language : 'c')
endif
add_project_link_arguments('-Wl,-z,relro', '-Wl,-z,now', '-Wl,-z,noexecstack', language : 'c')

plugin_c_args = ['-DPACKAGE="gst-mtl-session"', '-DPACKAGE_VERSION="' + meson.project_version() + '"']
if get_option('buildtype') != 'debug'
  plugin_c_args += ['-Werror']
endif

library('gstmtl_session',
  'gst_mtl_session.c',
  'gst_mtl_session_sink.c',
  'gst_mtl_session_src.c',
  'gst_mtl_session_video.c',
  'gst_mtl_session_anc.c',
  'gst_mtl_session_clock.c',
  dependencies : [
    dependency('gstreamer-1.0', version : '>=1.20'),
    dependency('gstreamer-base-1.0', version : '>=1.20'),
    dependency('gstreamer-video-1.0'),
    dependency('gstreamer-audio-1.0'),
    dependency('mtl'),
  ],
  install : true,
  install_dir : join_paths(get_option('libdir'), 'gstreamer-1.0'),
  install_rpath : get_option('rpath'),
  c_args : plugin_c_args
)
