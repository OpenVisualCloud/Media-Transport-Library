/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * A plugin .so stays loaded while a dev it registered is still in use or registered.
 */

#include <dlfcn.h>
#include <gtest/gtest.h>
#include <st_pipeline_api.h>

#include <cerrno>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "pipeline/st_plugin_harness.h"

static bool so_loaded(ut_plugin_so so) {
  void* handle = dlopen(ut_plugin_so_path(so), RTLD_LAZY | RTLD_NOLOAD);
  if (handle) dlclose(handle);
  return handle != nullptr;
}

using create_hook = void (*)(mtl_handle mt);

/* Sets the hook the .so's create_fn calls, keeping the .so loaded while it is set. */
class CreateHook {
 public:
  CreateHook(ut_plugin_so so, create_hook hook) {
    handle = dlopen(ut_plugin_so_path(so), RTLD_LAZY);
    if (handle) slot = static_cast<create_hook*>(dlsym(handle, "ut_plugin_create_hook"));
    if (slot) *slot = hook;
  }
  ~CreateHook() {
    if (slot) *slot = nullptr;
    if (handle) dlclose(handle);
  }
  bool set() const {
    return slot != nullptr;
  }

 private:
  void* handle = nullptr;
  create_hook* slot = nullptr;
};

/* False if the register does not return in time, its thread is then left blocked. */
static bool register_in_time(mtl_handle mt, const char* path, int* ret) {
  auto done = std::make_shared<std::promise<int>>();
  std::future<int> result = done->get_future();
  std::thread([=] { done->set_value(st_plugin_register(mt, path)); }).detach();
  if (result.wait_for(std::chrono::seconds(5)) != std::future_status::ready) return false;
  *ret = result.get();
  return true;
}

static int hook_ret;

static void register_inner(mtl_handle mt) {
  hook_ret = st_plugin_register(mt, ut_plugin_so_path(UT_SO_INNER));
}

static void unregister_self(mtl_handle mt) {
  hook_ret = st_plugin_unregister(mt, ut_plugin_so_path(UT_SO_HOOK));
}

static std::mutex meet_lock;
static std::condition_variable meet_cv;
static int meet_arrived;
static int meet_met;

/* Waits until two create_fn are in it at once. */
static void meet(mtl_handle mt) {
  (void)mt;
  std::unique_lock<std::mutex> lk(meet_lock);
  meet_arrived++;
  meet_cv.notify_all();
  if (meet_cv.wait_for(lk, std::chrono::seconds(5), [] { return meet_arrived >= 2; }))
    meet_met++;
}

class StPluginUnregister : public ::testing::Test {
 protected:
  void SetUp() override {
    mt = static_cast<mtl_handle>(ut_plugin_mgr_init());
  }

  mtl_handle mt;
};

TEST_F(StPluginUnregister, BusyDeviceKeepsThePluginLoaded) {
  const char* path = ut_plugin_so_path(UT_SO_PLAIN);
  ASSERT_EQ(st_plugin_register(mt, path), 0);
  void* session = ut_plugin_mgr_get_encoder();
  ASSERT_NE(session, nullptr);

  ASSERT_EQ(st_plugin_unregister(mt, path), -EBUSY);
  EXPECT_EQ(st_get_plugins_nb(mt), 1);
  EXPECT_EQ(ut_plugin_mgr_encoders(), 1);
  EXPECT_TRUE(so_loaded(UT_SO_PLAIN));

  ut_plugin_mgr_put_encoder(session);
  EXPECT_EQ(st_plugin_unregister(mt, path), 0);
  EXPECT_EQ(ut_plugin_mgr_encoders(), 0);
  EXPECT_FALSE(so_loaded(UT_SO_PLAIN));
}

