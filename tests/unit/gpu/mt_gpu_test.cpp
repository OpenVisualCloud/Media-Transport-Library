/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * GPU memory for the frames (mtl_gpu_api.h) and the kernel that moves the first pixels of
 * each packet to a frame (mt_gpu.h), on a fake Level Zero.
 */

#include <gtest/gtest.h>

#include <cerrno>
#include <cstring>
#include <vector>

#include "gpu/mt_gpu_harness.h"

namespace {

constexpr size_t kPage = 4096;

class GpuTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ut_ze_reset();
  }
  void TearDown() override {
    EXPECT_EQ(ut_ze_live(), 0) << "a Level Zero object leaks";
    ut_ze_reset();
  }
};

TEST_F(GpuTest, ListTakesEachDriver) {
  EXPECT_EQ(ut_gpu_list(), 0);
}

TEST_F(GpuTest, ListSkipsADriverWithoutDevices) {
  ut_ze_set_devices(0);
  EXPECT_EQ(ut_gpu_list(), 0);
}

TEST_F(GpuTest, ListFailsWithoutADriver) {
  ut_ze_set_drivers(0);
  EXPECT_EQ(ut_gpu_list(), -ENODEV);
  ut_ze_reset();
  ut_ze_fail("zeInit", 1);
  EXPECT_EQ(ut_gpu_list(), -ENODEV);
}

TEST_F(GpuTest, ListFailsWhenTheDriversCannotBeRead) {
  ut_ze_fail("zeDriverGet", 2);
  EXPECT_EQ(ut_gpu_list(), -EIO);
}

TEST_F(GpuTest, InitOpensTheDeviceOfTheIndexes) {
  struct mtl_gpu* gpu = ut_gpu_init(1, 0);
  ASSERT_NE(gpu, nullptr);
  EXPECT_EQ(ut_gpu_ze_driver(gpu), ut_ze_driver(1));
  EXPECT_EQ(ut_gpu_ze_device(gpu), ut_ze_device(1, 0));
  EXPECT_NE(ut_gpu_ze_context(gpu), nullptr);
  EXPECT_EQ(ut_gpu_uninit(gpu), 0);
}

TEST_F(GpuTest, InitFailsForAnIndexOutOfRange) {
  EXPECT_EQ(ut_gpu_init(UT_ZE_DRIVERS, 0), nullptr);
  EXPECT_EQ(ut_gpu_init(0, UT_ZE_DEVICES), nullptr);
}

TEST_F(GpuTest, InitFailsWithoutADevice) {
  ut_ze_set_devices(0);
  EXPECT_EQ(ut_gpu_init(0, 0), nullptr);
  ut_ze_set_drivers(0);
  EXPECT_EQ(ut_gpu_init(0, 0), nullptr);
}

TEST_F(GpuTest, InitFailsWhenACallFails) {
  ut_ze_fail("zeDeviceGet", 2);
  EXPECT_EQ(ut_gpu_init(0, 0), nullptr);
  ut_ze_fail("zeContextCreate", 1);
  EXPECT_EQ(ut_gpu_init(0, 0), nullptr);
}

TEST_F(GpuTest, NoHandleIsAnError) {
  int v = 0;
  EXPECT_EQ(ut_gpu_uninit(nullptr), -EINVAL);
  EXPECT_EQ(ut_gpu_ze_driver(nullptr), nullptr);
  EXPECT_EQ(ut_gpu_ze_device(nullptr), nullptr);
  EXPECT_EQ(ut_gpu_ze_context(nullptr), nullptr);
  EXPECT_EQ(ut_gpu_malloc_shared(nullptr, kPage), nullptr);
  EXPECT_EQ(ut_gpu_malloc_device(nullptr, kPage), nullptr);
  EXPECT_EQ(ut_gpu_device_ptr(nullptr, &v), nullptr);
  ut_gpu_free(nullptr, &v);
}

