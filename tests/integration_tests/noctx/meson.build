# SPDX-License-Identifier: BSD-3-Clause
# Copyright 2025 Intel Corporation

noctx_sources = files(
    'core/session.cpp',
    'core/handler_base.cpp',
    'core/test_fixture.cpp',
    'handlers/st20p_handler.cpp',
    'handlers/st30p_handler.cpp',
    'handlers/st40p_handler.cpp',
    'strategies/st20p_strategies.cpp',
    'strategies/st30p_strategies.cpp',
    'strategies/st40p_strategies.cpp',
    'testcases/st30p_redundant_tests.cpp',
    'testcases/st30p_user_pacing_tests.cpp',
    'testcases/st20p_redundant_tests.cpp',
    'testcases/st20p_user_pacing_tests.cpp',
    'testcases/st20p_interlaced_pacing_tests.cpp',
    'testcases/st20p_stability_tests.cpp',
    'testcases/st20p_tsc_pacing_tests.cpp',
    'testcases/st20p_mono_pool_tests.cpp',
    'testcases/st20p_ptp_epoch_recovery_tests.cpp',
    'testcases/st20_tasklet_sleep_tests.cpp',
    'testcases/st40i_tests.cpp',
    'testcases/st40p_auto_detect_tests.cpp',
    'testcases/st40p_user_pacing_tests.cpp',
    'testcases/queues.cpp',
    'testcases/init_modes_tests.cpp',
    'testcases/st20p_vrx_margin_tests.cpp',
)

subdir('testcases/ipmx')
noctx_sources += noctx_ipmx_sources
