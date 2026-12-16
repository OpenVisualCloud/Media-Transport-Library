/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2022 Intel Corporation
 */

#include "tests.hpp"

#include <arpa/inet.h>
#include <getopt.h>
#include <json-c/json.h>

#include <string>
#include <vector>

#include "harness/cards.hpp"
#include "harness/test_marks.hpp"
#include "log.h"
#include "test_runtime.hpp"

enum test_args_cmd {
  TEST_ARG_UNKNOWN = 0,
  TEST_ARG_P_PORT = 0x100, /* start from end of ascii */
  TEST_ARG_R_PORT,
  TEST_ARG_P_SIP,
  TEST_ARG_PORT_LIST,
  TEST_ARG_LCORES,
  TEST_ARG_LOG_LEVEL,
  TEST_ARG_DMA_DEV,
  TEST_ARG_AF_XDP_ZC_DISABLE,
  TEST_ARG_DHCP,
  TEST_ARG_SPR_TUNING,
  TEST_ARG_SINGLE_PROCESS,
  TEST_ARG_NB_RX_DESC,
  TEST_ARG_NIC,
  TEST_ARG_PR,
  TEST_ARG_LIST_PLAN,
  TEST_ARG_COMPAT_ALIAS_NOARG,
  TEST_ARG_REMOVED_NOARG,
  TEST_ARG_REMOVED_ARG,
};

static const char* removed_flag_replacement(const char* name) {
  if (!strcmp(name, "pacing_way") || !strcmp(name, "tsc") || !strcmp(name, "iova_mode") ||
      !strcmp(name, "rss_mode") || !strcmp(name, "multi_src_port")) {
    return "run NoCtxTest.init_mode_pacing_* / init_mode_iova_pa_*";
  }
  if (!strcmp(name, "hdr_split")) {
    return "run NoCtxTest.init_mode_st20_rx_hdr_split";
  }
  if (!strcmp(name, "ptp")) {
    return "run NoCtxTest.init_mode_hw_ptp_clock";
  }
  if (!strcmp(name, "queue_cnt")) {
    return "run NoCtxTest.tx_queue_cnt_24 or NoCtxTest.init_*_queues";
  }
  if (!strcmp(name, "rx_mono_pool") || !strcmp(name, "tx_mono_pool") ||
      !strcmp(name, "mono_pool") || !strcmp(name, "tx_no_chain") ||
      !strcmp(name, "rx_separate_lcore")) {
    return "run NoCtxTest.init_mode_mono_pool_no_chain_sep_lcore or "
           "NoCtxTest.st20p_*mono_pool*";
  }
  if (!strcmp(name, "cni_thread") || !strcmp(name, "tasklet_thread") ||
      !strcmp(name, "nb_tx_desc")) {
    return "run NoCtxTest.init_mode_cni_tasklet_thread_desc";
  }
  if (!strcmp(name, "migrate_enable") || !strcmp(name, "migrate_disable") ||
      !strcmp(name, "sch_session_quota") || !strcmp(name, "allow_across_numa_core")) {
    return "run NoCtxTest.init_mode_migrate_quota_across_numa";
  }
  if (!strcmp(name, "rxtx_simd_512")) {
    return "run NoCtxTest.init_mode_rxtx_simd_512";
  }
  if (!strcmp(name, "dma_auto")) {
    return "DMA devices are probed automatically; use --dma_dev to specify explicit BDFs";
  }
  if (!strcmp(name, "audio_tx_pacing")) {
    return "run St30_tx.audio_pacing_ways";
  }
  if (!strcmp(name, "level")) {
    return "all compiled cases run by default; use --gtest_filter or --nic";
  }
  return "use --gtest_filter=NoCtxTest.init_mode_*";
}

