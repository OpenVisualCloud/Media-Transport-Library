/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * api/: the C API over fakes of the MTL calls that it and the bindings make: the checks
 * of node create, -EBUSY and -EDEADLK, the initial mute of a start_disabled sender, and
 * the TAI clock of scheduled activations under the PTP flags of MTL.
 */
// gtest before the nmos-cpp headers: the U() macro of cpprest breaks its templates
// clang-format off
#include <gtest/gtest.h>
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "cpprest/http_client.h"
#include "mtl_nmos.h"
// clang-format on

namespace {

uint64_t g_flags;                       /* mtl_get_fix_info init_flags */
std::vector<st_tx_dest_info> g_tx_dest; /* st20p_tx_update_destination calls */

}  // namespace

extern "C" {
int mtl_get_fix_info(mtl_handle, struct mtl_fix_info* info) {
  memset(info, 0, sizeof(*info));
  info->init_flags = g_flags;
  info->num_ports = 1;
  return 0;
}
int mtl_port_ip_info(mtl_handle, enum mtl_port, uint8_t ip[MTL_IP_ADDR_LEN],
                     uint8_t netmask[MTL_IP_ADDR_LEN], uint8_t gateway[MTL_IP_ADDR_LEN]) {
  inet_pton(AF_INET, "198.18.10.11", ip);
  memset(netmask, 0xff, MTL_IP_ADDR_LEN);
  memset(gateway, 0, MTL_IP_ADDR_LEN);
  return 0;
}
int mtl_port_mac_addr(mtl_handle, enum mtl_port, uint8_t mac[MTL_MAC_ADDR_LEN]) {
  static const uint8_t m[MTL_MAC_ADDR_LEN] = {2, 0, 0, 0, 0, 1};
  memcpy(mac, m, MTL_MAC_ADDR_LEN);
  return 0;
}
int st20p_tx_update_destination(st20p_tx_handle, struct st_tx_dest_info* dst) {
  g_tx_dest.push_back(*dst);
  return 0;
}
int st20p_rx_update_source(st20p_rx_handle, struct st_rx_source_info*) {
  return 0;
}
int st30p_tx_update_destination(st30p_tx_handle, struct st_tx_dest_info*) {
  return 0;
}
int st30p_rx_update_source(st30p_rx_handle, struct st_rx_source_info*) {
  return 0;
}
}

namespace {

uint16_t free_port() {
  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
  socklen_t len = sizeof(a);
  if (bind(fd, (sockaddr*)&a, sizeof(a)) < 0 || getsockname(fd, (sockaddr*)&a, &len) < 0)
    a.sin_port = 0;
  close(fd);
  return ntohs(a.sin_port);
}

/* node create refuses a loopback host_address: use another IPv4 address of this host */
std::string local_ipv4() {
  struct ifaddrs* ifs = nullptr;
  if (getifaddrs(&ifs) < 0) return "";
  std::string found;
  for (auto* a = ifs; a && found.empty(); a = a->ifa_next) {
    if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET) continue;
    char buf[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &((sockaddr_in*)a->ifa_addr)->sin_addr, buf, sizeof(buf));
    if (strncmp(buf, "127.", 4)) found = buf;
  }
  freeifaddrs(ifs);
  return found;
}

/* the node threads log too, so the test thread reads under the lock */
struct log_probe {
  std::mutex mtx;
  std::vector<std::string> lines;
  int in_log_remove = 1; /* what mtl_nmos_remove() returned from inside the callback */

  std::vector<std::string> copy() {
    std::lock_guard<std::mutex> l(mtx);
    return lines;
  }
  int remove_result() {
    std::lock_guard<std::mutex> l(mtx);
    return in_log_remove;
  }
};

void probe_log(void* priv, enum mtl_log_level, const char* msg) {
  auto* p = static_cast<log_probe*>(priv);
  const int ret = mtl_nmos_remove(nullptr);
  std::lock_guard<std::mutex> l(p->mtx);
  p->lines.push_back(msg);
  p->in_log_remove = ret;
}

struct api : ::testing::Test {
  mtl_init_params params{};
  mtl_nmos_node_ops ops{};
  log_probe probe;
  int fake_mt = 0;
  std::string host = local_ipv4();

