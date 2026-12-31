/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * mtl_open(), mtl_close() and mtl_last_error(): the text of the ports, the sentence for
 * each mistake in it, and who starts and joins the one instance of the process.
 */

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

#include "experimental/mtl_open_harness.h"

using ::testing::ElementsAreArray;
using ::testing::HasSubstr;
using ::testing::Not;

namespace {

struct BadPorts {
  const char* name;
  std::string ports;
  int ret;
  const char* words; /* part of the sentence */
};

class MtlOpenBadPortsTest : public ::testing::TestWithParam<BadPorts> {};

TEST_P(MtlOpenBadPortsTest, NamesTheMistake) {
  const BadPorts& c = GetParam();
  mtl_handle mt = reinterpret_cast<mtl_handle>(1);

  ut_open_reset();
  EXPECT_EQ(mtl_open(c.ports.c_str(), &mt), c.ret);
  EXPECT_EQ(mt, nullptr);
  EXPECT_THAT(mtl_last_error(), HasSubstr(c.words));
  EXPECT_EQ(ut_open_init_calls(), 0);
}

INSTANTIATE_TEST_SUITE_P(
    , MtlOpenBadPortsTest,
    ::testing::Values(
        BadPorts{"Empty", "", -EINVAL, "no port"},
        BadPorts{"EmptyInTheList", "kernel:lo,", -EINVAL, "no port between"},
        BadPorts{"NotAPort", "eth0", -EINVAL, "\"eth0\" is not a port"},
        BadPorts{"ShortBdf", "af:01.0=10.0.0.1", -EINVAL, "0000:af:01.0"},
        BadPorts{"TextBehindTheBdf", "0000:af:01.0x=10.0.0.1", -EINVAL, "is not a port"},
        BadPorts{"NoAddress", "0000:af:01.0", -EINVAL, "0000:af:01.0 needs an address"},
        BadPorts{"BadAddress", "0000:af:01.0=10.0.0", -EINVAL, "\"10.0.0\""},
        BadPorts{"ZeroAddress", "0000:af:01.0=0.0.0.0", -EINVAL, "\"0.0.0.0\""},
        BadPorts{"NoPrefix", "0000:af:01.0=10.0.0.1/", -EINVAL, "\"/\""},
        BadPorts{"PrefixTooLong", "0000:af:01.0=10.0.0.1/33", -EINVAL, "\"/33\""},
        BadPorts{"PrefixIsNoNumber", "0000:af:01.0=10.0.0.1/2x", -EINVAL, "\"/2x\""},
        BadPorts{"PrefixOf65Bits", "0000:af:01.0=10.0.0.1/-18446744073709551592", -EINVAL,
                 "is not the length of a netmask"},
        BadPorts{"PrefixWithASign", "0000:af:01.0=10.0.0.1/+24", -EINVAL, "\"/+24\""},
        BadPorts{"PrefixWithASpace", "0000:af:01.0=10.0.0.1/ 24", -EINVAL, "\"/ 24\""},
        BadPorts{"KernelWithAddress", "kernel:lo=10.0.0.1", -EINVAL, "leave out"},
        BadPorts{"KernelWithoutName", "kernel:", -EINVAL, "\"kernel:\" is not a port"},
        BadPorts{"OtherBackend", "native_af_xdp:eth0", -ENOTSUP, "mtl_init()"},
        BadPorts{"Twice", "kernel:lo,kernel:lo", -EINVAL, "kernel:lo is there twice"},
        BadPorts{"NameTooLong", "kernel:" + std::string(80, 'x'), -EINVAL, "too long"},
        BadPorts{"TooMany",
                 "kernel:1,kernel:2,kernel:3,kernel:4,kernel:5,kernel:6,"
                 "kernel:7,kernel:8,kernel:9",
                 -EINVAL, "more than 8 ports"},
        BadPorts{"NoSuchInterface", "kernel:nosuch0", -EINVAL,
                 "no network interface \"nosuch0\""},
        BadPorts{"NoSuchCard", "ffff:ff:1f.7=10.0.0.1", -EINVAL, "no card ffff:ff:1f.7"}),
    [](const auto& info) { return info.param.name; });

TEST(MtlOpenParseTest, KernelPort) {
  struct mtl_init_params p;

  ASSERT_EQ(ut_open_parse("kernel:lo", &p), 0) << mtl_last_error();
  EXPECT_EQ(p.num_ports, 1);
  EXPECT_STREQ(p.port[0], "kernel:lo");
  EXPECT_EQ(p.pmd[0], MTL_PMD_KERNEL_SOCKET);
  EXPECT_GT(p.tx_queues_cnt[0], 0);
  EXPECT_GT(p.rx_queues_cnt[0], 0);
}

TEST(MtlOpenParseTest, CardsWithAddresses) {
  struct mtl_init_params p;
  const uint8_t ip0[] = {192, 168, 85, 60}, mask0[] = {255, 255, 252, 0};
  const uint8_t ip1[] = {192, 168, 86, 60}, mask1[] = {255, 255, 255, 0};

  ASSERT_EQ(ut_open_parse("0000:af:01.0=192.168.85.60/22, 0000:af:01.1=192.168.86.60,"
                          "0000:af:01.2=dhcp",
                          &p),
            0)
      << mtl_last_error();
  EXPECT_EQ(p.num_ports, 3);
  EXPECT_STREQ(p.port[0], "0000:af:01.0");
  EXPECT_EQ(p.pmd[0], MTL_PMD_DPDK_USER);
  EXPECT_THAT(p.sip_addr[0], ElementsAreArray(ip0));
  EXPECT_THAT(p.netmask[0], ElementsAreArray(mask0));
  EXPECT_STREQ(p.port[1], "0000:af:01.1");
  EXPECT_THAT(p.sip_addr[1], ElementsAreArray(ip1));
  EXPECT_THAT(p.netmask[1], ElementsAreArray(mask1));
  EXPECT_EQ(p.net_proto[1], MTL_PROTO_STATIC);
  EXPECT_EQ(p.net_proto[2], MTL_PROTO_DHCP);
}

class MtlOpenTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ut_open_reset();
    unsetenv("MTL_PORTS");
  }
  void TearDown() override {
    unsetenv("MTL_PORTS");
  }
  mtl_handle mt = nullptr;
};