static struct option test_args_options[] = {
    {"p_port", required_argument, nullptr, TEST_ARG_P_PORT},
    {"r_port", required_argument, nullptr, TEST_ARG_R_PORT},
    {"p_sip", required_argument, nullptr, TEST_ARG_P_SIP},
    {"port_list", required_argument, nullptr, TEST_ARG_PORT_LIST},
    {"lcores", required_argument, nullptr, TEST_ARG_LCORES},
    {"log_level", required_argument, nullptr, TEST_ARG_LOG_LEVEL},
    {"dma_dev", required_argument, nullptr, TEST_ARG_DMA_DEV},
    {"afxdp_zc_disable", no_argument, nullptr, TEST_ARG_AF_XDP_ZC_DISABLE},
    {"dhcp", no_argument, nullptr, TEST_ARG_DHCP},
    {"spr_tuning", required_argument, nullptr, TEST_ARG_SPR_TUNING},
    {"single_process", no_argument, nullptr, TEST_ARG_SINGLE_PROCESS},
    {"nb_rx_desc", required_argument, nullptr, TEST_ARG_NB_RX_DESC},
    {"nic", required_argument, nullptr, TEST_ARG_NIC},
    {"pr", no_argument, nullptr, TEST_ARG_PR},
    {"list_plan", no_argument, nullptr, TEST_ARG_LIST_PLAN},
    /* Compatibility aliases whose requested behavior is already always enabled. */
    {"auto_start_stop", no_argument, nullptr, TEST_ARG_COMPAT_ALIAS_NOARG},
    {"no_ctx_tests", no_argument, nullptr, TEST_ARG_COMPAT_ALIAS_NOARG},
    /* Removed mode flags: rejected with an error naming the replacement test/profile. */
    {"tsc", no_argument, nullptr, TEST_ARG_REMOVED_NOARG},
    {"multi_src_port", no_argument, nullptr, TEST_ARG_REMOVED_NOARG},
    {"hdr_split", no_argument, nullptr, TEST_ARG_REMOVED_NOARG},
    {"ptp", no_argument, nullptr, TEST_ARG_REMOVED_NOARG},
    {"rx_mono_pool", no_argument, nullptr, TEST_ARG_REMOVED_NOARG},
    {"tx_mono_pool", no_argument, nullptr, TEST_ARG_REMOVED_NOARG},
    {"mono_pool", no_argument, nullptr, TEST_ARG_REMOVED_NOARG},
    {"tx_no_chain", no_argument, nullptr, TEST_ARG_REMOVED_NOARG},
    {"rx_separate_lcore", no_argument, nullptr, TEST_ARG_REMOVED_NOARG},
    {"cni_thread", no_argument, nullptr, TEST_ARG_REMOVED_NOARG},
    {"tasklet_thread", no_argument, nullptr, TEST_ARG_REMOVED_NOARG},
    {"migrate_enable", no_argument, nullptr, TEST_ARG_REMOVED_NOARG},
    {"migrate_disable", no_argument, nullptr, TEST_ARG_REMOVED_NOARG},
    {"allow_across_numa_core", no_argument, nullptr, TEST_ARG_REMOVED_NOARG},
    {"rxtx_simd_512", no_argument, nullptr, TEST_ARG_REMOVED_NOARG},
    {"dma_auto", no_argument, nullptr, TEST_ARG_REMOVED_NOARG},
    {"mcast_only", no_argument, nullptr, TEST_ARG_REMOVED_NOARG},
    {"level", required_argument, nullptr, TEST_ARG_REMOVED_ARG},
    {"iova_mode", required_argument, nullptr, TEST_ARG_REMOVED_ARG},
    {"pacing_way", required_argument, nullptr, TEST_ARG_REMOVED_ARG},
    {"rss_mode", required_argument, nullptr, TEST_ARG_REMOVED_ARG},
    {"queue_cnt", required_argument, nullptr, TEST_ARG_REMOVED_ARG},
    {"nb_tx_desc", required_argument, nullptr, TEST_ARG_REMOVED_ARG},
    {"sch_session_quota", required_argument, nullptr, TEST_ARG_REMOVED_ARG},
    {"audio_tx_pacing", required_argument, nullptr, TEST_ARG_REMOVED_ARG},
    {nullptr, 0, nullptr, 0}};

static struct st_tests_context* g_test_ctx;

struct st_tests_context* st_test_ctx(void) {
  return g_test_ctx;
}

