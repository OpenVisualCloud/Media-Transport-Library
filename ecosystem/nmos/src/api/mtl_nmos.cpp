/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * api/: C ABI shim. Exceptions never cross this boundary.
 */
#include "mtl_nmos.h"

#include <arpa/inet.h>
#include <ifaddrs.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <set>
#include <string>

#include "../engine/node.h"
#include "nmos/tai.h"

using namespace mtl_nmos;

/* HTTP endpoints of the live nodes of this process. cpprest keeps one acceptor per
 * host:port for the whole process: a second node on the same endpoint is refused here,
 * before cpprest sees it. */
static std::mutex g_endpoints_mtx;
static std::set<std::string> g_endpoints;

/* nmos-cpp takes TAI as CLOCK_REALTIME plus the TAI offset of the process, 37 s by
 * default, for a CLOCK_REALTIME that keeps UTC. MTL's PHC2SYS sets CLOCK_REALTIME to the
 * PHC, which its PTP client keeps on the PTP time of the grandmaster: TAI, with no UTC
 * offset (mt_ptp.c phc2sys_adjust). It runs only with that PTP client. Each node create
 * sets the offset, which the live nodes of the process share (g_endpoints_mtx). */
static nmos::tai_clock::duration tai_offset_of(uint64_t init_flags) {
  const uint64_t phc2sys = MTL_FLAG_PTP_ENABLE | MTL_FLAG_PHC2SYS_ENABLE;
  return (init_flags & phc2sys) == phc2sys ? nmos::tai_clock::duration(0)
                                           : nmos::tai_clock::utc_tai_offset();
}

struct mtl_nmos_node {
  std::unique_ptr<node> impl;
  log_fn log;
  std::string endpoint; /* in g_endpoints while non-empty */
  ~mtl_nmos_node() {
    if (endpoint.empty()) return;
    std::lock_guard<std::mutex> l(g_endpoints_mtx);
    g_endpoints.erase(endpoint);
  }
};

struct mtl_nmos_res {
  mtl_nmos_node* node;
  std::shared_ptr<record> rec;
};

/* >0 while the log callback runs on this thread: it may run with the nmos-cpp model lock
 * held, so a call that takes the lock would deadlock */
static thread_local int t_in_log = 0;
struct log_scope {
  log_scope() {
    t_in_log++;
  }
  ~log_scope() {
    t_in_log--;
  }
};

static enum mtl_log_level to_mtl_level(int level) {
  static const enum mtl_log_level map[] = {MTL_LOG_LEVEL_ERR, MTL_LOG_LEVEL_WARNING,
                                           MTL_LOG_LEVEL_INFO, MTL_LOG_LEVEL_DEBUG};
  return map[std::clamp(level, (int)log_err, (int)log_debug)];
}

/* the most verbose internal level a threshold lets through; nothing here logs at notice
 */
static int from_mtl_level(enum mtl_log_level level) {
  if (level >= MTL_LOG_LEVEL_ERR) return log_err;
  if (level >= MTL_LOG_LEVEL_NOTICE) return log_warning;
  if (level >= MTL_LOG_LEVEL_INFO) return log_info;
  return log_debug;
}

static bool is_local_address(const std::string& ip) {
  struct ifaddrs* ifs = nullptr;
  if (getifaddrs(&ifs) < 0) return true; /* cannot tell: let bind() decide */
  bool found = false;
  for (auto* a = ifs; a; a = a->ifa_next) {
    if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET) continue;
    char buf[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &((struct sockaddr_in*)a->ifa_addr)->sin_addr, buf, sizeof(buf));
    if (ip == buf) found = true;
  }
  freeifaddrs(ifs);
  return found;
}

static bool pmd_has_kernel_netdev(enum mtl_pmd_type pmd) {
  return pmd == MTL_PMD_KERNEL_SOCKET || pmd == MTL_PMD_NATIVE_AF_XDP ||
         pmd == MTL_PMD_DPDK_AF_XDP || pmd == MTL_PMD_DPDK_AF_PACKET;
}

