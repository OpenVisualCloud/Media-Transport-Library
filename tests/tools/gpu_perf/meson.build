# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation

project('mtl_gpu_perf', 'c', default_options: ['buildtype=release', 'warning_level=2', 'b_pie=true'],
  version: run_command(find_program('cat'), files('../../../VERSION'), check: true).stdout().strip(),)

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

mtl = dependency('mtl', required : true)
level_zero = dependency('level-zero', required : true)
libm = cc.find_library('m', required : true)
libpthread = cc.find_library('pthread', required : true)

gpu_perf_c_args = []
if get_option('buildtype') != 'debug'
  gpu_perf_c_args += ['-Werror']
endif

# SPIR-V: the driver of each GPU compiles it for its device
kernels = custom_target('kernels',
  input : 'kernels.cl',
  output : 'kernels.spv',
  command : [find_program('ocloc'), 'compile', '-spv_only', '-file', '@INPUT@', '-device',
    get_option('gpu_device'), '-options', '-cl-fast-relaxed-math -cl-mad-enable',
    '-o', '@OUTPUT@'],
  build_by_default : true)

executable('gpu_perf', 'gpu_perf.c', 'reference.c',
  c_args : gpu_perf_c_args,
  dependencies: [mtl, level_zero, libpthread, libm],
  install: false,
)
