# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2022 Intel Corporation

project('mtl_app', 'c', default_options: ['buildtype=release', 'warning_level=2', 'b_pie=true'],
  version: run_command(find_program('cat'), files('../VERSION'), check: true).stdout().strip(),)

# allow experimental api
add_global_arguments('-DALLOW_EXPERIMENTAL_API', language : 'c')

# detect os
exec_env = host_machine.system()
set_variable('is_windows', exec_env == 'windows')

cc = meson.get_compiler('c')
toolchain = cc.get_id()

mtl = dependency('mtl', required : true)
libm = cc.find_library('m', required : true)
libpthread = cc.find_library('pthread', required : true)
libjson_c = dependency('json-c', required : true)
libpcap = dependency('pcap', required: true)

libsdl2 = dependency('sdl2', required: false)
if libsdl2.found()
  add_global_arguments('-DAPP_HAS_SDL2', language : 'c')
  set_variable('app_has_sdl2', true)
else
  message('SDL2 not found')
  set_variable('app_has_sdl2', false)
endif
libsdl2_ttf = dependency('SDL2_ttf', required: false)
if libsdl2_ttf.found()
  add_global_arguments('-DAPP_HAS_SDL2_TTF', language : 'c')
else
  message('SDL2_ttf not found')
endif

libopenssl = dependency('openssl', required : false)
if libopenssl.found()
  add_global_arguments('-DAPP_HAS_SSL', language : 'c')
else
  message('openssl not found')
endif

# add source file
subdir('tools')
subdir('sample')
subdir('perf')
subdir('v4l2_to_ip')

app_c_args = []
app_ld_args = []

# Compiler hardening, see doc/getting_started/build_advanced.md
if not is_windows
  add_project_arguments('-fstack-protector-strong', '-fstack-clash-protection', '-fcf-protection=full',
    '-Wformat', '-Wformat-security', '-Werror=format-security', '-Wimplicit-fallthrough', language : 'c')
  if get_option('optimization') not in ['0', 'plain'] and get_option('b_sanitize') == 'none' and not ' '.join(get_option('c_args')).contains('_FORTIFY_SOURCE')
    fortify = cc.get_define('__USE_FORTIFY_LEVEL', prefix : '#include <string.h>',
      args : ['-O2', '-U_FORTIFY_SOURCE', '-D_FORTIFY_SOURCE=3']) == '3' ? '3' : '2'
    add_project_arguments('-U_FORTIFY_SOURCE', '-D_FORTIFY_SOURCE=' + fortify, language : 'c')
  endif
  add_project_link_arguments('-Wl,-z,relro', '-Wl,-z,now', '-Wl,-z,noexecstack', language : 'c')
endif

# enable warning as error for non debug build
if get_option('buildtype') != 'debug'
  app_c_args += ['-Werror']
endif
app_c_args += ['-Wall']
app_c_args += ['-Wunused-parameter']
app_c_args += ['-I' + join_paths(meson.current_source_dir(), '..', 'include')]
app_c_args += ['-I' + join_paths(meson.current_build_dir(), '..')]
app_c_args += ['-I' + join_paths(meson.project_build_root(), 'include')]

if is_windows
  app_c_args += ['-DWINDOWSENV']
  windows_include_dir = '..\..\lib\windows'
  app_c_args += ['-I' + windows_include_dir]
endif

# simd build option, enable sse4.2 default, todo: do we need AVX2/AVX512 for app ?
if cc.has_argument('-msse4.2')
  app_c_args += ['-msse4.2']
endif

if is_windows
  ws2_32_dep = cc.find_library('ws2_32', required: true)
else
  ws2_32_dep = [] # add this when the code uses hton/ntoh
endif

# default no asan dep
asan_dep = []
if get_option('enable_asan') == true
  message('Enable -fsanitize=address for app')
  app_c_args += ['-fsanitize=address']
  asan_dep = cc.find_library('asan', required : true)
endif

# Color convert tool for raw yuv file
executable('ConvApp', conv_sources,
  c_args : app_c_args,
  link_args: app_ld_args,
  # asan should be always the first dep
  dependencies: [asan_dep, mtl]
)

# Legacy lcore manager
executable('LcoreMgr', lcore_mgr_sources,
  c_args : app_c_args,
  link_args: app_ld_args,
  # asan should be always the first dep
  dependencies: [asan_dep, mtl]
)

# Performance benchmarks for color convert
executable('PerfRfc4175422be10ToP10Le', perf_rfc4175_422be10_to_p10le_sources,
  c_args : app_c_args,
  link_args: app_ld_args,
  # asan should be always the first dep
  dependencies: [asan_dep, mtl, libpthread, ws2_32_dep]
)