extern "C" mtl_nmos_node_handle mtl_nmos_node_create(
    const struct mtl_nmos_node_ops* ops) {
  if (t_in_log || !ops) return nullptr;
  auto h = std::make_unique<mtl_nmos_node>();
  const int max_level = from_mtl_level(ops->log_level);
  auto user_log = ops->log;
  void* priv = ops->priv;
  h->log = [user_log, priv, max_level](int level, const std::string& msg) {
    if (level > max_level) return;
    log_scope g;
    if (user_log)
      user_log(priv, to_mtl_level(level), msg.c_str());
    else
      (void)fprintf(stderr, "MTL_NMOS: %s%s\n",
                    level == log_err       ? "Error: "
                    : level == log_warning ? "Warn: "
                                           : "",
                    msg.c_str());
  };
  const auto fail = [&](const std::string& msg) -> mtl_nmos_node_handle {
    h->log(log_err, "node create: " + msg);
    return nullptr;
  };
  try {
    if (!ops->mt || !ops->mtl_params) return fail("mt and mtl_params are required");
    if (!ops->label || !ops->label[0]) return fail("label is required");
    if (!ops->seed || !ops->seed[0])
      return fail(
          "seed is required: unique per node, the same after a restart; there is no "
          "default");
    struct mtl_fix_info fi;
    memset(&fi, 0, sizeof(fi));
    if (mtl_get_fix_info(ops->mt, &fi) < 0) return fail("mtl_get_fix_info failed");
    const auto tai_offset = tai_offset_of(fi.init_flags);
    const auto arp = check_arp_timeout(ops->mtl_params->arp_timeout_s);
    if (!arp.empty()) return fail(arp);

    node_config cfg;
    cfg.label = ops->label;
    cfg.seed = ops->seed;
    cfg.http_port = ops->http_port ? ops->http_port : k_default_http_port;
    cfg.registry_url = ops->registry_url ? ops->registry_url : "";
    const auto reg = check_registry_url(cfg.registry_url);
    if (!reg.empty()) return fail(reg);
    cfg.log_level = max_level;
    cfg.log = h->log;
    cfg.ndesc.label = cfg.label;
    cfg.ndesc.seed = cfg.seed;
    for (int i = 0; i < fi.num_ports; i++) {
      iface f;
      f.name = ops->mtl_params->port[i];
      uint8_t ip[MTL_IP_ADDR_LEN], mask[MTL_IP_ADDR_LEN], gw[MTL_IP_ADDR_LEN];
      if (mtl_port_ip_info(ops->mt, (enum mtl_port)i, ip, mask, gw) < 0)
        return fail("mtl_port_ip_info failed for " + f.name);
      char buf[INET_ADDRSTRLEN];
      inet_ntop(AF_INET, ip, buf, sizeof(buf));
      f.ip = buf;
      f.kernel_netdev = pmd_has_kernel_netdev(ops->mtl_params->pmd[i]);
      f.kernel_socket = ops->mtl_params->pmd[i] == MTL_PMD_KERNEL_SOCKET;
      uint8_t mac[MTL_MAC_ADDR_LEN];
      if (mtl_port_mac_addr(ops->mt, (enum mtl_port)i, mac) < 0)
        return fail("mtl_port_mac_addr failed for " + f.name);
      f.mac = format_mac(mac);
      if (!(mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]))
        h->log(log_warning, "port " + f.name +
                                " has no MAC address: its IS-04 interface port_id is " +
                                f.mac + ", which no LLDP based topology view can match");
      cfg.ndesc.ifaces.push_back(f);
    }
    cfg.host_address = ops->host_address ? ops->host_address : "";
    const auto hc = check_host_address(cfg.host_address, cfg.ndesc.ifaces);
    if (hc.err) return fail(hc.msg);
    if (hc.warn) h->log(log_warning, hc.msg);
    if (!is_local_address(cfg.host_address))
      return fail("host_address " + cfg.host_address + " is not an address of this host");
    if (ops->cpus && ops->cpus[0]) cfg.cpus = parse_cpuset(ops->cpus);
    h->log(2, "node '" + cfg.label + "' seed '" + cfg.seed + "' http " +
                  cfg.host_address + ":" + std::to_string(cfg.http_port) + " registry " +
                  cfg.registry_url + " cpus " +
                  (cfg.cpus.empty() ? "inherited" : ops->cpus) + " nice " +
                  std::to_string(cfg.nice));
    {
      const std::string ep = cfg.host_address + ":" + std::to_string(cfg.http_port);
      std::lock_guard<std::mutex> l(g_endpoints_mtx);
      if (!g_endpoints.empty() && nmos::tai_clock::tai_offset() != tai_offset)
        return fail(std::string("the nodes of a process share one TAI clock: another one "
                                "takes CLOCK_REALTIME as ") +
                    (tai_offset.count() ? "TAI (MTL_FLAG_PHC2SYS_ENABLE)" : "UTC"));
      if (!g_endpoints.insert(ep).second)
        return fail("http " + ep + " is already used by another node of this process");
      h->endpoint = ep;
      nmos::tai_clock::set_tai_offset(tai_offset);
    }
    if (!tai_offset.count())
      h->log(log_info,
             "MTL_FLAG_PHC2SYS_ENABLE: CLOCK_REALTIME is the PTP time, TAI is taken as "
             "CLOCK_REALTIME");
    h->impl = std::make_unique<node>(std::move(cfg));
    h->impl->start();
  } catch (const std::exception& e) {
    return fail(e.what());
  }
  return h.release();
}

