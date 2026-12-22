/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Windows only: one MTL instance on the machine maps the ivshmem device, because NetUIO
 * keeps one user mapping for each device.
 */

#include <gtest/gtest.h>
#include <windows.h>

#include <cerrno>
#include <thread>

#include "mt_ptp_shared_memory.h"
#include "ptp/ptp_harness.h"

TEST(PtpSharedMemoryClaimTest, ASecondInstanceIsRefusedUntilTheFirstCloses) {
  ASSERT_EQ(ut_ptp_init(), 0);
  struct mt_ptp_shared_memory_ctx* shared_memory = nullptr;
  HANDLE first = CreateMutexA(nullptr, FALSE, MT_PTP_SHARED_MEMORY_CLAIM_NAME);
  ASSERT_NE(first, nullptr);
  EXPECT_EQ(mt_ptp_shared_memory_open(&shared_memory), -EBUSY);

  /* mtl_uninit() can run on another thread than mtl_init() */
  std::thread([first] { CloseHandle(first); }).join();
  EXPECT_NE(mt_ptp_shared_memory_open(&shared_memory), -EBUSY);
  mt_ptp_shared_memory_close(shared_memory);
}

TEST(PtpSharedMemoryClaimTest, AFailedOpenKeepsNoClaim) {
  ASSERT_EQ(ut_ptp_init(), 0);
  struct mt_ptp_shared_memory_ctx* shared_memory = nullptr;
  if (mt_ptp_shared_memory_open(&shared_memory) == 0) {
    mt_ptp_shared_memory_close(shared_memory);
    GTEST_SKIP() << "the machine has an ivshmem device with a PTP page";
  }
  HANDLE next = CreateMutexA(nullptr, FALSE, MT_PTP_SHARED_MEMORY_CLAIM_NAME);
  EXPECT_EQ(GetLastError(), static_cast<DWORD>(ERROR_SUCCESS));
  CloseHandle(next);
}
