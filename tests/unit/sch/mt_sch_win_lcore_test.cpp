/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include <errno.h>
#include <gtest/gtest.h>

#include "sch/mt_sch_win_harness.h"

/* Each handle stands in for one MTL process sharing the lcore shm and lock file. */
class MtSchWinLcoreTest : public ::testing::Test {
 protected:
  static constexpr unsigned int kLcores = 4;

  void TearDown() override {
    ut_sch_win_destroy_main(b_);
    ut_sch_win_destroy_main(a_);
  }

  mtl_handle a_ = nullptr;
  mtl_handle b_ = nullptr;
};

TEST_F(MtSchWinLcoreTest, SecondInstanceSkipsTheLcoreOfTheFirst) {
  unsigned int first = 0, second = 0;
  a_ = ut_sch_win_create_main(kLcores);
  ASSERT_NE(a_, nullptr);
  ASSERT_EQ(ut_sch_win_get_lcore(a_, &first), 0);

  b_ = ut_sch_win_create_main(kLcores);
  ASSERT_NE(b_, nullptr);
  ASSERT_EQ(ut_sch_win_get_lcore(b_, &second), 0);
  EXPECT_NE(second, first);
}

TEST_F(MtSchWinLcoreTest, LcoreOfAnExitedProcessIsFreeAgain) {
  unsigned int orphaned = 0, taken = 0;
  a_ = ut_sch_win_create_main(kLcores);
  ASSERT_NE(a_, nullptr);
  b_ = ut_sch_win_create_main(kLcores);
  ASSERT_NE(b_, nullptr);
  ASSERT_EQ(ut_sch_win_get_lcore(a_, &orphaned), 0);
  ASSERT_EQ(ut_sch_win_orphan_lcore(a_, orphaned), 0);

  ASSERT_EQ(ut_sch_win_get_lcore(b_, &taken), 0);
  EXPECT_EQ(taken, orphaned);
}

TEST_F(MtSchWinLcoreTest, HeldLockShutsOutAnotherOpenOfTheLockFile) {
  a_ = ut_sch_win_create_main(kLcores);
  ASSERT_NE(a_, nullptr);
  EXPECT_EQ(ut_sch_win_lock_excludes(a_), 1);
}

/* mt_sch.c takes the POSIX results: shmat() gives (void*)-1, and shmget() of a size
 * larger than the held table gives EINVAL, which starts the smaller table check. */
TEST(MtSchWinShm, AttachOfAnUnknownIdGivesMinusOne) {
  int err = 0;
  EXPECT_EQ(ut_sch_win_shmat_fails(1023, &err), 1);
  EXPECT_EQ(err, EINVAL);
}

TEST(MtSchWinShm, GetOfALargerSizeThanTheHeldTableFails) {
  size_t size = ut_sch_win_lcore_shm_size();
  int err = 0;
  int id = ut_sch_win_shmget(size, &err);
  ASSERT_GE(id, 0) << err;
  EXPECT_EQ(ut_sch_win_shmat_fails(id, &err), 0);

  EXPECT_EQ(ut_sch_win_shmget(size + (1 << 20), &err), -1);
  EXPECT_EQ(err, EINVAL);
}

TEST(MtSchWinShm, AttachOfANegativeIdGivesMinusOne) {
  int err = 0;
  EXPECT_EQ(ut_sch_win_shmat_fails(-1, &err), 1);
  EXPECT_EQ(err, EINVAL);
}

TEST(MtSchWinShm, GetOfTheSameSizeAttachesTheHeldTable) {
  size_t size = ut_sch_win_lcore_shm_size();
  int err = 0;
  ASSERT_GE(ut_sch_win_shmget(size, &err), 0) << err;
  int id = ut_sch_win_shmget(size, &err);
  ASSERT_GE(id, 0) << err;
  EXPECT_EQ(ut_sch_win_shmat_fails(id, &err), 0);
}

TEST(MtSchWinShm, GetOfASmallerSizeAttachesTheHeldTable) {
  size_t size = ut_sch_win_lcore_shm_size();
  int err = 0;
  ASSERT_GE(ut_sch_win_shmget(size, &err), 0) << err;
  int id = ut_sch_win_shmget(size / 2, &err);
  ASSERT_GE(id, 0) << err;
  EXPECT_EQ(ut_sch_win_shmat_fails(id, &err), 0);
}

/* The smaller table check of mt_sch.c opens the section with size 0 and reads its stat.
 */
TEST(MtSchWinShm, GetOfSizeZeroOpensTheHeldTable) {
  size_t size = ut_sch_win_lcore_shm_size(), segsz = 0;
  int err = 0, nattch = 0;
  ASSERT_GE(ut_sch_win_shmget(size, &err), 0) << err;
  int id = ut_sch_win_shmget(0, &err);
  ASSERT_GE(id, 0) << err;

  ASSERT_EQ(ut_sch_win_shm_stat(id, &segsz, &nattch), 0);
  EXPECT_GE(segsz, size);
  EXPECT_EQ(nattch, 2);
  EXPECT_EQ(ut_sch_win_shmat_fails(id, &err), 0);
}

TEST(MtSchWinShm, StatGivesTheSizeOfTheGet) {
  size_t size = ut_sch_win_lcore_shm_size(), segsz = 0;
  int err = 0, nattch = 0;
  int id = ut_sch_win_shmget(size, &err);
  ASSERT_GE(id, 0) << err;
  ASSERT_EQ(ut_sch_win_shm_stat(id, &segsz, &nattch), 0);
  EXPECT_EQ(segsz, size);
}

TEST(MtSchWinShm, StatOfAnUnknownIdFails) {
  size_t segsz = 0;
  int nattch = 0;
  EXPECT_EQ(ut_sch_win_shm_stat(1023, &segsz, &nattch), -1);
}
