/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The log lines of stXXp_tx_create() begin with its name. The acceptance suite looks for
 * them.
 */

#include <gtest/gtest.h>
#include <st30_pipeline_api.h>
#include <st40_pipeline_api.h>
#include <st_pipeline_api.h>

#include <cstdarg>
#include <string>
#include <vector>

#include "experimental/mtl_session_harness.h"

namespace {

std::vector<std::string> g_lines;

void KeepLine(enum mtl_log_level level, const char* format, ...) {
  char line[256];
  va_list args;

  (void)level;
  va_start(args, format);
  (void)vsnprintf(line, sizeof(line), format, args);
  va_end(args);
  g_lines.push_back(line);
}

template <typename Ops, typename Create>
void ExpectName(const char* name, Create create) {
  SCOPED_TRACE(name);
  Ops ops = {};
  g_lines.clear();
  mtl_set_log_printer(KeepLine);
  EXPECT_EQ(create(nullptr, &ops), nullptr);
  EXPECT_EQ(create(ut_session_not_mt(), &ops), nullptr);
  mtl_set_log_printer(nullptr);
  int found = 0;
  for (const std::string& line : g_lines) {
    EXPECT_EQ(line.find("_create_media"), std::string::npos) << line;
    if (line.find(std::string(name) + "(") != std::string::npos ||
        line.find(std::string(name) + ",") != std::string::npos)
      found++;
  }
  EXPECT_EQ(found, 3) << "NULL, start and the wrong type";
}

TEST(TxCreateLogTest, HasTheNameThatProgramsCall) {
  ExpectName<st20p_tx_ops>("st20p_tx_create", st20p_tx_create);
  ExpectName<st22p_tx_ops>("st22p_tx_create", st22p_tx_create);
  ExpectName<st30p_tx_ops>("st30p_tx_create", st30p_tx_create);
  ExpectName<st40p_tx_ops>("st40p_tx_create", st40p_tx_create);
}

}  // namespace