TEST_F(MtlOpenTest, StartsWithoutAnotherCall) {
  ASSERT_EQ(mtl_open("kernel:lo", &mt), 0) << mtl_last_error();
  EXPECT_NE(mt, nullptr);
  EXPECT_TRUE(ut_open_init_params()->flags & MTL_FLAG_DEV_AUTO_START_STOP);
  /* the process of the program stays on its cores */
  EXPECT_TRUE(ut_open_init_params()->flags & MTL_FLAG_NOT_BIND_PROCESS_NUMA);
  /* the kernel has no NUMA node for lo */
  EXPECT_TRUE(ut_open_init_params()->flags & MTL_FLAG_NOT_BIND_NUMA);
  EXPECT_EQ(mtl_close(mt), 0);
}

/* The clock of ST 2110, and the one of the other programs on a host with PTP */
TEST_F(MtlOpenTest, TheClockIsTai) {
  ASSERT_EQ(mtl_open("kernel:lo", &mt), 0) << mtl_last_error();
  const mtl_init_params* p = ut_open_init_params();
  EXPECT_FALSE(p->flags & (MTL_FLAG_PTP_ENABLE | MTL_FLAG_PTP_SOURCE_TSC));
  ASSERT_NE(p->ptp_get_time_fn, nullptr);
  EXPECT_EQ(p->ptp_get_time_fn(p->priv), UINT64_C(1700000037000000005));
  EXPECT_EQ(mtl_close(mt), 0);
}

TEST_F(MtlOpenTest, ThreadsStayNearACard) {
  ASSERT_EQ(ut_open_start("0000:af:01.0=10.0.0.1/24,kernel:lo", &mt), 0);
  EXPECT_FALSE(ut_open_init_params()->flags & MTL_FLAG_NOT_BIND_NUMA);
  EXPECT_EQ(mtl_close(mt), 0);
}

TEST_F(MtlOpenTest, NullTakesTheEnvironment) {
  EXPECT_EQ(mtl_open(nullptr, &mt), -EINVAL);
  EXPECT_THAT(mtl_last_error(), HasSubstr("MTL_PORTS"));
  setenv("MTL_PORTS", "kernel:lo", 1);
  ASSERT_EQ(mtl_open(nullptr, &mt), 0) << mtl_last_error();
  EXPECT_STREQ(ut_open_init_params()->port[0], "kernel:lo");
  EXPECT_EQ(mtl_close(mt), 0);
}

TEST_F(MtlOpenTest, NullHandleIsAnError) {
  EXPECT_EQ(mtl_open("kernel:lo", nullptr), -EINVAL);
  EXPECT_THAT(mtl_last_error(), HasSubstr("mt is NULL"));
}

TEST_F(MtlOpenTest, LaterCallsJoin) {
  mtl_handle second = nullptr;

  ASSERT_EQ(mtl_open("kernel:lo", &mt), 0) << mtl_last_error();
  ASSERT_EQ(mtl_open("kernel:lo", &second), 0) << mtl_last_error();
  EXPECT_EQ(mt, second);
  EXPECT_EQ(ut_open_init_calls(), 1);
  EXPECT_EQ(mtl_close(mt), 0);
  EXPECT_EQ(mtl_close(mt), 0);
  EXPECT_EQ(mtl_close(mt), -EINVAL);
  EXPECT_THAT(mtl_last_error(), HasSubstr("mtl_open()"));

  /* MTL stays until the process ends */
  ASSERT_EQ(mtl_open("kernel:lo", &second), 0) << mtl_last_error();
  EXPECT_EQ(mt, second);
  EXPECT_EQ(ut_open_init_calls(), 1);
  EXPECT_EQ(mtl_close(second), 0);
}