static int test_args_dma_dev(struct mtl_init_params* p, const char* in_dev) {
  if (!in_dev) return -EIO;
  char devs[128] = {0};
  snprintf(devs, 128 - 1, "%s", in_dev);

  dbg("%s, dev list %s\n", __func__, devs);
  char* next_dev = strtok(devs, ",");
  while (next_dev && (p->num_dma_dev_port < MTL_DMA_DEV_MAX)) {
    dbg("next_dev: %s\n", next_dev);
    snprintf(p->dma_dev_port[p->num_dma_dev_port], MTL_PORT_MAX_LEN - 1, "%s", next_dev);
    p->num_dma_dev_port++;
    next_dev = strtok(NULL, ",");
  }
  return 0;
}

static void test_parse_port_list(struct mtl_init_params* p, const char* in_list) {
  if (!in_list) return;
  char list[MTL_PORT_MAX * MTL_PORT_MAX_LEN] = {0};
  snprintf(list, sizeof(list) - 1, "%s", in_list);

  dbg("%s, port list %s\n", __func__, list);
  memset(p->port, 0, sizeof(p->port));
  p->num_ports = 0;
  char* next_port = strtok(list, ",");
  while (next_port && (p->num_ports < MTL_PORT_MAX)) {
    dbg("next_port: %s\n", next_port);
    snprintf(p->port[p->num_ports], MTL_PORT_MAX_LEN - 1, "%s", next_port);
    p->num_ports++;
    next_port = strtok(NULL, ",");
  }
}

static int test_parse_args(struct st_tests_context* ctx, struct mtl_init_params* p,
                           int argc, char** argv) {
  int cmd = -1, opt_idx = 0;

  while (1) {
    cmd = getopt_long_only(argc, argv, "hv", test_args_options, &opt_idx);
    if (cmd == -1) break;
    dbg("%s, cmd %d %s\n", __func__, cmd, optarg ? optarg : "");

    switch (cmd) {
      case TEST_ARG_P_PORT:
        snprintf(p->port[MTL_PORT_P], sizeof(p->port[MTL_PORT_P]), "%s", optarg);
        if (p->num_ports < MTL_PORT_P + 1) p->num_ports = MTL_PORT_P + 1;
        break;
      case TEST_ARG_R_PORT:
        snprintf(p->port[MTL_PORT_R], sizeof(p->port[MTL_PORT_R]), "%s", optarg);
        if (p->num_ports < MTL_PORT_R + 1) p->num_ports = MTL_PORT_R + 1;
        break;
      case TEST_ARG_P_SIP:
        if (inet_pton(AF_INET, optarg, mtl_p_sip_addr(p)) != 1) {
          err("%s, invalid --p_sip IPv4 address '%s'\n", __func__, optarg);
          return -EINVAL;
        }
        ctx->user_p_sip = true;
        break;
      case TEST_ARG_PORT_LIST:
        test_parse_port_list(p, optarg);
        break;
      case TEST_ARG_LCORES:
        p->lcores = optarg;
        break;
      case TEST_ARG_DMA_DEV:
        test_args_dma_dev(p, optarg);
        break;
      case TEST_ARG_LOG_LEVEL:
        if (!strcmp(optarg, "debug")) {
          p->log_level = MTL_LOG_LEVEL_DEBUG;
          ctx->user_log_level = true;
        } else if (!strcmp(optarg, "info")) {
          p->log_level = MTL_LOG_LEVEL_INFO;
          ctx->user_log_level = true;
        } else if (!strcmp(optarg, "notice")) {
          p->log_level = MTL_LOG_LEVEL_NOTICE;
          ctx->user_log_level = true;
        } else if (!strcmp(optarg, "warning")) {
          p->log_level = MTL_LOG_LEVEL_WARNING;
          ctx->user_log_level = true;
        } else if (!strcmp(optarg, "error")) {
          p->log_level = MTL_LOG_LEVEL_ERR;
          ctx->user_log_level = true;
        } else {
          err("%s, unknown log level %s\n", __func__, optarg);
          return -EINVAL;
        }
        break;
      case TEST_ARG_AF_XDP_ZC_DISABLE:
        p->flags |= MTL_FLAG_AF_XDP_ZC_DISABLE;
        break;
      case TEST_ARG_DHCP:
        for (int port = 0; port < MTL_PORT_MAX; ++port)
          p->net_proto[port] = MTL_PROTO_DHCP;
        ctx->dhcp = true;
        break;
      case TEST_ARG_SPR_TUNING:
        p->flags &= ~(MTL_FLAG_SPR_TUNING_ON | MTL_FLAG_SPR_TUNING_OFF);
        if (!strcmp(optarg, "on"))
          p->flags |= MTL_FLAG_SPR_TUNING_ON;
        else if (!strcmp(optarg, "off"))
          p->flags |= MTL_FLAG_SPR_TUNING_OFF;
        else if (strcmp(optarg, "auto")) {
          err("%s, unknown spr tuning %s, use auto, on or off\n", __func__, optarg);
          return -EINVAL;
        }
        break;
      case TEST_ARG_SINGLE_PROCESS:
        ctx->single_process = true;
        break;
      case TEST_ARG_NB_RX_DESC:
        p->nb_rx_desc = atoi(optarg);
        break;
      case TEST_ARG_NIC:
        for (const auto& card : mtl_test::kCards)
          if (!strcmp(optarg, card.name)) mtl_test::active_card() = &card;
        if (!mtl_test::active_card()) {
          err("%s, unknown nic %s, use e810, e830, e830_pf or e835\n", __func__, optarg);
          return -EINVAL;
        }
        break;
      case TEST_ARG_PR:
        mtl_test::pr_only() = true;
        break;
      case TEST_ARG_LIST_PLAN: /* main() reads it */
        break;
      case TEST_ARG_COMPAT_ALIAS_NOARG:
        warn("%s, option --%s is always enabled by default\n", __func__,
             test_args_options[opt_idx].name);
        break;
      case TEST_ARG_REMOVED_NOARG:
      case TEST_ARG_REMOVED_ARG:
        err("%s, option --%s was removed: %s\n", __func__,
            test_args_options[opt_idx].name,
            removed_flag_replacement(test_args_options[opt_idx].name));
        return -EINVAL;
      case '?':
      default:
        err("%s, invalid or unknown option\n", __func__);
        return -EINVAL;
    }
  };

  if (optind < argc) {
    err("%s, unexpected argument '%s'\n", __func__, argv[optind]);
    return -EINVAL;
  }

  return 0;
}

