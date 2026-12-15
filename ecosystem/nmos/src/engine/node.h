/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * engine/: nmos-cpp node_server wiring (settings, callbacks, SDP, threads, logging).
 */
#ifndef MTL_NMOS_ENGINE_NODE_H
#define MTL_NMOS_ENGINE_NODE_H

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "../model/model.h"
#include "activation.h"

namespace nmos {
struct server;
}

namespace mtl_nmos {
/* the http_port of the nmos-cpp settings */
const uint16_t k_default_http_port = 3212;

using log_fn =
    std::function<void(int level, const std::string& msg)>; /* 0 err..3 debug */

struct node_config {
  std::string label;
  std::string seed;
  std::string host_address;
  uint16_t http_port = k_default_http_port;
  std::string registry_url;
  std::vector<int> cpus; /* empty: the NMOS threads inherit the creating thread's mask */
  int nice = 10;
  node_desc ndesc; /* label/seed/interfaces */
  int log_level = log_err;
  log_fn log;
};

struct record : res_state {
  nmos::id id; /* sender or receiver id */
  res_ids ids;
  std::string sdp; /* senders: current transport file */
  /* senders: transport file for the activation in flight, built in resolve_auto (where a
   * failure still leaves /active untouched) and committed by set_transportfile */
  std::string pending_sdp;
  bool has_pending_sdp = false;
};

class node {
 public:
  explicit node(node_config cfg); /* builds model + settings; throws */
  ~node();                        /* unregisters + stops, idempotent */
  void start();                   /* the engine thread opens the server; throws */
  void stop();

  /* -EEXIST, or <0 from the initial mute or detach of a start_disabled session */
  int add(const std::shared_ptr<record>& rec);
  /* serialised with activations (model write lock): when it returns, the library does
   * not call MTL for the session again */
  int remove(const std::shared_ptr<record>& rec);
  size_t resource_count();
  bool port_kernel_socket(const std::string& port_name) const;
  std::string port_ip(const std::string& port_name) const;

 private:
  class impl;
  std::unique_ptr<impl> p_;
};

/* The node changes the server that nmos-cpp's make_node_server builds: it drops three of
 * the five behaviour threads (thread prune), adds routes to the Connection API router
 * (error detail) and replaces the handlers of one HTTP listener per API router (request
 * guard). "" if the server has that layout, else the hook that cannot be installed. */
std::string unsupported_server(const nmos::server& s, const web::json::value& settings);

}  // namespace mtl_nmos

#endif