TEST_F(GpuTest, BuildWithoutLevelZeroFailsEachCall) {
  EXPECT_TRUE(ut_nogpu_each_call_fails());
}

class GpuMemoryTest : public GpuTest {
 protected:
  void SetUp() override {
    GpuTest::SetUp();
    gpu_ = ut_gpu_init(0, 0);
    ASSERT_NE(gpu_, nullptr);
  }
  void TearDown() override {
    EXPECT_EQ(ut_gpu_uninit(gpu_), 0);
    GpuTest::TearDown();
  }
  struct mtl_gpu* gpu_ = nullptr;
};

TEST_F(GpuMemoryTest, SharedMemoryHasOneAddress) {
  auto addr = (uint8_t*)ut_gpu_malloc_shared(gpu_, kPage);
  ASSERT_NE(addr, nullptr);
  EXPECT_EQ(ut_gpu_device_ptr(gpu_, addr), addr);
  ut_gpu_free(gpu_, addr);
}

TEST_F(GpuMemoryTest, DeviceMemoryIsMappedAtAHugepage) {
  auto addr = (uint8_t*)ut_gpu_malloc_device(gpu_, kPage + 1);
  ASSERT_NE(addr, nullptr);
  EXPECT_EQ((uintptr_t)addr % (2ul * 1024 * 1024), 0u);
  auto dev = (uint8_t*)ut_gpu_device_ptr(gpu_, addr);
  ASSERT_NE(dev, nullptr);
  EXPECT_NE(dev, addr);
  /* the size is rounded up to whole pages, and both addresses give the same bytes */
  addr[2 * kPage - 1] = 0x5a;
  EXPECT_EQ(dev[2 * kPage - 1], 0x5a);
  ut_gpu_free(gpu_, addr);
}

TEST_F(GpuMemoryTest, DevicePtrTakesEachAddressOfABufferOnly) {
  auto a = (uint8_t*)ut_gpu_malloc_device(gpu_, kPage);
  auto b = (uint8_t*)ut_gpu_malloc_device(gpu_, kPage);
  ASSERT_NE(a, nullptr);
  ASSERT_NE(b, nullptr);
  auto dev_a = (uint8_t*)ut_gpu_device_ptr(gpu_, a);
  auto dev_b = (uint8_t*)ut_gpu_device_ptr(gpu_, b);
  EXPECT_EQ(ut_gpu_device_ptr(gpu_, a + kPage - 1), dev_a + kPage - 1);
  EXPECT_EQ(ut_gpu_device_ptr(gpu_, b + 100), dev_b + 100);
  EXPECT_EQ(ut_gpu_device_ptr(gpu_, a + kPage), nullptr);
  EXPECT_EQ(ut_gpu_device_ptr(gpu_, a - 1), nullptr);
  ut_gpu_free(gpu_, a);
  EXPECT_EQ(ut_gpu_device_ptr(gpu_, a), nullptr);
  ut_gpu_free(gpu_, b);
}

TEST_F(GpuMemoryTest, UninitFailsWithABufferInUse) {
  void* addr = ut_gpu_malloc_shared(gpu_, kPage);
  ASSERT_NE(addr, nullptr);
  EXPECT_EQ(ut_gpu_uninit(gpu_), -EBUSY);
  ut_gpu_free(gpu_, addr);
}

TEST_F(GpuMemoryTest, FreeKeepsTheBuffersForAnUnknownAddress) {
  int v = 0;
  void* addr = ut_gpu_malloc_shared(gpu_, kPage);
  ut_gpu_free(gpu_, &v);
  ut_gpu_free(gpu_, nullptr);
  EXPECT_EQ(ut_gpu_device_ptr(gpu_, addr), addr);
  ut_gpu_free(gpu_, addr);
}