static void test_random_ip(struct st_tests_context* ctx) {
  struct mtl_init_params* p = &ctx->para;
  uint8_t* p_ip = mtl_p_sip_addr(p);

  srand(static_cast<unsigned int>(st_test_get_monotonic_time()));

  /* Only generate random IP if user didn't specify one */
  if (!ctx->user_p_sip) {
    p_ip[0] = 197;
    p_ip[1] = rand() % 0xFF;
    p_ip[2] = rand() % 0xFF;
    p_ip[3] = 1;
  }

  /* Give each port after the primary one address in the primary subnet. The
     host octet counts up from the primary one, and stays in 1..254 so no port
     takes the network or the broadcast address. It must come from the primary
     host octet, not from p_ip[0]: with a --p_sip the first octet is the user's
     network, so p_ip[0] + i collides with the primary address as soon as the
     two happen to be equal, and mt_user_params_check rejects the run with
     "same ip ... for port 1 and 0". */
  for (int i = MTL_PORT_R; i < p->num_ports && i < MTL_PORT_MAX && p->port[i][0] != '\0';
       i++) {
    p->sip_addr[i][0] = p_ip[0];
    p->sip_addr[i][1] = p_ip[1];
    p->sip_addr[i][2] = p_ip[2];
    p->sip_addr[i][3] = (uint8_t)((p_ip[3] - 1 + i) % 254 + 1);
  }

  uint8_t* p_ip_multicast = ctx->mcast_ip_addr[MTL_PORT_P];
  uint8_t* r_ip_multicast = ctx->mcast_ip_addr[MTL_PORT_R];

  p_ip_multicast[0] = 239;
  p_ip_multicast[1] = p->sip_addr[MTL_PORT_P][1];
  p_ip_multicast[2] = p->sip_addr[MTL_PORT_P][2];
  p_ip_multicast[3] = p->sip_addr[MTL_PORT_P][3];
  const uint8_t base = p_ip_multicast[3];
  r_ip_multicast[0] = p_ip_multicast[0];
  r_ip_multicast[1] = p_ip_multicast[1];
  r_ip_multicast[2] = p_ip_multicast[2];
  r_ip_multicast[3] = static_cast<uint8_t>(((base + 253 + 1) % 254) + 1);
}

