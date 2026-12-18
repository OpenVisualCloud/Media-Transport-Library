# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2026 Intel Corporation

project('mtl_nmos', 'c', 'cpp',
  default_options: ['buildtype=release', 'warning_level=2', 'cpp_std=c++17', 'c_std=gnu11', 'b_pie=true'],
  version: run_command(find_program('cat'), files('../../VERSION'), check: true).stdout().strip())

cc = meson.get_compiler('c')
cpp = meson.get_compiler('cpp')

mtl_dep = dependency('mtl', required : true)
thread_dep = dependency('threads')
# nmos-cpp installs a CMake package only (no pkg-config file). Its headers and those of
# cpprest-lts warn under -Wunused-parameter: system headers, also outside /usr/local.
nmos_cmake_dep = dependency('nmos-cpp', method : 'cmake', modules : ['nmos-cpp::nmos-cpp'], required : true,
  include_type : 'system')
# meson does not follow what the nmos-cpp CMake targets link through $<LINK_ONLY:...>
# libdns_sd (Avahi) is LGPL-2.1-or-later: the shared library, also with prefer_static
nmos_dep = declare_dependency(dependencies : [nmos_cmake_dep,
  cpp.find_library('json_schema_validator', required : true),
  cpp.find_library('dns_sd', required : true, static : false)])

# Compiler hardening, see doc/getting_started/build_advanced.md
langs = ['c', 'cpp']
add_project_arguments('-fstack-protector-strong', '-fstack-clash-protection', '-fcf-protection=full',
  '-Wformat', '-Wformat-security', '-Werror=format-security', '-Wimplicit-fallthrough', language : langs)
foreach lang : langs
  if get_option('optimization') not in ['0', 'plain'] and get_option('b_sanitize') == 'none' and not get_option('enable_asan') and not ' '.join(get_option(lang + '_args')).contains('_FORTIFY_SOURCE')
    fortify = meson.get_compiler(lang).get_define('__USE_FORTIFY_LEVEL', prefix : '#include <string.h>',
      args : ['-O2', '-U_FORTIFY_SOURCE', '-D_FORTIFY_SOURCE=3']) == '3' ? '3' : '2'
    add_project_arguments('-U_FORTIFY_SOURCE', '-D_FORTIFY_SOURCE=' + fortify, language : lang)
  endif
endforeach
add_project_arguments('-D_GLIBCXX_ASSERTIONS', language : 'cpp')
add_project_link_arguments('-Wl,-z,relro', '-Wl,-z,now', '-Wl,-z,noexecstack', language : langs)

nmos_args = ['-Wall', '-Wunused-parameter']
# enable warning as error for non debug build
if get_option('buildtype') != 'debug'
  nmos_args += ['-Werror']
endif
if get_option('test_hooks')
  nmos_args += ['-DMTL_NMOS_TEST_HOOKS']
endif

# default no asan dep
asan_dep = []
if get_option('enable_asan')
  message('Enable -fsanitize=address')
  # GCC 13 under ASan reports libstdc++ <regex> internals as maybe-uninitialized, and the
  # one-character read of cpprest-lts containerstream.h (read_byte) as array-bounds
  nmos_args += ['-fsanitize=address', '-fno-omit-frame-pointer', '-Wno-error=maybe-uninitialized',
    '-Wno-error=array-bounds']
  asan_dep = cc.find_library('asan', required : true)
endif

nmos_inc = include_directories('include')
model_sources = files('src/model/model.cpp', 'src/model/translate.cpp', 'src/engine/activation.cpp',
  'src/engine/http_guard.cpp', 'src/engine/request_gate.cpp')
nmos_sources = model_sources + files('src/api/mtl_nmos.cpp', 'src/binding/mtl_binding.cpp', 'src/engine/node.cpp')

mtl_nmos_lib = static_library('mtl_nmos', nmos_sources,
  c_args : nmos_args, cpp_args : nmos_args,
  include_directories : nmos_inc,
  # asan should be always the first dep
  dependencies : [asan_dep, mtl_dep, nmos_dep, thread_dep],
  pic : true,
  install : true)
install_headers('include/mtl_nmos.h', subdir : 'mtl')
install_data('third-party-programs.txt', install_dir : get_option('datadir') / 'doc' / 'mtl_nmos')
mtl_nmos_dep = declare_dependency(link_with : mtl_nmos_lib, include_directories : nmos_inc,
  dependencies : [mtl_dep, nmos_dep, thread_dep])

executable('mtl_nmos_node', 'app/mtl_nmos_node.c',
  c_args : nmos_args, dependencies : [asan_dep, mtl_nmos_dep], install : true)

if get_option('enable_tests')
  gtest_dep = dependency('gtest', main : true, required : true)
  unit = executable('mtl_nmos_unit', files('tests/unit/engine_test.cpp', 'src/engine/node.cpp') +
    files('tests/unit/model_test.cpp', 'tests/unit/activation_test.cpp',
      'tests/unit/http_guard_test.cpp', 'tests/unit/request_gate_test.cpp') +
    # the C API and the bindings, over fakes of the MTL calls (api_test.cpp)
    files('tests/unit/api_test.cpp', 'src/api/mtl_nmos.cpp', 'src/binding/mtl_binding.cpp') +
    model_sources,
    cpp_args : nmos_args, include_directories : [include_directories('src'), nmos_inc],
    # the MTL headers only: the unit tests need no libmtl and no DPDK
    dependencies : [asan_dep, mtl_dep.partial_dependency(compile_args : true, includes : true),
      nmos_dep, gtest_dep, thread_dep])
  test('mtl_nmos_unit', unit)
endif

# The tools of the e2e tests: only in a build with the failure injection that they
# drive, never installed.
if get_option('test_hooks')
  executable('mtl_nmos_test_node', 'tests/tools/mtl_nmos_test_node.c',
    c_args : nmos_args, dependencies : [asan_dep, mtl_nmos_dep])
  executable('wirecap', 'tests/tools/wirecap.c', c_args : nmos_args, dependencies : [asan_dep])
endif