executable('PerfP10LeToRfc4175422be10', perf_p10le_to_rfc4175_422be10_sources,
  c_args : app_c_args,
  link_args: app_ld_args,
  # asan should be always the first dep
  dependencies: [asan_dep, mtl, libpthread, ws2_32_dep]
)

executable('PerfRfc4175422be10ToP16Le', perf_rfc4175_422be10_to_p16le_sources,
  c_args : app_c_args,
  link_args: app_ld_args,
  # asan should be always the first dep
  dependencies: [asan_dep, mtl, libpthread, ws2_32_dep]
)

executable('PerfP16LeToRfc4175422be10', perf_p16le_to_rfc4175_422be10_sources,
  c_args : app_c_args,
  link_args: app_ld_args,
  # asan should be always the first dep
  dependencies: [asan_dep, mtl, libpthread, ws2_32_dep]
)


executable('PerfRfc4175422be10ToLe', perf_rfc4175_422be10_to_le_sources,
  c_args : app_c_args,
  link_args: app_ld_args,
  # asan should be always the first dep
  dependencies: [asan_dep, mtl, libpthread, ws2_32_dep]
)

executable('PerfRfc4175422le10ToBe', perf_rfc4175_422le10_to_be_sources,
  c_args : app_c_args,
  link_args: app_ld_args,
  # asan should be always the first dep
  dependencies: [asan_dep, mtl, libpthread, ws2_32_dep]
)

executable('PerfRfc4175422be10ToLe8', perf_rfc4175_422be10_to_le8_sources,
  c_args : app_c_args,
  link_args: app_ld_args,
  # asan should be always the first dep
  dependencies: [asan_dep, mtl, libpthread, ws2_32_dep]
)

executable('PerfRfc4175422be10ToV210', perf_rfc4175_422be10_to_v210_sources,
  c_args : app_c_args,
  link_args: app_ld_args,
  # asan should be always the first dep
  dependencies: [asan_dep, mtl, libpthread, ws2_32_dep]
)

executable('PerfV210ToRfc4175422be10', perf_v210_to_rfc4175_422be10_sources,
  c_args : app_c_args,
  link_args: app_ld_args,
  # asan should be always the first dep
  dependencies: [asan_dep, mtl, libpthread, ws2_32_dep]
)

executable('PerfRfc4175422be10ToY210', perf_rfc4175_422be10_to_y210_sources,
  c_args : app_c_args,
  link_args: app_ld_args,
  # asan should be always the first dep
  dependencies: [asan_dep, mtl, libpthread, ws2_32_dep]
)

executable('PerfY210ToRfc4175422be10', perf_y210_to_rfc4175_422be10_sources,
  c_args : app_c_args,
  link_args: app_ld_args,
  # asan should be always the first dep
  dependencies: [asan_dep, mtl, libpthread, ws2_32_dep]
)

executable('PerfRfc4175422be12ToLe', perf_rfc4175_422be12_to_le_sources,
  c_args : app_c_args,
  link_args: app_ld_args,
  # asan should be always the first dep
  dependencies: [asan_dep, mtl, libpthread, ws2_32_dep]
)

executable('PerfRfc4175422be12ToP12Le', perf_rfc4175_422be12_to_p12le_sources,
  c_args : app_c_args,
  link_args: app_ld_args,
  # asan should be always the first dep
  dependencies: [asan_dep, mtl, libpthread, ws2_32_dep]
)

executable('PerfRfc4175422be10ToP8', perf_rfc4175_422be10_to_p8_sources,
  c_args : app_c_args,
  link_args: app_ld_args,
  # asan should be always the first dep
  dependencies: [asan_dep, mtl, libpthread, ws2_32_dep]
)

# session API. Windows has no eventfd and no nanosleep, so it gets only the first two
foreach name, sources : session_samples
  if is_windows and name not in ['TxVideoSessionSample', 'RxVideoSessionSample']
    continue
  endif
  executable(name, sources,
    c_args : app_c_args,
    link_args: app_ld_args,
    # asan should be always the first dep
    dependencies: [asan_dep, mtl]
  )
endforeach

# Dma sample app
executable('DmaSample', dma_sample_sources,
  c_args : app_c_args,
  link_args: app_ld_args,
  # asan should be always the first dep
  dependencies: [asan_dep, mtl, libopenssl, ws2_32_dep]
)

# Dma performance benchmark
executable('PerfDma', perf_dma_sources,
  c_args : app_c_args,
  link_args: app_ld_args,
  # asan should be always the first dep
  dependencies: [asan_dep, mtl, ws2_32_dep]
)

# v4l2 to IP sample app
if app_has_sdl2 and not is_windows
executable('V4l2toIPApp', v4l2_to_ip_sources,
  c_args : app_c_args,
  link_args: app_ld_args,
  # asan should be always the first dep
  dependencies: [asan_dep, mtl, libsdl2, libsdl2_ttf, libm, libpthread]
)
endif