static uint64_t test_ptp_from_real_time(void* priv) {
  auto* ctx = static_cast<struct st_tests_context*>(priv);
  const uint64_t now = st_test_get_realtime_ns();
  __atomic_store_n(&ctx->ptp_time, now, __ATOMIC_RELEASE);
  return now;
}

static void test_ctx_init(struct st_tests_context* ctx) {
  struct mtl_init_params* p = &ctx->para;

  memset(p, 0x0, sizeof(*p));
  p->flags = MTL_FLAG_BIND_NUMA; /* default bind to numa */
  p->flags |= MTL_FLAG_RANDOM_SRC_PORT;
  p->flags |= MTL_FLAG_CNI_TASKLET; /* for rtcp test */
  p->flags |= MTL_FLAG_DEV_AUTO_START_STOP;
  p->log_level = MTL_LOG_LEVEL_ERR;
  p->priv = ctx;
  p->ptp_get_time_fn = test_ptp_from_real_time;
  for (int i = 0; i < MTL_PORT_MAX; i++) {
    p->tx_queues_cnt[i] = 16;
    p->rx_queues_cnt[i] = 16;
  }

  /* by default don't limit cores */
  p->lcores = NULL;
}

static void test_ctx_uinit(struct st_tests_context* ctx) {
  if (ctx->handle) {
    mtl_uninit(ctx->handle);
    ctx->handle = NULL;
  }
  st_test_free(ctx);
}

static void print_usage(const char* prog) {
  printf(
      "\nMTL Integration Test Options (%s):\n"
      "  --p_port <bdf|kernel:lo>   Primary port (default TX / port 0)\n"
      "  --r_port <bdf|kernel:lo>   Secondary port (default RX / port 1)\n"
      "  --port_list <p0,p1,...>    Comma-separated port list\n"
      "  --p_sip <ip>               Primary port source IPv4 address\n"
      "  --dma_dev <bdf,...>        Explicit DMA device BDF(s) (auto-probed when "
      "needed)\n"
      "  --lcores <list>            Explicit CPU lcore list\n"
      "  --log_level <level>        debug|info|notice|warning|error\n"
      "  --dhcp                     Use DHCP for port IP addresses\n"
      "  --afxdp_zc_disable         Disable AF_XDP zero-copy mode\n"
      "  --spr_tuning <auto|on|off> Override Sapphire/Emerald/Granite Rapids tuning\n"
      "  --nb_rx_desc <n>           RX descriptor ring size of each queue\n"
      "  --nic <card>               The CI job of a card (e810, e830, e830_pf, e835):\n"
      "                             check the ports, run the cases that it must pass,\n"
      "                             each on its setup (harness/cards.hpp)\n"
      "  --pr                       Only the cases of a pull request\n"
      "  --list_plan                Print each case: setup, what this run does with it "
      "and why,\n"
      "                             needs, api, feature, checks, summary; no hardware "
      "setup\n"
      "  --help                     Show GoogleTest and KahawaiTest options\n"
      "\nExecution modes (IOVA, pacing, RSS, queues, PTP, hdr_split, init flags) are\n"
      "tested directly by self-contained NoCtxTest cases. Mode selection is automatic:\n"
      "shared suites share one mtl_init(); NoCtxTest cases run in their own clean\n"
      "process.\n",
      prog ? prog : "KahawaiTest");
}

