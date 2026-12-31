# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2022 Intel Corporation

sources = files('tests.cpp', 'test_runtime.cpp', 'st_test.cpp', 'st22_test.cpp', 'st30_test.cpp',
                'st40_test.cpp', 'dma_test.cpp', 'cvt_test.cpp', 'st22p_test.cpp',
                'st20p_test.cpp', 'sch_test.cpp', 'st30p_test.cpp',
                'st40p_test.cpp', 'tx_timestamp_sync_test.cpp')

if get_option('buildtype') != 'release'
  add_global_arguments('-DMTL_SIMULATE_PACKET_DROPS=1', language : 'c')
  add_global_arguments('-DMTL_SIMULATE_PACKET_DROPS=1', language : 'cpp')
endif

subdir('st20')
sources += st20_sources

subdir('noctx')
sources += noctx_sources

subdir('session_api')
sources += session_api_sources
test_inc = include_directories('.', 'noctx', 'st20')