TEST_F(GpuMemoryTest, FailedAllocationLeavesNothing) {
  ut_ze_fail("zeMemAllocShared", 1);
  EXPECT_EQ(ut_gpu_malloc_shared(gpu_, kPage), nullptr);
  ut_ze_fail("zeMemAllocDevice", 1);
  EXPECT_EQ(ut_gpu_malloc_device(gpu_, kPage), nullptr);
  ut_ze_fail("zeMemGetAllocProperties", 1);
  EXPECT_EQ(ut_gpu_malloc_device(gpu_, kPage), nullptr);
  ut_ze_bad_dma_buf();
  EXPECT_EQ(ut_gpu_malloc_device(gpu_, kPage), nullptr);
}

/* 2 frames of 70 packets, more than one group of 64 work-items. A packet has 100 bytes of
 * pixels: the first 60 in its header mbuf, the NIC writes the other 40 to the frame. */
class GpuScatterTest : public GpuMemoryTest {
 protected:
  static constexpr uint32_t kFrames = 2;
  static constexpr uint32_t kPkts = 70;
  static constexpr uint32_t kPktLen = 100;
  static constexpr uint32_t kHead = 60;
  static constexpr size_t kFrameSize = (size_t)kPkts * kPktLen;
  static constexpr size_t kStride = 2 * kPage;

  void SetUp() override {
    GpuMemoryTest::SetUp();
    frames_ = (uint8_t*)ut_gpu_malloc_device(gpu_, kFrames * kStride);
    ASSERT_NE(frames_, nullptr);
    for (uint32_t k = 0; k < kPkts; k++) offs_.push_back(k * kPktLen + kHead);
  }
  void TearDown() override {
    ut_gpu_scatter_free(sc_);
    ut_gpu_free(gpu_, frames_);
    GpuMemoryTest::TearDown();
  }

  struct mt_gpu_scatter* Make() {
    return ut_gpu_scatter_create(gpu_, frames_, kStride, kFrameSize, kFrames, kPkts,
                                 offs_.data());
  }
  static uint8_t Pixel(uint32_t frame, size_t off) {
    return (uint8_t)(off * 7 + (size_t)frame * 31 + 1);
  }
  /* the NIC and the RX tasklet put packet k in its places */
  void Receive(uint32_t frame, uint32_t k, bool nic = true) {
    uint8_t pkt[kPktLen];
    for (uint32_t i = 0; i < kPktLen; i++) pkt[i] = Pixel(frame, k * kPktLen + i);
    if (nic) memcpy(frames_ + frame * kStride + offs_[k], pkt + kHead, kPktLen - kHead);
    ut_gpu_scatter_put(sc_, frame, k, pkt, kHead, kHead);
  }
  size_t WrongBytes(uint32_t frame) {
    size_t wrong = 0;
    for (size_t i = 0; i < kFrameSize; i++)
      wrong += frames_[frame * kStride + i] != Pixel(frame, i);
    return wrong;
  }

  uint8_t* frames_ = nullptr;
  std::vector<uint32_t> offs_;
  struct mt_gpu_scatter* sc_ = nullptr;
};

TEST_F(GpuScatterTest, RunMakesTheFrameComplete) {
  sc_ = Make();
  ASSERT_NE(sc_, nullptr);
  for (uint32_t f = 0; f < kFrames; f++) {
    for (uint32_t k = 0; k < kPkts; k++) Receive(f, k);
    EXPECT_EQ(ut_gpu_scatter_run(sc_, f), 0);
    EXPECT_EQ(WrongBytes(f), 0u) << "frame " << f;
  }
  EXPECT_EQ(WrongBytes(0), 0u) << "frame 1 wrote into frame 0";
}

TEST_F(GpuScatterTest, RunFailsWhenTheNicWroteSomewhereElse) {
  sc_ = Make();
  ASSERT_NE(sc_, nullptr);
  for (uint32_t k = 0; k < kPkts; k++) Receive(0, k, false);
  EXPECT_EQ(ut_gpu_scatter_run(sc_, 0), -EFAULT);
  EXPECT_EQ(ut_gpu_scatter_run(sc_, 0), -EFAULT);
}