  void SetUp() override {
    if (host.empty()) GTEST_SKIP() << "this host has no IPv4 address but loopback";
    g_flags = 0;
    g_tx_dest.clear();
    (void)snprintf(params.port[MTL_PORT_P], MTL_PORT_MAX_LEN, "%s", "kernel:p0");
    params.pmd[MTL_PORT_P] = MTL_PMD_KERNEL_SOCKET;
    params.arp_timeout_s = 1;
    ops.mt = reinterpret_cast<mtl_handle>(&fake_mt);
    ops.mtl_params = &params;
    ops.label = "api-test";
    ops.seed = "test/api/0";
    ops.host_address = host.c_str();
    ops.registry_url = "http://127.0.0.1:9"; /* nothing listens: no registration */
    ops.http_port = free_port();
    ops.log_level = MTL_LOG_LEVEL_INFO;
    ops.log = probe_log;
    ops.priv = &probe;
  }

  void TearDown() override {
    if (HasFailure())
      for (auto& l : probe.copy()) printf("log: %s\n", l.c_str());
  }

  st20p_tx_ops tx_ops() {
    st20p_tx_ops o{};
    o.name = "video";
    o.port.num_port = 1;
    (void)snprintf(o.port.port[MTL_SESSION_PORT_P], MTL_PORT_MAX_LEN, "%s", "kernel:p0");
    inet_pton(AF_INET, "239.10.0.1", o.port.dip_addr[MTL_SESSION_PORT_P]);
    o.port.udp_port[MTL_SESSION_PORT_P] = o.port.udp_src_port[MTL_SESSION_PORT_P] = 20000;
    o.width = 1280;
    o.height = 720;
    o.fps = ST_FPS_P50;
    o.transport_fmt = ST20_FMT_YUV_422_10BIT;
    return o;
  }

  bool logged(const std::string& part) {
    for (auto& l : probe.copy())
      if (l.find(part) != std::string::npos) return true;
    return false;
  }

  /* A controller whose TAI is CLOCK_REALTIME + utc_offset_s schedules an absolute
   * activation of a sender 1 s ahead: the seconds until /active shows it, -1 if it does
   * not within 5 s. */
  void absolute_activation(int utc_offset_s, double& seconds) {
    seconds = -1;
    auto* node = mtl_nmos_node_create(&ops);
    ASSERT_NE(nullptr, node);
    const auto o = tx_ops();
    int session = 0;
    auto* res = mtl_nmos_add_st20p_tx(node, reinterpret_cast<st20p_tx_handle>(&session),
                                      &o, nullptr);
    ASSERT_NE(nullptr, res);
    web::http::client::http_client c(utility::conversions::to_string_t(
        "http://" + host + ":" + std::to_string(ops.http_port)));
    const auto list =
        c.request(web::http::methods::GET, U("/x-nmos/connection/v1.1/single/senders/"))
            .get()
            .extract_json()
            .get();
    ASSERT_EQ(1u, list.size());
    const auto path =
        U("/x-nmos/connection/v1.1/single/senders/") + list.at(0).as_string();
    const auto start = std::chrono::steady_clock::now();
    const auto at = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::system_clock::now().time_since_epoch() +
                        std::chrono::seconds(utc_offset_s + 1))
                        .count();
    const auto body = web::json::value::parse(utility::conversions::to_string_t(
        R"({"master_enable":true,"activation":{"mode":"activate_scheduled_absolute",)"
        R"("requested_time":")" +
        std::to_string(at / 1000000000) + ":" + std::to_string(at % 1000000000) +
        R"("},"transport_params":[{"destination_ip":"239.10.0.9"}]})"));
    ASSERT_EQ(202, c.request(web::http::methods::PATCH, path + U("staged"), body)
                       .get()
                       .status_code());
    for (int i = 0; i < 250 && seconds < 0; i++) {
      auto active = c.request(web::http::methods::GET, path + U("active"))
                        .get()
                        .extract_json()
                        .get();
      if (active.at(U("transport_params")).at(0).at(U("destination_ip")) ==
          web::json::value::string(U("239.10.0.9")))
        seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start)
                      .count();
      else
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    EXPECT_EQ(0, mtl_nmos_remove(res));
    EXPECT_EQ(0, mtl_nmos_node_free(node));
  }
};

}  // namespace

TEST_F(api, free_refuses_a_node_with_sessions) {
  auto* node = mtl_nmos_node_create(&ops);
  ASSERT_NE(nullptr, node);
  const auto o = tx_ops();
  int session = 0;
  auto* res = mtl_nmos_add_st20p_tx(node, reinterpret_cast<st20p_tx_handle>(&session), &o,
                                    nullptr);
  ASSERT_NE(nullptr, res);
  EXPECT_EQ(-EBUSY, mtl_nmos_node_free(node));
  EXPECT_EQ(0, mtl_nmos_remove(res)); /* the node stays usable */
  EXPECT_EQ(0, mtl_nmos_node_free(node));
}

