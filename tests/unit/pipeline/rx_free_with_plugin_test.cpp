/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * st20p_rx_free() and st22p_rx_free() give the converter or decoder plugin back before
 * they free the transport, as its threads read the frames of the transport. The tasklet
 * delivers frames until the transport is freed: none of them may reach the plugin.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='*RxFreeWithPlugin*'
 */

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <thread>

#include "pipeline/st20p_harness.h"
#include "pipeline/st22p_harness.h"

namespace {

struct Pipeline {
  const char* name;
  int (*init)();
  void* (*create)(const ut_rx_free_hooks* hooks);
  int (*frame_ready)(void* handle);
  int (*free)(void* handle);
};

const Pipeline kPipelines[] = {
    {"St20p", ut20p_init,
     [](const ut_rx_free_hooks* h) -> void* { return ut20p_plugin_session(h); },
     [](void* p) { return ut20p_session_frame_ready(static_cast<st20p_rx_handle>(p)); },
     [](void* p) { return st20p_rx_free(static_cast<st20p_rx_handle>(p)); }},
    {"St22p", ut22p_init,
     [](const ut_rx_free_hooks* h) -> void* { return ut22p_plugin_session(h); },
     [](void* p) { return ut22p_session_frame_ready(static_cast<st22p_rx_handle>(p)); },
     [](void* p) { return st22p_rx_free(static_cast<st22p_rx_handle>(p)); }},
};

class RxFreeWithPluginTest : public ::testing::TestWithParam<Pipeline> {
 protected:
  void SetUp() override {
    ASSERT_EQ(0, GetParam().init());
    const ut_rx_free_hooks hooks = {[](void* arg) {
                                      auto* t = static_cast<RxFreeWithPluginTest*>(arg);
                                      t->notifies_++;
                                      if (t->on_notify_) t->on_notify_();
                                    },
                                    [](void* arg) {
                                      auto* t = static_cast<RxFreeWithPluginTest*>(arg);
                                      t->plugin_freed_ = true;
                                      if (t->on_plugin_free_) t->on_plugin_free_();
                                    },
                                    [](void* arg) {
                                      auto* t = static_cast<RxFreeWithPluginTest*>(arg);
                                      if (t->on_transport_free_) t->on_transport_free_();
                                    },
                                    this};
    handle_ = GetParam().create(&hooks);
    ASSERT_NE(nullptr, handle_);
  }
  void Deliver() {
    GetParam().frame_ready(handle_);
  }

  void* handle_ = nullptr;
  std::atomic<int> notifies_{0};
  std::atomic<bool> plugin_freed_{false};
  std::function<void()> on_notify_, on_plugin_free_, on_transport_free_;
};

TEST_P(RxFreeWithPluginTest, AFrameWhileThePluginIsFreedDoesNotReachIt) {
  on_plugin_free_ = [this] { Deliver(); };
  Deliver();
  EXPECT_EQ(1, notifies_);

  EXPECT_EQ(0, GetParam().free(handle_));
  EXPECT_EQ(1, notifies_);
}

TEST_P(RxFreeWithPluginTest, AFrameBeforeTheTransportIsFreedDoesNotReachIt) {
  on_transport_free_ = [this] { Deliver(); };

  EXPECT_EQ(0, GetParam().free(handle_));
  EXPECT_EQ(0, notifies_);
}

TEST_P(RxFreeWithPluginTest, TheFreeWaitsForAFrameOnItsWayToThePlugin) {
  bool freed_too_early = false;
  on_notify_ = [&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    freed_too_early = plugin_freed_;
  };
  std::thread tasklet([this] { Deliver(); });
  while (!notifies_) std::this_thread::yield();

  EXPECT_EQ(0, GetParam().free(handle_));
  tasklet.join();
  EXPECT_FALSE(freed_too_early);
}

INSTANTIATE_TEST_SUITE_P(Pipelines, RxFreeWithPluginTest, ::testing::ValuesIn(kPipelines),
                         [](const auto& info) { return info.param.name; });

}  // namespace
