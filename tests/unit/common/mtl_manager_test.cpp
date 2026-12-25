/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */
/* The runtime files of MtlManager. A client of any user needs search on the
 * directory and write on the socket. Nobody else gets write on the directory,
 * because that user could replace the socket. The manager under test is built with
 * MTL_MANAGER_SOCK_PATH in its working directory. */

#include <gtest/gtest.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <filesystem>
#include <string>

namespace {

class MtlManagerFiles : public ::testing::Test {
 protected:
  void SetUp() override {
    char tmpl[] = "/tmp/mtl_manager_ut_XXXXXX";
    ASSERT_NE(mkdtemp(tmpl), nullptr);
    work_ = tmpl;
    dir_ = work_ + "/imtl";
    sock_ = dir_ + "/mtl_manager.sock";
  }

  void TearDown() override {
    if (pid_ > 0) stop(SIGKILL);
    std::filesystem::remove_all(work_);
  }

  /* Starts the manager and waits until it listens. It logs the ready line to stdout. */
  void start(mode_t mask) {
    int out[2];
    ASSERT_EQ(pipe(out), 0);
    pid_ = fork();
    ASSERT_GE(pid_, 0);
    if (pid_ == 0) {
      umask(mask);
      dup2(out[1], STDOUT_FILENO);
      dup2(out[1], STDERR_FILENO);
      close(out[0]);
      close(out[1]);
      alarm(30); /* survives the exec: the read below ends */
      if (chdir(work_.c_str()) == 0) execl(UT_MTL_MANAGER, UT_MTL_MANAGER, nullptr);
      _exit(127);
    }
    close(out[1]);
    std::string log;
    char buf[256];
    ssize_t n;
    while (log.find("MTL Manager is running") == std::string::npos &&
           (n = read(out[0], buf, sizeof(buf))) > 0)
      log.append(buf, n);
    log_fd_ = out[0];
    ASSERT_NE(log.find("MTL Manager is running"), std::string::npos) << log;
  }

  int stop(int sig) {
    int status = -1;
    kill(pid_, sig);
    waitpid(pid_, &status, 0);
    close(log_fd_);
    pid_ = -1;
    return status;
  }

  static mode_t mode(const std::string& path) {
    struct stat st = {};
    EXPECT_EQ(lstat(path.c_str(), &st), 0) << path;
    return st.st_mode & 07777;
  }

  std::string work_, dir_, sock_;
  pid_t pid_ = -1;
  int log_fd_ = -1;
};

/* umask 000 removes nothing for the manager, and 077 removes each bit that a client
 * needs. */
TEST_F(MtlManagerFiles, ModesDoNotDependOnTheUmask) {
  for (mode_t mask : {0000, 0077}) {
    std::filesystem::remove_all(dir_);
    ASSERT_NO_FATAL_FAILURE(start(mask));
    EXPECT_EQ(mode(dir_), 0755u);
    EXPECT_EQ(mode(sock_), 0666u);
    stop(SIGTERM);
  }
}

TEST_F(MtlManagerFiles, ExistingDirLosesOnlyWriteForOthers) {
  ASSERT_EQ(mkdir(dir_.c_str(), 0700), 0);
  ASSERT_EQ(chmod(dir_.c_str(), 0777), 0);
  ASSERT_NO_FATAL_FAILURE(start(0022));
  EXPECT_EQ(mode(dir_), 0775u);
}

TEST_F(MtlManagerFiles, StopSignalRemovesTheSocket) {
  for (int sig : {SIGINT, SIGTERM}) {
    ASSERT_NO_FATAL_FAILURE(start(0022));
    ASSERT_TRUE(std::filesystem::is_socket(sock_));
    int status = stop(sig);
    EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0) << "signal " << sig;
    EXPECT_FALSE(std::filesystem::exists(sock_)) << "signal " << sig;
  }
}

} /* namespace */
