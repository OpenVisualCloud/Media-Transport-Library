/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#pragma once

#include <cstdlib>
#include <fstream>
#include <set>
#include <string>

namespace mtl_test {

/* The CPUs of a list such as "10-13,20"; empty for any other text, such as the "(null)"
 * of an empty nohz_full. */
inline std::set<int> cpu_list(const std::string& text) {
  std::set<int> cpus;
  if (text.empty() || text.find_first_not_of("0123456789,-") != std::string::npos)
    return cpus;
  for (size_t start = 0, end = 0; end != std::string::npos; start = end + 1) {
    end = text.find(',', start);
    const std::string range = text.substr(start, end - start);
    const size_t dash = range.find('-');
    const int first = atoi(range.c_str());
    const int last = dash == std::string::npos ? first : atoi(range.c_str() + dash + 1);
    for (int cpu = first; cpu <= last; cpu++) cpus.insert(cpu);
  }
  return cpus;
}

/* Why the lcores of MTL_LCORE_ARGUMENT are not isolated since boot; "" if they are. A
 * thread there has the CPU for itself only with isolcpus, and no timer tick only with
 * nohz_full. */
inline std::string lcore_isolation_error(
    const std::string& cpu_dir = "/sys/devices/system/cpu") {
  const char* env = getenv("MTL_LCORE_ARGUMENT");
  const std::set<int> lcores = cpu_list(env ? env : "");
  if (lcores.empty())
    return std::string("MTL_LCORE_ARGUMENT=") + (env ? env : "<unset>") +
           " is no plain CPU list";
  for (const char* option : {"isolated", "nohz_full"}) {
    std::string line;
    std::ifstream file(cpu_dir + "/" + option);
    std::getline(file, line);
    const std::set<int> cpus = cpu_list(line);
    for (const int lcore : lcores)
      if (!cpus.count(lcore))
        return "CPU " + std::to_string(lcore) + " of MTL_LCORE_ARGUMENT is not in " +
               cpu_dir + "/" + option + " (" + line + ")";
  }
  return "";
}

}  // namespace mtl_test