std::vector<std::string> st_test_plugins_unload(mtl_handle st) {
  const char* cfg_path = getenv("KAHAWAI_CFG_PATH");
  json_object* root = json_object_from_file(cfg_path ? cfg_path : "kahawai.json");
  json_object* plugins = nullptr;
  std::vector<std::string> paths;

  if (!root) return paths;
  if (json_object_object_get_ex(root, "plugins", &plugins) &&
      json_object_get_type(plugins) == json_type_array) {
    for (size_t i = 0; i < json_object_array_length(plugins); i++) {
      json_object* enabled = nullptr;
      json_object* path = nullptr;
      json_object* plugin = json_object_array_get_idx(plugins, i);
      if (json_object_object_get_ex(plugin, "enabled", &enabled) &&
          !json_object_get_boolean(enabled))
        continue;
      if (!json_object_object_get_ex(plugin, "path", &path)) continue;
      if (!st_plugin_unregister(st, json_object_get_string(path)))
        paths.push_back(json_object_get_string(path));
    }
  }
  json_object_put(root);
  return paths;
}

void st_test_plugins_reload(mtl_handle st, const std::vector<std::string>& paths) {
  for (const auto& path : paths) EXPECT_EQ(st_plugin_register(st, path.c_str()), 0);
}

GTEST_API_ int main(int argc, char** argv) {
  /* The children of a --nic run get these arguments too, so one rule reads a value. */
  std::vector<std::string> norm_args;
  norm_args.reserve(static_cast<size_t>(argc));
  if (argc > 0) {
    norm_args.emplace_back(argv[0]);
  }
  for (int i = 1; i < argc; ++i) {
    if ((strcmp(argv[i], "--gtest_filter") == 0 ||
         strcmp(argv[i], "--gtest_output") == 0) &&
        i + 1 < argc && strncmp(argv[i + 1], "--", 2) != 0) {
      norm_args.emplace_back(std::string(argv[i]) + "=" + argv[i + 1]);
      ++i;
    } else {
      norm_args.emplace_back(argv[i]);
    }
  }
  std::vector<char*> norm_argv;
  norm_argv.reserve(norm_args.size() + 1);
  for (auto& arg : norm_args) {
    norm_argv.push_back(&arg[0]);
  }
  norm_argv.push_back(nullptr);
  int norm_argc = static_cast<int>(norm_args.size());

  bool help_requested = false;
  bool list_plan_requested = false;
  for (int i = 1; i < norm_argc; ++i) {
    if (strcmp(norm_argv[i], "--help") == 0 || strcmp(norm_argv[i], "-h") == 0 ||
        strcmp(norm_argv[i], "-?") == 0 || strcmp(norm_argv[i], "--gtest_help") == 0) {
      help_requested = true;
    } else if (strcmp(norm_argv[i], "--list_plan") == 0) {
      list_plan_requested = true;
    }
  }

  testing::InitGoogleTest(&norm_argc, norm_argv.data());
  if (help_requested) {
    print_usage(norm_argc > 0 ? norm_argv[0] : "KahawaiTest");
    return 0;
  }
  /* A repeat keeps the results of its last round only, so a failure can go unseen. */
  if (testing::GTEST_FLAG(repeat) != 1) {
    err("%s, --gtest_repeat and GTEST_REPEAT are not supported: run KahawaiTest again\n",
        __func__);
    return 2;
  }
  auto* ctx = static_cast<struct st_tests_context*>(
      st_test_zmalloc(sizeof(struct st_tests_context)));
  if (!ctx) {
    err("%s, ctx alloc fail\n", __func__);
    return 1;
  }

  test_ctx_init(ctx);
  if (test_parse_args(ctx, &ctx->para, norm_argc, norm_argv.data()) < 0 ||
      mtl_test::check_card_ports(ctx) < 0 ||
      (!list_plan_requested && (mtl_test::active_card() || mtl_test::pr_only()) &&
       mtl_test::select_cases(ctx) < 0)) {
    test_ctx_uinit(ctx);
    return 2;
  }
  if (list_plan_requested) {
    mtl_test::print_plan(ctx);
    test_ctx_uinit(ctx);
    return 0;
  }
  if (testing::GTEST_FLAG(list_tests)) {
    test_ctx_uinit(ctx);
    return RUN_ALL_TESTS();
  }
  testing::UnitTest::GetInstance()->listeners().Append(new mtl_test::TestMarkListener());
  test_random_ip(ctx);
  g_test_ctx = ctx;

  const int ret = mtl_test::run_unified_tests(ctx, norm_args);
  g_test_ctx = nullptr;
  test_ctx_uinit(ctx);
  return ret;
}

