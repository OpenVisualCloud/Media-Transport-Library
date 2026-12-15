/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#pragma once

#include <string>
#include <vector>

#include "tests.hpp"

namespace mtl_test {

/* --nic: each PCI port must be a function of the card. */
int check_card_ports(const struct st_tests_context* ctx);

/* --nic or --pr: make the gtest filter the cases that run. */
int select_cases(struct st_tests_context* ctx);

/* --list_plan: each case, its setup, what this run does with it, and its marks. */
void print_plan(const struct st_tests_context* ctx);

/* Unified entry point for executing shared and/or own-context (NoCtxTest) suites. */
int run_unified_tests(struct st_tests_context* ctx,
                      const std::vector<std::string>& orig_argv);

}  // namespace mtl_test
