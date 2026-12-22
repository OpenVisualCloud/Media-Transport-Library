# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation

project('mtl_ptp_shared_memory_pub', 'c',
  default_options: ['buildtype=release', 'warning_level=2', 'b_pie=true'],
)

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

pub_c_args = []
if get_option('buildtype') != 'debug'
  pub_c_args += ['-Werror']
endif

# the page layout of the reader in libmtl
executable('mtl-ptp-shared-memory-pub', 'mtl_ptp_shared_memory_pub.c',
  c_args : pub_c_args,
  include_directories : include_directories('../../lib/src'),
  dependencies : [cc.find_library('m'), dependency('threads')],
  install : true,
  install_dir : get_option('sbindir'),
)

test('phc_tracker', executable('phc_tracker_test', 'tests/phc_tracker_test.c',
  dependencies : [cc.find_library('m')],
  build_by_default : false,
))

test('page_file', executable('page_file_test', 'tests/page_file_test.c',
  build_by_default : false,
))

test('phc_read', executable('phc_read_test', 'tests/phc_read_test.c',
  dependencies : [cc.find_library('m')],
  build_by_default : false,
))

# main() of the tool in a child process, with a fake PHC and KVM
test('pub', executable('pub_test', 'tests/pub_test.c',
  include_directories : include_directories('../../lib/src'),
  dependencies : [cc.find_library('m'), dependency('threads')],
  build_by_default : false,
))