TEST_F(MtlOpenTest, JoinWithAnotherPortNamesIt) {
  mtl_handle second = nullptr;

  ut_open_start("0000:af:01.0=10.0.0.1/24", &mt);
  EXPECT_EQ(ut_open_start("0000:af:01.1=10.0.0.2/24", &second), -EBUSY);
  EXPECT_EQ(second, nullptr);
  EXPECT_THAT(mtl_last_error(), HasSubstr("without port 0000:af:01.1"));
  EXPECT_EQ(ut_open_start("0000:af:01.0=10.0.0.2/24", &second), -EBUSY);
  EXPECT_THAT(mtl_last_error(), HasSubstr("another address"));
  EXPECT_EQ(ut_open_start("0000:af:01.0=10.0.0.1/16", &second), -EBUSY);
  EXPECT_THAT(mtl_last_error(), HasSubstr("another address"));
  EXPECT_EQ(ut_open_start("0000:af:01.0=dhcp", &second), -EBUSY);
  EXPECT_THAT(mtl_last_error(), HasSubstr("another address"));
}

/* A part of a program that does not care which ports it gets. */
TEST_F(MtlOpenTest, WithoutPortsItJoinsAnyMtl) {
  mtl_handle second = nullptr;
  unsetenv("MTL_PORTS");
  ut_open_start("0000:af:01.0=10.0.0.1/24", &mt);
  ASSERT_EQ(mtl_open(nullptr, &second), 0) << mtl_last_error();
  EXPECT_EQ(second, mt);
  EXPECT_EQ(ut_open_init_calls(), 1);
  EXPECT_EQ(mtl_close(second), 0);
  EXPECT_EQ(mtl_close(mt), 0);
  EXPECT_EQ(mtl_close(mt), -EINVAL);
}

TEST_F(MtlOpenTest, CloseOfAForeignHandleIsAnError) {
  EXPECT_EQ(mtl_close(nullptr), 0) << "no error, as with free()";
  EXPECT_EQ(mtl_close(reinterpret_cast<mtl_handle>(8)), -EINVAL);
  EXPECT_THAT(mtl_last_error(), HasSubstr("mtl_open()"));
}

TEST_F(MtlOpenTest, LastCloseNamesASessionThatIsStillThere) {
  mtl_handle second = nullptr;

  ASSERT_EQ(mtl_open("kernel:lo", &mt), 0) << mtl_last_error();
  ASSERT_EQ(mtl_open("kernel:lo", &second), 0) << mtl_last_error();
  ut_open_set_sessions(2);
  /* it can be a session of the other part of the program */
  EXPECT_EQ(mtl_close(mt), 0);
  EXPECT_EQ(mtl_close(mt), -EBUSY);
  EXPECT_THAT(mtl_last_error(), HasSubstr("\"camera 1\""));
  ut_open_set_sessions(0);
  EXPECT_EQ(mtl_close(mt), 0);
}

TEST_F(MtlOpenTest, FailedStartTellsTheLog) {
  ut_open_fail_init("the first cause");
  EXPECT_EQ(mtl_open("kernel:lo", &mt), -EIO);
  EXPECT_EQ(mt, nullptr);
  EXPECT_THAT(mtl_last_error(), HasSubstr("the first cause; "));
  EXPECT_THAT(mtl_last_error(), HasSubstr("a later line"));

  /* DPDK starts only once, even if the rest failed */
  ut_open_fail_init(nullptr);
  EXPECT_EQ(mtl_open("kernel:lo", &mt), -EBUSY);
  EXPECT_THAT(mtl_last_error(), HasSubstr("an earlier start failed"));
  EXPECT_EQ(ut_open_init_calls(), 1);

  /* it failed before DPDK */
  ut_open_set_eal_started(false);
  EXPECT_EQ(mtl_open("kernel:lo", &mt), 0) << mtl_last_error();
}

std::string g_printed;

void Printer(enum mtl_log_level level, const char* format, ...) {
  char line[256];
  va_list args;
  va_start(args, format);
  EXPECT_GE(vsnprintf(line, sizeof(line), format, args), 0);
  va_end(args);
  g_printed += std::to_string(level) + " " + line;
}

