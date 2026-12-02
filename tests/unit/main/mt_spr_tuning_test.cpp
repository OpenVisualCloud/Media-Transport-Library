/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The Sapphire Rapids tuning that mtl_init() decides once: on for a Sapphire, Emerald or
 * Granite Rapids Xeon or an Intel CPU of family 19 and later, by the display family and
 * model decoded from cpuid leaf 1, off for every other CPU, and forced either way by
 * MTL_FLAG_SPR_TUNING_ON or MTL_FLAG_SPR_TUNING_OFF.
 *
 * Run: ./build_unit/tests/unit/UnitTest --gtest_filter='*MtSprTuning*'
 */

#include <gtest/gtest.h>
#include <mtl_api.h>

#include <cstdint>
#include <ostream>

#include "main/tsc_calibrate_harness.h"

extern "C" bool mt_cpu_spr_or_newer(bool intel, uint32_t family, uint32_t model);
extern "C" void mt_cpu_family_model(uint32_t eax, uint32_t* family, uint32_t* model);
extern "C" void mt_cpu_signature(bool* intel, uint32_t* family, uint32_t* model);

namespace {

struct Cpu {
  const char* name;
  bool intel;
  uint32_t family;
  uint32_t model;
  bool spr_tuning;
};

void PrintTo(const Cpu& c, std::ostream* os) {
  *os << c.name;
}

class MtSprTuningCpuTest : public testing::TestWithParam<Cpu> {};

TEST_P(MtSprTuningCpuTest, OnForSapphireToGraniteRapidsAndIntelFamily19Up) {
  const Cpu& c = GetParam();
  EXPECT_EQ(mt_cpu_spr_or_newer(c.intel, c.family, c.model), c.spr_tuning);
}

INSTANTIATE_TEST_SUITE_P(
    Cpus, MtSprTuningCpuTest,
    testing::Values(
        Cpu{"SapphireRapids", true, 6, 0x8f, true},
        Cpu{"EmeraldRapids", true, 6, 0xcf, true},
        Cpu{"GraniteRapidsX", true, 6, 0xad, true},
        Cpu{"GraniteRapidsD", true, 6, 0xae, true},
        Cpu{"DiamondRapidsFamily19", true, 19, 0x01, true},
        Cpu{"Family20", true, 20, 0x00, true}, Cpu{"IceLakeX", true, 6, 0x6a, false},
        Cpu{"IceLakeD", true, 6, 0x6c, false},
        Cpu{"SkylakeAndCascadeLakeX", true, 6, 0x55, false},
        Cpu{"SierraForest", true, 6, 0xaf, false},
        Cpu{"ClearwaterForest", true, 6, 0xdd, false},
        Cpu{"AlderLake", true, 6, 0x97, false}, Cpu{"RaptorLake", true, 6, 0xb7, false},
        Cpu{"Family18", true, 18, 0x01, false}, Cpu{"Family15", true, 15, 0x06, false},
        Cpu{"NotIntelWithTheSapphireRapidsModel", false, 6, 0x8f, false},
        Cpu{"AmdZen4Family25", false, 25, 0x11, false},
        Cpu{"AmdZen5Family26", false, 26, 0x02, false}),
    [](const testing::TestParamInfo<Cpu>& info) { return info.param.name; });

struct Eax {
  const char* name;
  uint32_t eax;
  uint32_t family;
  uint32_t model;
};

void PrintTo(const Eax& e, std::ostream* os) {
  *os << e.name;
}

class MtSprTuningEaxTest : public testing::TestWithParam<Eax> {};

/* the extended family counts only for family 15, the extended model for 6 and 15 */
TEST_P(MtSprTuningEaxTest, DecodesTheDisplayFamilyAndModel) {
  const Eax& e = GetParam();
  uint32_t family = UINT32_MAX, model = UINT32_MAX;
  mt_cpu_family_model(e.eax, &family, &model);
  EXPECT_EQ(family, e.family);
  EXPECT_EQ(model, e.model);
}

INSTANTIATE_TEST_SUITE_P(
    Signatures, MtSprTuningEaxTest,
    testing::Values(Eax{"SapphireRapids", 0x000806f8, 6, 0x8f},
                    Eax{"GraniteRapidsX", 0x000a06d1, 6, 0xad},
                    Eax{"IceLakeX", 0x000606a6, 6, 0x6a},
                    Eax{"Family19", 0x00400f10, 19, 0x01},
                    Eax{"AmdZen4Family25", 0x00a10f11, 25, 0x11},
                    Eax{"Family5IgnoresTheExtendedModel", 0x00010543, 5, 0x4}),
    [](const testing::TestParamInfo<Eax>& info) { return info.param.name; });

TEST(MtSprTuningInitTest, OnFlagForcesItOn) {
  EXPECT_TRUE(ut_mtl_spr_tuning(MTL_FLAG_SPR_TUNING_ON));
}

TEST(MtSprTuningInitTest, OffFlagForcesItOff) {
  EXPECT_FALSE(ut_mtl_spr_tuning(MTL_FLAG_SPR_TUNING_OFF));
}

TEST(MtSprTuningInitTest, WithoutAFlagItFollowsTheCpu) {
  bool intel;
  uint32_t family, model;
  mt_cpu_signature(&intel, &family, &model);
  EXPECT_EQ(ut_mtl_spr_tuning(0), mt_cpu_spr_or_newer(intel, family, model));
}

}  // namespace