TEST_F(StPluginUnregister, UnregisterDropsThePluginCount) {
  const char* path = ut_plugin_so_path(UT_SO_PLAIN);
  ASSERT_EQ(st_plugin_register(mt, path), 0);
  ASSERT_EQ(st_get_plugins_nb(mt), 1);

  EXPECT_EQ(st_plugin_unregister(mt, path), 0);
  EXPECT_EQ(st_get_plugins_nb(mt), 0);
}

TEST_F(StPluginUnregister, LongPathUnregisters) {
  /* extra slashes keep the path valid; 200 is past the old 128 byte limit */
  std::string path = std::string(200, '/') + ut_plugin_so_path(UT_SO_PLAIN);
  ASSERT_EQ(st_plugin_register(mt, path.c_str()), 0);
  EXPECT_LT(st_plugin_register(mt, path.c_str()), 0);
  EXPECT_EQ(st_get_plugins_nb(mt), 1);

  EXPECT_EQ(st_plugin_unregister(mt, path.c_str()), 0);
  EXPECT_EQ(st_get_plugins_nb(mt), 0);
  EXPECT_FALSE(so_loaded(UT_SO_PLAIN));
}

TEST_F(StPluginUnregister, PathTooLongIsRejected) {
  std::string path = std::string(PATH_MAX, '/') + ut_plugin_so_path(UT_SO_PLAIN);
  EXPECT_EQ(st_plugin_register(mt, path.c_str()), -EINVAL);
  EXPECT_EQ(st_get_plugins_nb(mt), 0);
}

TEST_F(StPluginUnregister, NoFreeSlotRegistersNoDevice) {
  ut_plugin_mgr_fill_slots(true);
  EXPECT_LT(st_plugin_register(mt, ut_plugin_so_path(UT_SO_PLAIN)), 0);
  EXPECT_EQ(ut_plugin_mgr_encoders(), 0);
  ut_plugin_mgr_fill_slots(false);
}

TEST_F(StPluginUnregister, UinitUnloadsAnIdlePlugin) {
  ASSERT_EQ(st_plugin_register(mt, ut_plugin_so_path(UT_SO_PLAIN)), 0);

  EXPECT_EQ(ut_plugin_mgr_uinit(), 0);
  EXPECT_EQ(ut_plugin_mgr_encoders(), 0);
  EXPECT_FALSE(so_loaded(UT_SO_PLAIN));
}

TEST_F(StPluginUnregister, DeviceLeftByThePluginKeepsItLoaded) {
  const char* path = ut_plugin_so_path(UT_SO_KEEP_DEV);
  ASSERT_EQ(st_plugin_register(mt, path), 0);

  ASSERT_LT(st_plugin_unregister(mt, path), 0);
  EXPECT_EQ(st_get_plugins_nb(mt), 0);
  EXPECT_TRUE(so_loaded(UT_SO_KEEP_DEV));
  EXPECT_EQ(ut_plugin_mgr_get_encoder(), nullptr);
}

TEST_F(StPluginUnregister, DeviceLeftByAFailedCreateIsNotGranted) {
  EXPECT_LT(st_plugin_register(mt, ut_plugin_so_path(UT_SO_FAIL_CREATE)), 0);
  EXPECT_EQ(st_get_plugins_nb(mt), 0);
  EXPECT_TRUE(so_loaded(UT_SO_FAIL_CREATE));
  EXPECT_EQ(ut_plugin_mgr_get_encoder(), nullptr);
}

TEST_F(StPluginUnregister, UinitKeepsABusyPluginAndItsDevice) {
  ASSERT_EQ(st_plugin_register(mt, ut_plugin_so_path(UT_SO_BUSY)), 0);
  void* session = ut_plugin_mgr_get_encoder();
  ASSERT_NE(session, nullptr);

  EXPECT_EQ(ut_plugin_mgr_uinit(), -EBUSY);
  EXPECT_EQ(ut_plugin_mgr_encoders(), 1);
  EXPECT_TRUE(so_loaded(UT_SO_BUSY));
}

