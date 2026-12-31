/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2025 Intel Corporation
 *
 * Without an option, UnitTest runs itself once for each CPU, each process with its part
 * of the cases (a gtest shard). With an option, such as --gtest_filter, it is one
 * process.
 */

#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <sched.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <csignal>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

constexpr int kMaxShards = 32; /* more do not end sooner: the longest case takes 3 s */
constexpr int kShardLimitSec = 600; /* the slowest known run takes 128 s */

struct Shard {
  pid_t pid;
  FILE* log;
  std::string json; /* its result file, or empty */
};

int g_passed, g_skipped, g_failed;

Shard StartShard(int index, int count, const std::string& json_dir, char** argv) {
  Shard shard = {-1, tmpfile(), ""};
  if (!json_dir.empty()) {
    /* The nightly report reads this name. gtest writes the file at the end, and the
     * report shows an empty one as FAILED. */
    shard.json = json_dir + "gtest." + std::to_string(index) + ".UnitTest.json";
    std::ofstream{shard.json};
  }
  if (shard.log) shard.pid = fork();
  if (shard.pid != 0) return shard;

  prctl(PR_SET_PDEATHSIG, SIGKILL); /* no shard outlives this process */
  alarm(kShardLimitSec);            /* it survives the exec */
  setenv("GTEST_TOTAL_SHARDS", std::to_string(count).c_str(), 1);
  setenv("GTEST_SHARD_INDEX", std::to_string(index).c_str(), 1);
  if (!shard.json.empty()) setenv("GTEST_OUTPUT", ("json:" + shard.json).c_str(), 1);
  dup2(fileno(shard.log), STDOUT_FILENO);
  dup2(fileno(shard.log), STDERR_FILENO);
  execv("/proc/self/exe", argv);
  _exit(127);
}

/* Prints the log of each failed case, and of a failed shard what follows its last case:
 * the case that crashed or hung, or an error at exit. */
bool EndShard(int index, const Shard& shard) {
  int status = -1;
  if (shard.pid < 0 || waitpid(shard.pid, &status, 0) != shard.pid) {
    printf("UnitTest: shard %d did not start\n", index);
    return false;
  }

  std::string text;
  char* line = nullptr;
  size_t size = 0;
  int n, failed = 0;
  rewind(shard.log);
  while (getline(&line, &size, shard.log) > 0) {
    if (!strncmp(line, "[ RUN ", 6)) text.clear();
    text += line;
    if (sscanf(line, "[  PASSED  ] %d test", &n) == 1) g_passed += n;
    if (sscanf(line, "[  SKIPPED ] %d test", &n) == 1) g_skipped += n;
    if (sscanf(line, "[  FAILED  ] %d test", &n) == 1) failed += n;
    if (line[0] != '[' || !strstr(line, " ms)\n")) continue; /* not the end of a case */
    if (!strncmp(line, "[  FAILED  ]", 12)) printf("%s\n", text.c_str());
    text.clear();
  }
  free(line);
  (void)fclose(shard.log);
  g_failed += failed;

  if (status == 0) return true;
  /* an error at exit, after gtest wrote that all is well */
  if (!failed && !shard.json.empty()) std::ofstream{shard.json};
  printf("%s\nUnitTest: shard %d ended with ", text.c_str(), index);
  if (WIFEXITED(status))
    printf("exit code %d\n\n", WEXITSTATUS(status));
  else if (WTERMSIG(status) == SIGALRM)
    printf("a timeout after %d s\n\n", kShardLimitSec);
  else
    printf("signal %d (%s)\n\n", WTERMSIG(status), strsignal(WTERMSIG(status)));
  return false;
}

int RunShards(int count, const std::string& json_dir, char** argv) {
  const time_t start = time(nullptr);
  std::vector<Shard> shards;
  bool ok = true;

  if (!json_dir.empty()) std::filesystem::create_directories(json_dir);
  for (int i = 0; i < count; i++) shards.push_back(StartShard(i, count, json_dir, argv));
  for (int i = 0; i < count; i++) ok &= EndShard(i, shards[i]);

  const int lost = testing::UnitTest::GetInstance()->total_test_count() - g_passed -
                   g_skipped - g_failed;
  printf("UnitTest: %d passed, %d skipped, %d failed, %d without a result", g_passed,
         g_skipped, g_failed, lost);
  printf(" in %d s, %d processes\n", (int)(time(nullptr) - start), count);
  return ok && lost == 0 ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
  const std::string output = getenv("GTEST_OUTPUT") ? getenv("GTEST_OUTPUT") : "";
  const bool json_dir = output.rfind("json:", 0) == 0 && output.back() == '/';
  const bool shards = argc == 1 && !getenv("GTEST_FILTER") &&
                      !getenv("GTEST_TOTAL_SHARDS") && (output.empty() || json_dir);
  cpu_set_t cpus;

  ::testing::InitGoogleMock(&argc, argv);
  if (shards && !sched_getaffinity(0, sizeof(cpus), &cpus) && CPU_COUNT(&cpus) > 1)
    return RunShards(std::min(CPU_COUNT(&cpus), kMaxShards),
                     json_dir ? output.substr(5) : "", argv);
  return RUN_ALL_TESTS();
}
