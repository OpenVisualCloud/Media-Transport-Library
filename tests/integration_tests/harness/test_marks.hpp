/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#pragma once

#include <gtest/gtest.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace mtl_test {

/*
 * Declarative test metadata attached to every KahawaiTest case via MTL_MARK().
 *
 * A TestEventListener automatically records these fields through GTest's
 * RecordProperty() on every run so JUnit XML, results.jsonl, HTML reports, and
 * `--list_marks` all share one source of truth next to the test definition.
 */
struct TestMark {
  const char* suite;
  const char* name;
  const char* api;
  const char* feature;
  const char* checks;
  const char* summary;
};

inline std::vector<TestMark>& test_mark_registry() {
  static std::vector<TestMark> reg;
  return reg;
}

inline std::unordered_map<std::string, const TestMark*>& test_mark_index() {
  static std::unordered_map<std::string, const TestMark*> idx;
  return idx;
}

struct TestMarkRegistrar {
  TestMarkRegistrar(const char* suite, const char* name, const char* api,
                    const char* feature, const char* checks, const char* summary) {
    auto& reg = test_mark_registry();
    reg.push_back({suite, name, api, feature, checks, summary});
  }
};

inline std::unordered_map<std::string, const char*>& test_needs_index() {
  static std::unordered_map<std::string, const char*> idx;
  return idx;
}

struct TestNeedsRegistrar {
  TestNeedsRegistrar(const char* suite, const char* name, const char* needs) {
    test_needs_index()[std::string(suite) + "." + name] = needs;
  }
};

inline const char* find_test_needs(const char* suite, const char* name) {
  auto& idx = test_needs_index();
  auto it = idx.find(std::string(suite) + "." + name);
  return (it != idx.end()) ? it->second : "";
}

inline const TestMark* find_test_mark(const char* suite, const char* name) {
  auto& idx = test_mark_index();
  if (idx.empty()) {
    for (const auto& m : test_mark_registry()) {
      std::string key = std::string(m.suite) + "." + m.name;
      idx[key] = &m;
    }
  }
  auto it = idx.find(std::string(suite) + "." + name);
  return (it != idx.end()) ? it->second : nullptr;
}

inline void dump_test_marks() {
  for (const auto& m : test_mark_registry()) {
    printf("%s.%s\t%s\t%s\t%s\t%s\t%s\n", m.suite, m.name, m.api, m.feature, m.checks,
           m.summary, find_test_needs(m.suite, m.name));
  }
}

class TestMarkListener : public ::testing::EmptyTestEventListener {
 public:
  void OnTestStart(const ::testing::TestInfo& info) override {
    const TestMark* m = find_test_mark(info.test_suite_name(), info.name());
    if (!m) return;
    ::testing::Test::RecordProperty("mtl_api", m->api);
    ::testing::Test::RecordProperty("mtl_feature", m->feature);
    ::testing::Test::RecordProperty("mtl_checks", m->checks);
    ::testing::Test::RecordProperty("mtl_summary", m->summary);
    ::testing::Test::RecordProperty("mtl_needs",
                                    find_test_needs(info.test_suite_name(), info.name()));
  }
};

}  // namespace mtl_test

#define MTL_MARK_CONCAT_IMPL(a, b) a##b
#define MTL_MARK_CONCAT(a, b) MTL_MARK_CONCAT_IMPL(a, b)

#define MTL_MARK(suite, name, api, feature, checks, summary)            \
  static const ::mtl_test::TestMarkRegistrar MTL_MARK_CONCAT(           \
      kMtlTestMark_, MTL_MARK_CONCAT(suite, MTL_MARK_CONCAT(_, name)))( \
      #suite, #name, (api), (feature), (checks), (summary))

/* The host capabilities (runner/caps.py tokens, comma-separated) a case needs and
 * cannot check at run time; the runner does not run the case on a host without them. */
#define MTL_NEEDS(suite, name, needs)                                                  \
  static const ::mtl_test::TestNeedsRegistrar MTL_MARK_CONCAT(                         \
      kMtlTestNeeds_, MTL_MARK_CONCAT(suite, MTL_MARK_CONCAT(_, name)))(#suite, #name, \
                                                                        (needs))
