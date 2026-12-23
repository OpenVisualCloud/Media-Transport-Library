# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation

# RxTxAppUnitTest: the fast metadata mode of RxTxApp, with no NIC. task ci:rxtxapp-unit
# builds and runs it. fmd_harness.c compiles the fast metadata sources in place. The
# archive holds all the app sources, with main renamed: the link takes no member of a file
# that fmd_harness.c includes, because the harness defines each symbol of that file.
add_languages('cpp', required : true)

rxtxapp_ut_lib = static_library('rxtxapp_ut', sources,
  c_args : app_c_args + ['-Dmain=st_app_unit_main'],
  dependencies : app_deps,
  install : false)

# libmtl loads DPDK, and only a DT_RPATH of the test also covers the libraries of libmtl
rxtxapp_dpdk = dependency('libdpdk', required : false)
rxtxapp_ut_rpath = rxtxapp_dpdk.found() ? rxtxapp_dpdk.get_variable(pkgconfig : 'libdir') : ''

executable('RxTxAppUnitTest', 'fmd_harness.c', 'fmd_test.cpp',
  c_args : app_c_args,
  cpp_args : ['-Wall', '-Werror'],
  override_options : ['cpp_std=c++17'],
  link_args : ['-Wl,--disable-new-dtags'],
  build_rpath : rxtxapp_ut_rpath,
  link_with : rxtxapp_ut_lib,
  dependencies : app_deps + [dependency('gtest', main : true, required : true)],
  install : false)