TEST_F(GpuScatterTest, LostLastPacketIsNoMovedFrame) {
  sc_ = Make();
  ASSERT_NE(sc_, nullptr);
  for (uint32_t k = 0; k < kPkts - 1; k++) Receive(0, k);
  EXPECT_EQ(ut_gpu_scatter_run(sc_, 0), 0);
}

TEST_F(GpuScatterTest, ReleaseArmsTheCheckAgain) {
  sc_ = Make();
  ASSERT_NE(sc_, nullptr);
  for (uint32_t k = 0; k < kPkts; k++) Receive(0, k);
  ASSERT_EQ(ut_gpu_scatter_run(sc_, 0), 0);
  ut_gpu_scatter_release(sc_, 0);
  EXPECT_EQ(ut_gpu_scatter_run(sc_, 0), 0) << "the last packet did not come yet";
  for (uint32_t k = 0; k < kPkts; k++) Receive(0, k, false);
  EXPECT_EQ(ut_gpu_scatter_run(sc_, 0), -EFAULT);
}

TEST_F(GpuScatterTest, MarkStaysInTheFrameWithAShortLastPacket) {
  /* the NIC writes only 4 bytes of the last packet: no place for the 8 byte mark */
  size_t size = kFrameSize - (kPktLen - kHead) + 4;
  memset(frames_, 0, kStride);
  sc_ = ut_gpu_scatter_create(gpu_, frames_, kStride, size, kFrames, kPkts, offs_.data());
  ASSERT_NE(sc_, nullptr);
  for (size_t i = size; i < kStride; i++) ASSERT_EQ(frames_[i], 0) << "byte " << i;
  for (uint32_t k = 0; k < kPkts - 1; k++) Receive(0, k, false);
  EXPECT_EQ(ut_gpu_scatter_run(sc_, 0), -EFAULT) << "the packet before it holds the mark";
}

TEST_F(GpuScatterTest, RunFailsForFramesOfNoBuffer) {
  std::vector<uint8_t> host(kFrames * kStride);
  sc_ = ut_gpu_scatter_create(gpu_, host.data(), kStride, kFrameSize, kFrames, kPkts,
                              offs_.data());
  ASSERT_NE(sc_, nullptr);
  EXPECT_EQ(ut_gpu_scatter_run(sc_, 0), -EINVAL);
}

TEST_F(GpuScatterTest, RunFailsWhenACallFails) {
  sc_ = Make();
  ASSERT_NE(sc_, nullptr);
  for (int nth = 1; nth <= 3; nth++) {
    ut_ze_fail("zeKernelSetArgumentValue", nth);
    EXPECT_EQ(ut_gpu_scatter_run(sc_, 0), -EIO) << "argument " << nth - 1;
  }
  ut_ze_fail("zeCommandListAppendLaunchKernel", 1);
  EXPECT_EQ(ut_gpu_scatter_run(sc_, 0), -EIO);
  EXPECT_EQ(ut_gpu_scatter_run(sc_, 0), 0);
}

TEST_F(GpuScatterTest, FailedCreateLeavesNothing) {
  int live = ut_ze_live();
  struct {
    const char* fn;
    int nth;
  } calls[] = {{"zeMemAllocHost", 1},       {"zeMemAllocHost", 2},
               {"zeModuleCreate", 1},       {"zeKernelCreate", 1},
               {"zeKernelSetGroupSize", 1}, {"zeCommandListCreateImmediate", 1}};
  for (auto& c : calls) {
    ut_ze_fail(c.fn, c.nth);
    EXPECT_EQ(Make(), nullptr) << c.fn;
    EXPECT_EQ(ut_ze_live(), live) << c.fn;
  }
  ut_gpu_scatter_free(nullptr);
}

}  // namespace