extern "C" int mtl_nmos_node_free(mtl_nmos_node_handle node) {
  if (t_in_log) return -EDEADLK;
  if (!node) return -EINVAL;
  const size_t left = node->impl->resource_count();
  if (left) {
    node->log(log_err, "node free: " + std::to_string(left) +
                           " session(s) still added, remove them first");
    return -EBUSY;
  }
  try {
    node->impl->stop();
  } catch (const std::exception& e) {
    node->log(log_err, std::string("node free: ") + e.what());
  }
  delete node;
  return 0;
}

static std::string node_port_ip(void* ctx, const char* port_name) {
  return static_cast<mtl_nmos_node*>(ctx)->impl->port_ip(port_name);
}

template <typename Desc>
static mtl_nmos_res_handle add_session(
    mtl_nmos_node_handle node, const struct mtl_nmos_res_meta* meta, Desc make_desc,
    std::unique_ptr<res_binding> (*make_binding)(void*, const std::string&), void* handle,
    const void* ops) {
  if (t_in_log || !node) return nullptr;
  if (!handle || !ops) {
    node->log(log_err, "add: the session handle and its ops are required");
    return nullptr;
  }
  auto res = std::make_unique<mtl_nmos_res>();
  res->node = node;
  try {
    auto rec = std::make_shared<record>();
    rec->desc = make_desc(meta && meta->name ? meta->name : nullptr);
    auto& d = rec->desc;
    if (meta) {
      if (meta->label) d.label = meta->label;
      if (meta->description) d.description = meta->description;
      if (meta->group_hint) {
        std::string g = meta->group_hint;
        const auto c = g.find(':');
        d.group = g.substr(0, c);
        if (c != std::string::npos) d.role = g.substr(c + 1);
      }
      if (meta->colorspace) d.video.colorspace = meta->colorspace;
      if (meta->transfer) d.video.tcs = meta->transfer;
      if (meta->channel_order) d.audio.channel_order = meta->channel_order;
      d.start_disabled = meta->start_disabled;
    }
    for (auto& l : d.legs) l.kernel_socket = node->impl->port_kernel_socket(l.port_name);
    rec->binding = make_binding(handle, d.name);
    init_state(*rec);
    rec->log = node->log;
    const int ret = node->impl->add(rec);
    if (ret < 0) {
      node->log(log_err,
                "add '" + d.name + "': " +
                    (ret == -EEXIST
                         ? std::string("a session with this name is already added")
                         : std::string("MTL refused the initial ") +
                               (is_tx(d.k) ? "mute" : "detach") + ": " + strerror(-ret)));
      return nullptr;
    }
    res->rec = rec;
    node->log(log_info, std::string("added ") + kind_name(d.k) + " '" + d.name + "' as " +
                            rec->id + (d.start_disabled ? " (disabled)" : ""));
  } catch (const std::exception& e) {
    node->log(log_err, std::string("add: ") + e.what());
    return nullptr;
  }
  return res.release();
}

extern "C" mtl_nmos_res_handle mtl_nmos_add_st20p_tx(
    mtl_nmos_node_handle node, st20p_tx_handle tx, const struct st20p_tx_ops* ops,
    const struct mtl_nmos_res_meta* meta) {
  return add_session(
      node, meta,
      [&](const char* n) { return desc_from_st20p_tx(ops, n, node_port_ip, node); },
      make_st20p_tx_binding, (void*)tx, ops);
}

extern "C" mtl_nmos_res_handle mtl_nmos_add_st20p_rx(
    mtl_nmos_node_handle node, st20p_rx_handle rx, const struct st20p_rx_ops* ops,
    const struct mtl_nmos_res_meta* meta) {
  return add_session(
      node, meta,
      [&](const char* n) { return desc_from_st20p_rx(ops, n, node_port_ip, node); },
      make_st20p_rx_binding, (void*)rx, ops);
}

extern "C" mtl_nmos_res_handle mtl_nmos_add_st30p_tx(
    mtl_nmos_node_handle node, st30p_tx_handle tx, const struct st30p_tx_ops* ops,
    const struct mtl_nmos_res_meta* meta) {
  return add_session(
      node, meta,
      [&](const char* n) { return desc_from_st30p_tx(ops, n, node_port_ip, node); },
      make_st30p_tx_binding, (void*)tx, ops);
}

extern "C" mtl_nmos_res_handle mtl_nmos_add_st30p_rx(
    mtl_nmos_node_handle node, st30p_rx_handle rx, const struct st30p_rx_ops* ops,
    const struct mtl_nmos_res_meta* meta) {
  return add_session(
      node, meta,
      [&](const char* n) { return desc_from_st30p_rx(ops, n, node_port_ip, node); },
      make_st30p_rx_binding, (void*)rx, ops);
}

extern "C" int mtl_nmos_remove(mtl_nmos_res_handle res) {
  if (t_in_log) return -EDEADLK;
  if (!res) return -EINVAL;
  int ret = 0;
  try {
    ret = res->node->impl->remove(res->rec);
  } catch (const std::exception& e) {
    res->node->log(log_err, std::string("remove: ") + e.what());
    ret = -EIO;
  }
  delete res;
  return ret;
}