int tx_next_frame(void* priv, uint16_t* next_frame_idx) {
  auto ctx = (tests_context*)priv;

  if (!__atomic_load_n(&ctx->handle, __ATOMIC_ACQUIRE)) return -EIO; /* not ready */

  *next_frame_idx = ctx->fb_idx;
  dbg("%s, next_frame_idx %d\n", __func__, *next_frame_idx);
  ctx->fb_idx++;
  if (ctx->fb_idx >= ctx->fb_cnt) ctx->fb_idx = 0;
  __atomic_fetch_add(&ctx->fb_send, 1, __ATOMIC_RELAXED);
  if (!ctx->start_time) ctx->start_time = st_test_get_monotonic_time();
  return 0;
}

void sha_frame_check(void* args) {
  auto ctx = (tests_context*)args;
  unsigned char result[SHA256_DIGEST_LENGTH];
  while (true) {
    void* frame = nullptr;
    {
      std::unique_lock<std::mutex> lck(ctx->mtx);
      ctx->cv.wait(lck, [ctx]() { return !ctx->buf_q.empty() || ctx->stop.load(); });
      if (ctx->buf_q.empty()) {
        if (ctx->stop.load()) break;
        continue;
      }
      frame = ctx->buf_q.front();
      ctx->buf_q.pop();
    }
    dbg("%s, frame %p\n", __func__, frame);
    int i;
    SHA256((unsigned char*)frame, ctx->frame_size, result);
    for (i = 0; i < TEST_SHA_HIST_NUM; i++) {
      unsigned char* target_sha = ctx->shas[i];
      if (!memcmp(result, target_sha, SHA256_DIGEST_LENGTH)) break;
    }
    if (i >= TEST_SHA_HIST_NUM) {
      test_sha_dump("rx_error_sha", result);
      __atomic_fetch_add(&ctx->sha_fail_cnt, 1, __ATOMIC_RELAXED);
    }
    __atomic_fetch_add(&ctx->check_sha_frame_cnt, 1, __ATOMIC_RELAXED);
    st_test_free(frame);
  }
}

int tests_context_unit(tests_context* ctx) {
  if (!ctx) return 0;
  for (int frame = 0; frame < TEST_MAX_SHA_HIST_NUM; frame++) {
    if (ctx->frame_buf[frame]) st_test_free(ctx->frame_buf[frame]);
    ctx->frame_buf[frame] = NULL;
  }
  while (!ctx->buf_q.empty()) {
    st_test_free(ctx->buf_q.front());
    ctx->buf_q.pop();
  }
  if (ctx->ooo_mapping) {
    st_test_free(ctx->ooo_mapping);
    ctx->ooo_mapping = NULL;
  }
  if (ctx->priv) {
    st_test_free(ctx->priv);
    ctx->priv = NULL;
  }
  if (ctx->ext_fb_malloc) {
    st_test_free(ctx->ext_fb_malloc);
    ctx->ext_fb_malloc = NULL;
  }
  if (ctx->ext_frames) {
    st_test_free(ctx->ext_frames);
    ctx->ext_frames = NULL;
  }
  if (ctx->dma_mem) {
    /* dma_mem is owned by the tests_context when set */
    if (ctx->ctx && ctx->ctx->handle) {
      mtl_dma_mem_free(ctx->ctx->handle, ctx->dma_mem);
    }
    ctx->dma_mem = NULL;
  }

  return 0;
}

int test_ctx_notify_event(void* priv, enum st_event event, void* args) {
  (void)args;
  if (event == ST_EVENT_VSYNC) {
    tests_context* s = (tests_context*)priv;
    __atomic_fetch_add(&s->vsync_cnt, 1, __ATOMIC_RELAXED);
#ifdef DEBUG
    struct st10_vsync_meta* meta = (struct st10_vsync_meta*)args;
    dbg("%s(%d,%p), epoch %" PRIu64 " vsync_cnt %d\n", __func__, s->idx, s, meta->epoch,
        s->vsync_cnt);
#endif
  }
  return 0;
}