TEST_F(api, the_log_callback_cannot_call_back) {
  auto* node = mtl_nmos_node_create(&ops);
  ASSERT_NE(nullptr, node);
  EXPECT_FALSE(probe.copy().empty());
  EXPECT_EQ(-EDEADLK, probe.remove_result());
  EXPECT_EQ(0, mtl_nmos_node_free(node));
}

TEST_F(api, one_endpoint_per_node) {
  auto* node = mtl_nmos_node_create(&ops);
  ASSERT_NE(nullptr, node);
  EXPECT_EQ(nullptr, mtl_nmos_node_create(&ops));
  EXPECT_TRUE(logged("is already used by another node of this process"));
  EXPECT_EQ(0, mtl_nmos_node_free(node));
  node = mtl_nmos_node_create(&ops); /* free gives the endpoint back */
  ASSERT_NE(nullptr, node);
  EXPECT_EQ(0, mtl_nmos_node_free(node));
}

/* MTL's PHC2SYS puts CLOCK_REALTIME on the PTP time, TAI, but only with MTL's PTP */
TEST_F(api, scheduled_activations_take_clock_realtime_as_tai_under_phc2sys) {
  const struct {
    uint64_t flags;
    int utc_offset_s; /* of CLOCK_REALTIME */
  } cases[] = {{0, 37},
               {MTL_FLAG_PHC2SYS_ENABLE, 37},
               {MTL_FLAG_PTP_ENABLE, 37},
               {MTL_FLAG_PTP_ENABLE | MTL_FLAG_PHC2SYS_ENABLE, 0}};
  for (const auto& t : cases) {
    SCOPED_TRACE("flags " + std::to_string(t.flags));
    g_flags = t.flags;
    double s = -1;
    absolute_activation(t.utc_offset_s, s);
    EXPECT_GE(s, 0.7); /* not at once: 37 s early would be in the past */
    EXPECT_LE(s, 4.0);
  }
}

TEST_F(api, the_nodes_of_a_process_share_one_tai_clock) {
  g_flags = MTL_FLAG_PTP_ENABLE | MTL_FLAG_PHC2SYS_ENABLE;
  auto* a = mtl_nmos_node_create(&ops);
  ASSERT_NE(nullptr, a);
  EXPECT_TRUE(logged("CLOCK_REALTIME is the PTP time"));
  ops.http_port = free_port();
  g_flags = 0;
  EXPECT_EQ(nullptr, mtl_nmos_node_create(&ops));
  EXPECT_TRUE(logged("share one TAI clock"));
  g_flags = MTL_FLAG_PTP_ENABLE | MTL_FLAG_PHC2SYS_ENABLE;
  auto* b = mtl_nmos_node_create(&ops);
  ASSERT_NE(nullptr, b);
  EXPECT_EQ(0, mtl_nmos_node_free(b));
  EXPECT_EQ(0, mtl_nmos_node_free(a));
  g_flags = 0; /* no node left: the next one sets the offset */
  b = mtl_nmos_node_create(&ops);
  ASSERT_NE(nullptr, b);
  EXPECT_EQ(0, mtl_nmos_node_free(b));
}

TEST_F(api, create_refuses_a_foreign_host_address) {
  ops.host_address = "198.51.100.7"; /* TEST-NET-2: not an address of this host */
  EXPECT_EQ(nullptr, mtl_nmos_node_create(&ops));
  EXPECT_TRUE(logged("is not an address of this host"));
}

TEST_F(api, a_start_disabled_sender_is_muted_at_add) {
  auto* node = mtl_nmos_node_create(&ops);
  ASSERT_NE(nullptr, node);
  const auto o = tx_ops();
  mtl_nmos_res_meta meta{};
  meta.start_disabled = true;
  int session = 0;
  auto* res =
      mtl_nmos_add_st20p_tx(node, reinterpret_cast<st20p_tx_handle>(&session), &o, &meta);
  ASSERT_NE(nullptr, res);
  ASSERT_EQ(1u, g_tx_dest.size());
  EXPECT_TRUE(g_tx_dest[0].mute[MTL_SESSION_PORT_P]);
  EXPECT_EQ(0, mtl_nmos_remove(res));
  EXPECT_EQ(0, mtl_nmos_node_free(node));
}