TEST_F(StPluginUnregister, UinitKeepsADeviceInUseLeftByAFailedCreate) {
  EXPECT_LT(st_plugin_register(mt, ut_plugin_so_path(UT_SO_FAIL_CREATE_BUSY)), 0);
  ut_plugin_mgr_hold_encoder();

  EXPECT_EQ(ut_plugin_mgr_uinit(), -EBUSY);
  EXPECT_EQ(ut_plugin_mgr_encoders(), 1);
  EXPECT_TRUE(so_loaded(UT_SO_FAIL_CREATE_BUSY));
}

TEST_F(StPluginUnregister, CreateMayRegisterAnotherPlugin) {
  const char* path = ut_plugin_so_path(UT_SO_HOOK);
  const char* inner = ut_plugin_so_path(UT_SO_INNER);
  int ret = -1;
  hook_ret = -1;
  {
    CreateHook hook(UT_SO_HOOK, register_inner);
    ASSERT_TRUE(hook.set());
    ASSERT_TRUE(register_in_time(mt, path, &ret));
  }
  ASSERT_EQ(ret, 0);
  ASSERT_EQ(hook_ret, 0);
  EXPECT_EQ(st_get_plugins_nb(mt), 2);
  EXPECT_EQ(ut_plugin_mgr_encoders(), 2);

  ASSERT_EQ(st_plugin_unregister(mt, inner), 0);
  void* session = ut_plugin_mgr_get_encoder();
  ASSERT_NE(session, nullptr);
  EXPECT_EQ(st_plugin_unregister(mt, path), -EBUSY);

  ut_plugin_mgr_put_encoder(session);
  EXPECT_EQ(st_plugin_unregister(mt, path), 0);
  EXPECT_EQ(st_get_plugins_nb(mt), 0);
  EXPECT_FALSE(so_loaded(UT_SO_HOOK));
  EXPECT_FALSE(so_loaded(UT_SO_INNER));
}

TEST_F(StPluginUnregister, UnregisterWhileLoadingIsBusy) {
  const char* path = ut_plugin_so_path(UT_SO_HOOK);
  int ret = -1;
  hook_ret = 0;
  {
    CreateHook hook(UT_SO_HOOK, unregister_self);
    ASSERT_TRUE(hook.set());
    ASSERT_TRUE(register_in_time(mt, path, &ret));
  }
  ASSERT_EQ(ret, 0);
  EXPECT_EQ(hook_ret, -EBUSY);
  EXPECT_EQ(st_get_plugins_nb(mt), 1);

  EXPECT_EQ(st_plugin_unregister(mt, path), 0);
  EXPECT_FALSE(so_loaded(UT_SO_HOOK));
}

TEST_F(StPluginUnregister, ConcurrentRegistersOwnTheirDevices) {
  const char* path = ut_plugin_so_path(UT_SO_HOOK);
  const char* path2 = ut_plugin_so_path(UT_SO_HOOK2);
  int ret = -1, ret2 = -1;
  meet_arrived = 0;
  meet_met = 0;
  {
    CreateHook hook(UT_SO_HOOK, meet);
    CreateHook hook2(UT_SO_HOOK2, meet);
    ASSERT_TRUE(hook.set());
    ASSERT_TRUE(hook2.set());
    std::thread t([&] { ret = st_plugin_register(mt, path); });
    std::thread t2([&] { ret2 = st_plugin_register(mt, path2); });
    t.join();
    t2.join();
  }
  ASSERT_EQ(ret, 0);
  ASSERT_EQ(ret2, 0);
  EXPECT_EQ(meet_met, 2);
  EXPECT_EQ(st_get_plugins_nb(mt), 2);

  EXPECT_EQ(st_plugin_unregister(mt, path), 0);
  EXPECT_EQ(st_plugin_unregister(mt, path2), 0);
  EXPECT_EQ(ut_plugin_mgr_encoders(), 0);
  EXPECT_FALSE(so_loaded(UT_SO_HOOK));
  EXPECT_FALSE(so_loaded(UT_SO_HOOK2));
}