/* The log is as before, and it does not matter which lines it shows. */
TEST_F(MtlOpenTest, ErrorsStillReachTheLog) {
  g_printed.clear();
  ut_open_fail_init("the first cause");
  EXPECT_EQ(mtl_set_log_printer(Printer), 0);
  EXPECT_EQ(mtl_open("kernel:lo", &mt), -EIO);
  EXPECT_THAT(g_printed, HasSubstr("4 MTL: "));
  EXPECT_THAT(g_printed, HasSubstr("Error: the first cause\n"));
  EXPECT_THAT(g_printed, HasSubstr("no error\n"));
  EXPECT_THAT(mtl_last_error(), HasSubstr("says: the first cause; "));
  EXPECT_THAT(mtl_last_error(), Not(HasSubstr("no error")));
  EXPECT_EQ(mtl_set_log_printer(nullptr), 0);
  EXPECT_FALSE(ut_open_keeps_errors());
}

TEST_F(MtlOpenTest, ErrorsThatTheLogDoesNotShow) {
  g_printed.clear();
  ut_open_fail_init("the first cause");
  EXPECT_EQ(mtl_set_log_printer(Printer), 0);
  g_printed.clear();
  const enum mtl_log_level before = ut_open_set_log_level(MTL_LOG_LEVEL_CRIT);
  EXPECT_EQ(mtl_open("kernel:lo", &mt), -EIO);
  EXPECT_THAT(mtl_last_error(), HasSubstr("the first cause"));
  EXPECT_EQ(g_printed, "");
  ut_open_set_log_level(before);
  EXPECT_EQ(mtl_set_log_printer(nullptr), 0);
}

void NoPrinter(enum mtl_log_level, const char*, ...) {
}

/* The printer of the program can change between the test for NULL and the call. A debug
 * build crashed. */
TEST_F(MtlOpenTest, ThePrinterChangesMeanwhile) {
  std::atomic<bool> stop{false};
  const enum mtl_log_level before = ut_open_set_log_level(MTL_LOG_LEVEL_ERR);
  std::thread other([&] {
    while (!stop) {
      mtl_set_log_printer(NoPrinter);
      mtl_set_log_printer(nullptr);
    }
  });
  std::string kept = ut_open_keep_errors(500000);
  stop = true;
  other.join();
  ut_open_set_log_level(before);
  EXPECT_THAT(kept, HasSubstr("a line; a line"));
}

/* The longest name of a port, and the list of ports behind it. */
TEST_F(MtlOpenTest, TheTextOfALongPortIsWhole) {
  const std::string name(MTL_PORT_MAX_LEN - 1, 'x');
  EXPECT_EQ(mtl_open(name.c_str(), &mt), -EINVAL);
  EXPECT_THAT(mtl_last_error(), HasSubstr("0000:af:01.0=192.168.85.60/24"));
  const std::string kernel = "kernel:" + name.substr(7);
  EXPECT_EQ(mtl_open(kernel.c_str(), &mt), -EINVAL);
  EXPECT_THAT(mtl_last_error(), HasSubstr("\"" + name.substr(7) + "\""));
}

TEST_F(MtlOpenTest, AfterMtlInit) {
  ut_open_set_eal_started(true);
  EXPECT_EQ(mtl_open("kernel:lo", &mt), -EBUSY);
  EXPECT_EQ(mt, nullptr);
  EXPECT_THAT(mtl_last_error(), HasSubstr("started by mtl_init()"));
  EXPECT_EQ(ut_open_init_calls(), 0); /* it would change the log level */
}

TEST_F(MtlOpenTest, EndOfTheProcess) {
  ASSERT_EQ(mtl_open("kernel:lo", &mt), 0);
  EXPECT_TRUE(mt_open_owns(mt));
  EXPECT_FALSE(mt_open_owns(nullptr));
  ut_open_exit();
  EXPECT_EQ(ut_open_uninit_calls(), 0); /* still open */
  EXPECT_EQ(mtl_close(mt), 0);
  ut_open_exit();
  EXPECT_EQ(ut_open_uninit_calls(), 1);
  EXPECT_FALSE(mt_open_owns(mt));
}

/* The child has the memory of MTL, but none of its threads. */
TEST_F(MtlOpenTest, AChildDoesNotEndMtl) {
  ASSERT_EQ(mtl_open("kernel:lo", &mt), 0);
  EXPECT_EQ(mtl_close(mt), 0);
  ut_open_fork();
  EXPECT_EQ(mtl_open("kernel:lo", &mt), -EINVAL);
  EXPECT_THAT(mtl_last_error(), HasSubstr("fork()"));
  ut_open_exit();
  EXPECT_EQ(ut_open_uninit_calls(), 0);
}

TEST_F(MtlOpenTest, EachThreadHasItsOwnError) {
  EXPECT_EQ(mtl_open("eth0", &mt), -EINVAL);
  std::string other = "not empty";
  std::thread([&] { other = mtl_last_error(); }).join();
  EXPECT_EQ(other, "");
  EXPECT_THAT(mtl_last_error(), HasSubstr("eth0"));
}

}  // namespace
