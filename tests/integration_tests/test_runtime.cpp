/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

#include "test_runtime.hpp"

#include <cerrno>
#include <climits>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <string>
#include <vector>

#ifndef WINDOWSENV
#include <dirent.h>
#include <glob.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "harness/cards.hpp"
#include "harness/lcore_isolation.hpp"
#include "harness/test_marks.hpp"
#include "log.h"

namespace mtl_test {

namespace {

/* Seconds for the process of one NoCtxTest case, as the longest one takes 30 minutes. */
constexpr int kOwnCaseTimeoutS = 2100;
/* Seconds for the process of a shared suite: the longest one takes about 3 minutes, and a
 * hung one must stop well before the 45 minute limit of a pull request job. */
constexpr int kSharedPhaseTimeoutS = 900;

std::string sysfs_dev(const std::string& port) {
  return "/sys/bus/pci/devices/" + port;
}

/* The PF of a VF port, "" for any other port. */
std::string pf_of(const std::string& port) {
#ifdef WINDOWSENV
  (void)port;
  return "";
#else
  char buf[PATH_MAX];
  const ssize_t n = readlink((sysfs_dev(port) + "/physfn").c_str(), buf, sizeof(buf) - 1);
  if (n <= 0) return "";
  buf[n] = '\0';
  const char* slash = strrchr(buf, '/');
  return slash ? slash + 1 : buf;
#endif
}

bool is_pci(const std::string& port) {
#ifdef WINDOWSENV
  (void)port;
  return false;
#else
  return access(sysfs_dev(port).c_str(), F_OK) == 0;
#endif
}

std::string read_line(const std::string& path) {
  char buf[64] = "";
  FILE* f = fopen(path.c_str(), "r");
  if (!f) return "";
  if (!fgets(buf, sizeof(buf), f)) buf[0] = '\0';
  (void)fclose(f);
  buf[strcspn(buf, "\n")] = '\0';
  return buf;
}

bool same_card(const std::string& a, const std::string& b) {
  return a.substr(0, a.rfind('.')) == b.substr(0, b.rfind('.'));
}

/* The ports of each setup that the ports of the run give. */
std::map<std::string, std::vector<std::string>> available_setups(
    const struct st_tests_context* ctx) {
  std::map<std::string, std::vector<std::string>> s;
  s["kernel_lo"] = {"kernel:lo", "kernel:lo"};
  std::vector<std::string> p;
  for (int i = 0; i < ctx->para.num_ports && i < MTL_PORT_MAX; i++)
    p.emplace_back(ctx->para.port[i]);
  if (p.size() == 4) {
    const std::string a = pf_of(p[0]), b = pf_of(p[1]);
    if (!a.empty() && !b.empty() && a != b && a == pf_of(p[2]) && b == pf_of(p[3]) &&
        same_card(a, b))
      s["cross_pf_quad"] = p;
    if (!a.empty() && a == pf_of(p[2])) s["vf_pair"] = {p[0], p[2]};
  }
  if (p.size() >= 2 && !s.count("vf_pair") && !pf_of(p[0]).empty() &&
      pf_of(p[0]) == pf_of(p[1]))
    s["vf_pair"] = {p[0], p[1]};
  if (p.size() == 2 && is_pci(p[0]) && is_pci(p[1]) && pf_of(p[0]).empty() &&
      pf_of(p[1]).empty() && same_card(p[0], p[1]))
    s["pf_pair"] = p;
  return s;
}

bool is_disabled_name(const std::string& s) {
  return s.rfind("DISABLED_", 0) == 0 || s.find("/DISABLED_") != std::string::npos;
}

/* Iterative wildcard matcher supporting GoogleTest '*' and '?' syntax. */
bool glob_matches(const std::string& pat, const std::string& str) {
  size_t pi = 0, si = 0, star_pi = std::string::npos, star_si = 0;
  while (si < str.size()) {
    if (pi < pat.size() && (pat[pi] == '?' || pat[pi] == str[si])) {
      ++pi;
      ++si;
    } else if (pi < pat.size() && pat[pi] == '*') {
      star_pi = pi++;
      star_si = si;
    } else if (star_pi != std::string::npos) {
      pi = star_pi + 1;
      si = ++star_si;
    } else {
      return false;
    }
  }
  while (pi < pat.size() && pat[pi] == '*') ++pi;
  return pi == pat.size();
}

bool matches_any_colon_pat(const std::string& pats, const std::string& full_name,
                           bool skip_empty) {
  if (pats.empty()) return false;
  size_t start = 0;
  while (true) {
    const size_t pos = pats.find(':', start);
    const std::string pat =
        (pos == std::string::npos) ? pats.substr(start) : pats.substr(start, pos - start);
    if ((!skip_empty || !pat.empty()) && glob_matches(pat, full_name)) return true;
    if (pos == std::string::npos) return false;
    start = pos + 1;
  }
}

bool gtest_filter_matches(const std::string& filter, const std::string& full_name) {
  if (filter.empty()) return false;
  if (filter == "*") return true;
  const size_t dash = filter.find('-');
  const std::string pos_str =
      (dash == std::string::npos) ? filter : filter.substr(0, dash);
  const std::string neg_str =
      (dash == std::string::npos) ? std::string() : filter.substr(dash + 1);
  if (dash != 0 && !matches_any_colon_pat(pos_str, full_name, false)) return false;
  return !matches_any_colon_pat(neg_str, full_name, true);
}

/* A case of the gtest filter: its setup, and why it does not run ("" if it runs). */
struct Decision {
  std::string name, suite, needs, setup, why;
  bool isolated = false;
};

/* Each case of the gtest filter, with --nic and --pr applied; false on an unknown need.
 */
bool decide(std::vector<Decision>* out) {
  const bool pr = pr_only();
  const std::string& filter = testing::GTEST_FLAG(filter);
  const bool run_disabled = testing::GTEST_FLAG(also_run_disabled_tests);
  const auto* ut = testing::UnitTest::GetInstance();
  const Card* card = active_card();
  for (int i = 0; i < ut->total_test_suite_count(); ++i) {
    const auto* ts = ut->GetTestSuite(i);
    for (int j = 0; j < ts->total_test_count(); ++j) {
      Decision d;
      d.suite = ts->name();
      d.name = d.suite + "." + ts->GetTestInfo(j)->name();
      if (!gtest_filter_matches(filter, d.name)) continue;
      if (!run_disabled && (is_disabled_name(d.suite) || is_disabled_name(d.name)))
        continue;
      d.needs = find_test_needs(ts->name(), ts->GetTestInfo(j)->name());
      d.setup = case_setup(d.suite, d.needs);
      d.isolated = features_have(d.needs, "isolated_cpus");
      const std::string all = d.needs.empty() ? d.setup : d.needs + "," + d.setup;
      for (size_t start = 0, end = 0; end != std::string::npos; start = end + 1) {
        end = all.find(',', start);
        const std::string need = all.substr(start, end - start);
        if (!strstr(kFeatureKeys, (" " + need.substr(0, need.find(':')) + " ").c_str())) {
          err("%s: MTL_NEEDS has the unknown need %s\n", d.name.c_str(), need.c_str());
          return false;
        }
        if (card && d.why.empty() && !card_has(need))
          d.why = std::string(card->name) + " has no " + need;
      }
      if (pr && d.why.empty() &&
          (!gtest_filter_matches(kPrCases, d.name) || d.setup != "vf_pair" || d.isolated))
        d.why = "not a pull request case";
      out->push_back(d);
      /* The kernel socket datapath runs these again, as a case of its own. */
      if (card && !pr && d.why.empty() && d.setup == "vf_pair" && card_has("kernel_lo") &&
          gtest_filter_matches(kKernelLoCases, d.name)) {
        d.setup = "kernel_lo";
        out->push_back(d);
      }
    }
  }
  return true;
}

/* Why a selected case cannot run on this run's ports and host; "" if it can. */
std::string missing_setup(const Decision& d,
                          const std::map<std::string, std::vector<std::string>>& setups) {
  if (!setups.count(d.setup)) return "the ports give no " + d.setup;
  if (d.isolated && !getenv("MTL_ISOLATE_SH")) return "MTL_ISOLATE_SH is not set";
  return "";
}

/* RUN_ALL_TESTS(), but 0 when each failed case is a MTL_KNOWN_BUG: an XFAIL. */
int run_all_tests() {
  const int ret = RUN_ALL_TESTS();
  const auto* ut = testing::UnitTest::GetInstance();
  if (ret == 0 || ut->ad_hoc_test_result().Failed()) return ret;
  for (int i = 0; i < ut->total_test_suite_count(); ++i) {
    const auto* ts = ut->GetTestSuite(i);
    if (ts->ad_hoc_test_result().Failed()) return ret;
    for (int j = 0; j < ts->total_test_count(); ++j) {
      const auto* t = ts->GetTestInfo(j);
      if (t->result()->Failed() && !find_test_bug(t->test_suite_name(), t->name()))
        return ret;
    }
  }
  return 0;
}

bool validate_ports(const struct st_tests_context* ctx) {
  if (ctx->para.num_ports > 0 && ctx->para.port[MTL_PORT_P][0] == '\0') {
    err("Primary port is empty (--r_port requires --p_port, or use --port_list)\n");
    return false;
  }
  return true;
}

bool prepare_common_params(struct st_tests_context* ctx, bool enable_auto_dma) {
  bool link_flap_wa = false;
  bool has_dpdk_port = false;
  for (int i = 0; i < ctx->para.num_ports && i < MTL_PORT_MAX; i++) {
    ctx->para.pmd[i] = mtl_pmd_by_port_name(ctx->para.port[i]);
    if (ctx->para.pmd[i] != MTL_PMD_DPDK_USER) {
      ctx->para.flags |= MTL_FLAG_RX_SEPARATE_VIDEO_LCORE;
    } else {
      has_dpdk_port = true;
      if (pf_of(ctx->para.port[i]).empty()) {
        /* Only physical functions flap the physical switch port on DPDK close. */
        link_flap_wa = true;
      }
    }
  }
  if (enable_auto_dma && has_dpdk_port && ctx->para.num_dma_dev_port == 0 &&
      ctx->para.iova_mode != MTL_IOVA_MODE_PA) {
    ctx->para.flags |= MTL_FLAG_DMA_AUTO;
  }
  if (ctx->para.num_ports > 1 &&
      strcmp(ctx->para.port[MTL_PORT_P], ctx->para.port[MTL_PORT_R]) == 0) {
    ctx->same_dual_port = true;
  }
  return link_flap_wa;
}

int run_shared_phase(struct st_tests_context* ctx, bool needs_dma) {
  if (!validate_ports(ctx)) return 1;
  const bool link_flap_wa = prepare_common_params(ctx, needs_dma);

  /* Preserve pre-init configured IPs before mtl_port_ip_info() refreshes para.sip_addr.
   */
  memcpy(ctx->init_sip_addr, ctx->para.sip_addr, sizeof(ctx->init_sip_addr));

  ctx->handle = mtl_init(&ctx->para);
  if (!ctx->handle) {
    err("%s, mtl_init fail\n", __func__);
    return 1;
  }

  for (int i = 0; i < ctx->para.num_ports && i < MTL_PORT_MAX; i++) {
    mtl_port_ip_info(ctx->handle, static_cast<enum mtl_port>(i), ctx->para.sip_addr[i],
                     ctx->para.netmask[i], ctx->para.gateway[i]);
    uint8_t* ip = ctx->para.sip_addr[i];
    info("%s, if ip %u.%u.%u.%u for port %s\n", __func__, ip[0], ip[1], ip[2], ip[3],
         ctx->para.port[i]);
  }

  ctx->iova = mtl_iova_mode_get(ctx->handle);
  ctx->rss_mode = mtl_rss_mode_get(ctx->handle);

  int ret = 1;
  if (st_test_st22_plugin_register(ctx) < 0) {
    err("%s, st22 plugin register fail\n", __func__);
  } else if (st_test_convert_plugin_register(ctx) < 0 || !ctx->converter_dev_handle) {
    err("%s, convert plugin register fail\n", __func__);
  } else {
    const uint64_t start_ns = st_test_get_monotonic_time();
    ret = run_all_tests();
    const int elapsed_s =
        static_cast<int>((st_test_get_monotonic_time() - start_ns) / NS_PER_S);
    constexpr int kLinkFlapMinS = 10;
    if (link_flap_wa && elapsed_s < kLinkFlapMinS) {
      /* Workaround for linkFlapErrDisabled on physical switch ports. */
      const int wait_s = kLinkFlapMinS - elapsed_s;
      info("%s, sleep %ds before disable the port\n", __func__, wait_s);
      sleep(wait_s);
    }
  }

  st_test_convert_plugin_unregister(ctx);
  st_test_st22_plugin_unregister(ctx);
  mtl_uninit(ctx->handle);
  ctx->handle = nullptr;
  return ret;
}

int run_own_phase(struct st_tests_context* ctx) {
  if (!validate_ports(ctx)) return 1;
  prepare_common_params(ctx, /*enable_auto_dma=*/false);
  ctx->handle = nullptr;
  return run_all_tests();
}

#ifndef WINDOWSENV

volatile sig_atomic_t g_active_child_pid = 0;
volatile sig_atomic_t g_caught_signal = 0;

void multi_phase_signal_handler(int sig) {
  g_caught_signal = sig;
  const pid_t child = static_cast<pid_t>(g_active_child_pid);
  if (child > 0) kill(child, sig);
}

/* One child process: the binary with the arguments of this run, but its own cases. */
struct Child {
  std::vector<std::string> ports;   /* replace the port options; empty: keep them */
  std::string filter, output;       /* output: a --gtest_output value, or "" */
  std::vector<std::string> wrapper; /* runs the binary, as isolate.sh -- */
  std::map<std::string, std::string> env;
  int timeout_s = 0;
};

/* The option name of an argument such as --p_port=x, and whether a value follows it. */
std::string option_name(const std::string& arg, bool* has_value) {
  const size_t start = arg.find_first_not_of('-');
  const size_t eq = arg.find('=');
  *has_value = eq != std::string::npos;
  if (start == std::string::npos || start == 0) return "";
  return arg.substr(start, eq == std::string::npos ? std::string::npos : eq - start);
}

std::string self_path(const std::vector<std::string>& orig_argv) {
  char buf[PATH_MAX];
  const ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (n > 0) return std::string(buf, static_cast<size_t>(n));
  return orig_argv.empty() ? std::string("KahawaiTest") : orig_argv[0];
}

/* The exit status of the child, 128 + the signal that ended it, or -1 on an error. */
int spawn_child(const std::vector<std::string>& orig_argv, const Child& c,
                const std::string& label) {
  const std::string self = self_path(orig_argv);
  std::vector<std::string> args(c.wrapper);
  args.push_back(self);
  for (size_t i = 1; i < orig_argv.size(); ++i) {
    bool has_value = false;
    const std::string name = option_name(orig_argv[i], &has_value);
    const bool drop_ports =
        !c.ports.empty() && (name == "p_port" || name == "r_port" || name == "port_list");
    if (name == "gtest_filter" || name == "gtest_output" || name == "single_process" ||
        drop_ports) {
      if (!has_value && name != "single_process" && i + 1 < orig_argv.size() &&
          orig_argv[i + 1].rfind("-", 0) != 0)
        ++i;
      continue;
    }
    args.push_back(orig_argv[i]);
  }
  if (!c.ports.empty()) {
    std::string list;
    for (const auto& p : c.ports) list += (list.empty() ? "" : ",") + p;
    args.push_back("--port_list=" + list);
  }
  args.push_back("--single_process");
  args.push_back("--gtest_filter=" + c.filter);
  if (!c.output.empty()) args.push_back("--gtest_output=" + c.output);

  std::vector<char*> c_argv;
  for (auto& s : args) c_argv.push_back(&s[0]);
  c_argv.push_back(nullptr);

  (void)std::fflush(stdout);
  (void)std::fflush(stderr);

  sigset_t block_set, prev_set;
  sigemptyset(&block_set);
  sigaddset(&block_set, SIGINT);
  sigaddset(&block_set, SIGTERM);
  sigprocmask(SIG_BLOCK, &block_set, &prev_set);

  const pid_t pid = fork();
  if (pid < 0) {
    sigprocmask(SIG_SETMASK, &prev_set, nullptr);
    err("fork() failed for phase '%s': %s\n", label.c_str(), std::strerror(errno));
    return -1;
  }
  if (pid == 0) {
    (void)signal(SIGINT, SIG_DFL);
    (void)signal(SIGTERM, SIG_DFL);
    sigprocmask(SIG_SETMASK, &prev_set, nullptr);
    unsetenv("GTEST_FILTER");
    unsetenv("GTEST_OUTPUT");
    for (const auto& kv : c.env) setenv(kv.first.c_str(), kv.second.c_str(), 1);
    execv(c_argv[0], c_argv.data());
    _exit(127);
  }

  g_active_child_pid = pid;
  sigprocmask(SIG_SETMASK, &prev_set, nullptr);
  if (g_caught_signal != 0) kill(pid, static_cast<int>(g_caught_signal));

  const time_t deadline = c.timeout_s ? time(nullptr) + c.timeout_s : 0;
  time_t killed = 0;
  int status = 0;
  while (true) {
    const pid_t r = waitpid(pid, &status, deadline ? WNOHANG : 0);
    if (r == pid) break;
    if (r < 0 && errno != EINTR) {
      g_active_child_pid = 0;
      err("waitpid() failed for phase '%s': %s\n", label.c_str(), std::strerror(errno));
      return -1;
    }
    if (r < 0 && g_caught_signal != 0) kill(pid, static_cast<int>(g_caught_signal));
    if (deadline && !killed && time(nullptr) >= deadline) {
      err("Phase '%s' did not end in %d s; stopping it\n", label.c_str(), c.timeout_s);
      kill(pid, SIGTERM);
      killed = time(nullptr);
    }
    if (killed && time(nullptr) >= killed + 30) kill(pid, SIGKILL);
    if (deadline) usleep(100 * 1000);
  }
  g_active_child_pid = 0;

  if (WIFEXITED(status)) return WEXITSTATUS(status);
  if (WIFSIGNALED(status)) {
    err("Phase '%s' terminated by signal %d\n", label.c_str(), WTERMSIG(status));
    return 128 + WTERMSIG(status);
  }
  return -1;
}

/* A GoogleTest JSON result that fails each case, for cases that wrote no result. */
void write_failed_json(const std::string& output, const std::vector<std::string>& cases,
                       const std::string& why) {
  for (const auto& c : cases) err("[  FAILED  ] %s: %s\n", c.c_str(), why.c_str());
  if (output.rfind("json:", 0) != 0) return;
  FILE* f = fopen(output.substr(5).c_str(), "w");
  if (!f) return;
  (void)fprintf(f, "{\"name\": \"AllTests\", \"testsuites\": [");
  for (size_t i = 0; i < cases.size(); ++i) {
    const std::string suite = cases[i].substr(0, cases[i].find('.'));
    const std::string name = cases[i].substr(cases[i].find('.') + 1);
    (void)fprintf(
        f,
        "%s\n{\"name\": \"%s\", \"testsuite\": [{\"name\": \"%s\", \"classname\": "
        "\"%s\", \"status\": \"RUN\", \"result\": \"COMPLETED\", \"time\": \"0s\", "
        "\"failures\": [{\"failure\": \"%s\", \"type\": \"\"}]}]}",
        i ? "," : "", suite.c_str(), name.c_str(), suite.c_str(), why.c_str());
  }
  (void)fprintf(f, "\n]}\n");
  (void)fclose(f);
}

/* The --gtest_output of a child: the run's own, with ".<idx>.<tag>" before the end. */
std::string child_output(const std::vector<std::string>& orig_argv,
                         const std::string& part) {
  std::string spec;
  for (size_t i = 1; i < orig_argv.size(); ++i) {
    const std::string& a = orig_argv[i];
    if (a.rfind("--gtest_output=", 0) == 0) spec = a.substr(strlen("--gtest_output="));
    if (a == "--gtest_output" && i + 1 < orig_argv.size()) spec = orig_argv[i + 1];
  }
  if (spec.empty() && getenv("GTEST_OUTPUT")) spec = getenv("GTEST_OUTPUT");
  if (spec.empty()) return "";
  const size_t slash = spec.rfind('/');
  const size_t dot = spec.rfind('.');
  if (dot == std::string::npos || (slash != std::string::npos && dot < slash))
    return spec + part;
  return spec.substr(0, dot) + part + spec.substr(dot);
}

/* The lowest link speed of the PFs of the ports, for MTL_TEST_REQUIRE_LINK_BPS. */
void set_link_mbps(const struct st_tests_context* ctx) {
  long mbps = 0;
  for (int i = 0; i < ctx->para.num_ports && i < MTL_PORT_MAX; i++) {
    std::string pf = pf_of(ctx->para.port[i]);
    if (pf.empty() && is_pci(ctx->para.port[i])) pf = ctx->para.port[i];
    DIR* dir = pf.empty() ? nullptr : opendir((sysfs_dev(pf) + "/net").c_str());
    if (!dir) continue;
    for (const dirent* e = readdir(dir); e; e = readdir(dir)) {
      if (e->d_name[0] == '.') continue;
      const long speed =
          atol(read_line(sysfs_dev(pf) + "/net/" + e->d_name + "/speed").c_str());
      if (speed > 0 && (!mbps || speed < mbps)) mbps = speed;
      break;
    }
    closedir(dir);
  }
  if (mbps > 0) setenv("MTL_TEST_LINK_MBPS", std::to_string(mbps).c_str(), 0);
}

/* The shared cases of each suite and setup in one process, then each NoCtxTest case in a
 * new process, one after the other. With --nic each process gets the ports of its setup,
 * and a case whose setup this run does not give fails without a process; without it
 * each process gets the given ports. */
int run_processes(struct st_tests_context* ctx,
                  const std::vector<std::string>& orig_argv) {
  std::vector<Decision> plan;
  if (!decide(&plan)) return 1;
  const bool card = active_card() != nullptr;
  auto setups = available_setups(ctx);
  setups["given"] = {};
  if (card) {
    set_link_mbps(ctx);
    setenv("NOCTX_REQUIRE_STRICT", "1", 0);
  }

  struct Phase {
    std::string label, setup;
    std::vector<std::string> cases;
    bool isolated = false, own = false;
  };
  std::vector<Phase> phases;
  /* One process for each suite: a port has MT_MAX_RL_ITEMS (128) RL shapers in a
   * process, and the 288 vf_pair cases in one process used them all on e830. */
  for (const char* setup :
       {"given", "vf_pair", "cross_pf_quad", "pf_pair", "kernel_lo"}) {
    for (const auto& d : plan) {
      if ((card ? d.setup : "given") != setup || d.suite == "NoCtxTest") continue;
      if (phases.empty() || phases.back().label != d.suite ||
          phases.back().setup != setup)
        phases.push_back({d.suite, setup, {}, false, false});
      phases.back().cases.push_back(d.name);
    }
  }
  for (const auto& d : plan)
    if (d.suite == "NoCtxTest")
      phases.push_back(
          {d.name, card ? d.setup : "given", {d.name}, card && d.isolated, true});

  g_active_child_pid = 0;
  g_caught_signal = 0;
  struct sigaction sa = {};
  sa.sa_handler = multi_phase_signal_handler;
  sigemptyset(&sa.sa_mask);
  struct sigaction prev_int = {}, prev_term = {};
  sigaction(SIGINT, &sa, &prev_int);
  sigaction(SIGTERM, &sa, &prev_term);

  /* The result files of an earlier run into the same directory: the report reads each
   * file there, and a phase that dies writes no file over its old one. */
  const std::string old_results = child_output(orig_argv, ".[0-9]*.*");
  glob_t old = {};
  if (!old_results.empty() &&
      glob(old_results.substr(old_results.find(':') + 1).c_str(), 0, nullptr, &old) == 0)
    for (size_t i = 0; i < old.gl_pathc; i++) (void)unlink(old.gl_pathv[i]);
  globfree(&old);

  int overall_rc = 0;
  size_t idx = 0;
  for (const auto& ph : phases) {
    if (g_caught_signal != 0) break;
    const std::string output =
        child_output(orig_argv, "." + std::to_string(++idx) + "." + ph.setup);
    Decision d;
    d.setup = ph.setup;
    d.isolated = ph.isolated;
    const std::string why = missing_setup(d, setups);
    if (!why.empty()) {
      write_failed_json(
          output, ph.cases,
          std::string(active_card()->name) + " must pass " + ph.setup + ": " + why);
      overall_rc = 1;
      continue;
    }
    Child c;
    c.ports = setups.at(ph.setup);
    for (const auto& name : ph.cases) c.filter += (c.filter.empty() ? "" : ":") + name;
    c.output = output;
    c.timeout_s = ph.own ? kOwnCaseTimeoutS : kSharedPhaseTimeoutS;
    /* With no root, the case runs on the isolated lcores of the account, or skips. */
    if (ph.isolated && geteuid() != 0 && lcore_isolation_error().empty())
      c.env["MTL_CPU_ISOLATION"] = "exclusive";
    if (ph.isolated && geteuid() == 0) {
      c.wrapper = {getenv("MTL_ISOLATE_SH"), "--"};
      c.env["MTL_ISOLATE"] = "require";
      /* CPUs on the nodes of the TX ports; the RX ports are timed by their NIC. */
      for (size_t i = 0; i < c.ports.size(); i++) {
        std::string& v = c.env[i % 2 ? "MTL_ISOLATE_MEM_PORTS" : "MTL_ISOLATE_PORTS"];
        v += (v.empty() ? "" : ",") + c.ports[i];
      }
    }
    info("=== KahawaiTest phase %zu: %s on %s%s ===\n", idx, ph.label.c_str(),
         ph.setup.c_str(), ph.isolated ? ", isolated" : "");
    const int rc = spawn_child(orig_argv, c, ph.label);
    if (rc != 0) overall_rc = 1;
    if (rc != 0 && !output.empty() &&
        access(output.substr(output.find(':') + 1).c_str(), F_OK))
      write_failed_json(output, ph.cases,
                        "the process ended with " + std::to_string(rc) +
                            " before it wrote a result; see the log");
    if (rc != 0 && testing::GTEST_FLAG(fail_fast)) break;
  }

  sigaction(SIGINT, &prev_int, nullptr);
  sigaction(SIGTERM, &prev_term, nullptr);
  if (g_caught_signal != 0) return 128 + static_cast<int>(g_caught_signal);
  return overall_rc;
}

#endif /* !WINDOWSENV */

struct RunPlan {
  bool has_shared = false;
  bool needs_dma = false;
  std::vector<std::string> own_cases;
};

RunPlan build_run_plan() {
  RunPlan plan;
  std::vector<Decision> cases;
  decide(&cases);
  for (const auto& d : cases) {
    if (d.suite == "NoCtxTest") {
      plan.own_cases.push_back(d.name);
    } else {
      plan.has_shared = true;
      if (d.suite == "Dma" || d.suite == "Cvt" || d.suite == "St20_rx")
        plan.needs_dma = true;
    }
  }
  return plan;
}

}  // namespace

int check_card_ports(const struct st_tests_context* ctx) {
  const Card* card = active_card();
  for (int i = 0; card && i < ctx->para.num_ports; i++) {
    const std::string port = ctx->para.port[i];
    const std::string pf = pf_of(port);
    const std::string id = read_line(sysfs_dev(pf.empty() ? port : pf) + "/device");
    /* Only a port that is not PCI (kernel:, native_af_xdp:, ...) has no device ID. */
    if (id.empty() && mtl_pmd_by_port_name(port.c_str()) == MTL_PMD_DPDK_USER) {
      err("%s, no device ID for the PCI port %s\n", __func__, port.c_str());
      return -EINVAL;
    }
    if (!id.empty() && !strstr(card->pci_ids, (" " + id + " ").c_str())) {
      err("%s, port %s is the device %s, not an %s\n", __func__, port.c_str(), id.c_str(),
          card->name);
      return -EINVAL;
    }
  }
  return 0;
}

int select_cases(struct st_tests_context* ctx) {
  std::vector<Decision> plan;
  if (!decide(&plan)) return -EINVAL;
  std::string selected;
  std::map<std::string, int> left_out;
  for (const auto& d : plan) {
    if (d.why.empty() && d.setup != "kernel_lo")
      selected += (selected.empty() ? "" : ":") + d.name;
    if (!d.why.empty()) left_out[d.why]++;
  }
  /* stderr: --gtest_list_tests prints the selection on stdout. */
  for (const auto& kv : left_out)
    if (!ctx->single_process)
      (void)fprintf(stderr, "Left out: %d cases: %s; --list_plan names them\n", kv.second,
                    kv.first.c_str());
  testing::GTEST_FLAG(filter) = selected.empty() ? "-*" : selected;
  return 0;
}

void print_plan(const struct st_tests_context* ctx) {
  std::vector<Decision> plan;
  if (!decide(&plan)) return;
  const auto setups = available_setups(ctx);
  for (const auto& d : plan) {
    std::string what = d.why.empty() ? "run" : "left out: " + d.why;
    if (d.why.empty() && !active_card()) what = "run on the given ports";
    if (d.why.empty() && active_card() && ctx->para.num_ports > 0) {
      const std::string why = missing_setup(d, setups);
      if (!why.empty()) what = "fail: " + why;
    }
    if (d.isolated && what == "run") what = "run in an isolated CPU partition";
    const char* bug = find_test_bug(d.suite.c_str(), d.name.c_str() + d.suite.size() + 1);
    if (bug && d.why.empty()) what += ", known bug " + std::string(bug);
    const TestMark* m =
        find_test_mark(d.suite.c_str(), d.name.c_str() + d.suite.size() + 1);
    printf("%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n", d.name.c_str(), d.setup.c_str(),
           what.c_str(), d.needs.c_str(), m ? m->api : "", m ? m->feature : "",
           m ? m->checks : "", m ? m->summary : "");
  }
}

int run_unified_tests(struct st_tests_context* ctx,
                      const std::vector<std::string>& orig_argv) {
#ifndef WINDOWSENV
  if (active_card() && !ctx->single_process) {
    if (!validate_ports(ctx)) return 1;
    return run_processes(ctx, orig_argv);
  }
#endif
  const RunPlan plan = build_run_plan();
  if (!plan.has_shared && plan.own_cases.empty()) return RUN_ALL_TESTS();

  /* Single-process fast path: shared suites only or one NoCtxTest case. */
  if (plan.own_cases.empty()) return run_shared_phase(ctx, plan.needs_dma);
  if (!plan.has_shared && plan.own_cases.size() == 1) return run_own_phase(ctx);

  /* Multiple own-ctx tests or mixed suites require separate processes because
   * DPDK EAL cannot initialize twice in one process. */
  if (ctx->single_process) {
    err("Cannot run mixed or multiple NoCtxTest cases inside --single_process\n");
    return 1;
  }
#ifdef WINDOWSENV
  (void)orig_argv;
  err("Running multiple NoCtxTest cases or mixed suites in one invocation requires POSIX "
      "process spawning; filter to one NoCtxTest case or shared suites only.\n");
  return 1;
#else
  if (!validate_ports(ctx)) return 1;
  return run_processes(ctx, orig_argv);
#endif
}

}  // namespace mtl_test
