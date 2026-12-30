# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation

# The tests of the st20p elements, against the installed MTL and GStreamer that the plugins
# are built against, with the MTL sessions stubbed.
# script/mtl_build_gstreamer_plugin.sh unit builds and runs them.
# ASan sees a write of the plugin behind a frame or a buffer. It does not see all writes of
# libmtl, which is not instrumented: the RX test checks the size of the buffer for these.
# b_lundef has to be off for ASan.
project('gstreamer_mtl_plugins_tests', 'c', 'cpp',
  default_options : ['buildtype=debugoptimized', 'warning_level=2', 'b_pie=true', 'b_sanitize=address', 'b_lundef=false'])

# Compiler hardening, see doc/getting_started/build_advanced.md
add_project_arguments('-fstack-protector-strong', '-fstack-clash-protection', '-fcf-protection=full',
  '-Wformat', '-Wformat-security', '-Werror=format-security', '-Wimplicit-fallthrough', language : ['c', 'cpp'])
add_project_arguments('-D_GLIBCXX_ASSERTIONS', language : 'cpp')
add_project_link_arguments('-Wl,-z,relro', '-Wl,-z,now', '-Wl,-z,noexecstack', language : 'cpp')

mtl_dep = dependency('mtl', required : true)
gst_deps = [dependency('gstreamer-1.0', version : '>=1.19', required : true),
            dependency('gstreamer-base-1.0', version : '>=1.19', required : true),
            dependency('gstreamer-video-1.0', required : true),
            dependency('gstreamer-audio-1.0', required : true)]
gtest_dep = dependency('gtest', main : true, required : true)
threads_dep = dependency('threads', required : true)

executable('GstreamerPluginUnitTest', 'gst_common_harness.c', 'gst_st20p_tx_harness.c', 'gst_st20p_rx_harness.c',
  'gst_st20p_test.cpp',
  # As in the plugin build.
  c_args : ['-Wall', '-Werror', '-Wno-discarded-qualifiers', '-Wno-stringop-truncation'],
  cpp_args : ['-Wall', '-Werror'],
  # A local install (MTL_INSTALL_PREFIX) is on no loader path.
  build_rpath : mtl_dep.get_variable(pkgconfig : 'libdir'),
  dependencies : [mtl_dep, gtest_dep, threads_dep] + gst_deps,
  install : false)
