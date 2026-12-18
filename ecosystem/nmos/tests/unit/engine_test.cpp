/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * engine/node: the node over its HTTP API on the loopback, with a fake MTL binding. A
 * failed activation and the commit of master_enable false that follows a failed
 * rollback, the error detail of a failed activation, the request guard in front of
 * nmos-cpp, a start_disabled sender, the staging check of a receiver against the other
 * receivers, and the layout of the nmos-cpp server that the node changes.
 */
// gtest before the nmos-cpp headers: the U() macro of cpprest breaks its templates
// clang-format off
#include <gtest/gtest.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "engine/node.h"
#include "nmos/json_fields.h"
#include "nmos/log_model.h"
#include "nmos/model.h"
#include "nmos/node_server.h"
#include "nmos/server.h"
#include "nmos/settings.h"
#include "nmos/slog.h"
#include "pplx/pplxtasks.h"
// clang-format on

using namespace mtl_nmos;
using web::json::value;

namespace {

/* the port of the node under test, free when the test starts */
uint16_t g_port;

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

/* not a std::exception: the node records no error for it, and nmos-cpp answers 500 */
struct not_std_error {};

struct fake_binding : res_binding {
  std::atomic<int> fail_next{0}; /* that many next applies fail with -EIO */
  std::atomic<bool> throw_next{false};
  /* an activation takes that long, as one that waits for ARP; in_apply meanwhile */
  std::atomic<int> activate_ms{0};
  std::atomic<bool> in_apply{false};
  std::mutex m;
  std::vector<activation_request> calls;
  int apply(const activation_request& r) override {
    if (r.purpose == apply_purpose::activate && activate_ms) {
      in_apply = true;
      std::this_thread::sleep_for(std::chrono::milliseconds(activate_ms.load()));
      in_apply = false;
    }
    std::lock_guard<std::mutex> l(m);
    calls.push_back(r);
    if (throw_next.exchange(false)) throw not_std_error{};
    if (fail_next > 0) {
      fail_next--;
      return -EIO;
    }
    return 0;
  }
};

struct reply {
  int status = 0;
  std::string head, body;
};

/* one request on its own connection; the answer is read until the node closes it */
reply http(const std::string& request, bool half_close = false) {
  reply r;
  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(g_port);
  inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
  timeval tv{5, 0};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  if (connect(fd, (sockaddr*)&a, sizeof(a)) < 0) {
    close(fd);
    return r;
  }
  for (size_t off = 0; off < request.size();) {
    const ssize_t n = send(fd, request.data() + off, request.size() - off, MSG_NOSIGNAL);
    if (n <= 0) break;
    off += n;
  }
  if (half_close) shutdown(fd, SHUT_WR);
  std::string in;
  char buf[4096];
  for (ssize_t n; (n = recv(fd, buf, sizeof(buf), 0)) > 0;) in.append(buf, n);
  close(fd);
  const auto end = in.find("\r\n\r\n");
  if (in.compare(0, 9, "HTTP/1.1 ") || end == std::string::npos) {
    r.head = "no answer, " + std::to_string(in.size()) + " bytes: " + in.substr(0, 80);
    return r;
  }
  r.status = std::stoi(in.substr(9, 3));
  r.head = in.substr(0, end);
  r.body = in.substr(end + 4);
  return r;
}

std::string req(const std::string& method, const std::string& path,
                const std::string& body = "", const std::string& extra = "") {
  std::string r =
      method + " " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n";
  if (!body.empty() || method == "PATCH" || method == "POST")
    r += "Content-Type: application/json\r\nContent-Length: " +
         std::to_string(body.size()) + "\r\n";
  return r + extra + "\r\n" + body;
}

res_desc video_tx() {
  res_desc d;
  d.k = kind::st20p_tx;
  d.name = d.label = d.group = "tx1";
  d.role = "Video";
  d.payload_type = 96;
  leg l;
  l.port_name = "p0";
  l.iface_ip = "198.18.10.11";
  l.dst_ip = "239.10.0.1";
  l.dst_port = l.src_port = 20000;
  d.legs.push_back(l);
  d.video.width = 640;
  d.video.height = 360;
  d.video.rate = nmos::rational(25, 1);
  d.video.sampling = "YCbCr-4:2:2";
  d.video.depth = 10;
  return d;
}

/* a receiver of group:20000 on p0 */
res_desc video_rx(const std::string& name, const char* group) {
  res_desc d = video_tx();
  d.k = kind::st20p_rx;
  d.name = d.label = d.group = name;
  d.legs[0].rx_ip = group;
  d.legs[0].rx_port = 20000;
  return d;
}

struct quiet_gate : slog::base_gate {
  bool pertinent(slog::severity) const override {
    return false;
  }
  void log(const slog::log_message&) const override {
  }
};

struct engine : ::testing::Test {
  std::unique_ptr<node> n;
  std::shared_ptr<record> rec;
  fake_binding* fb = nullptr;
  std::string sender;

  void SetUp() override {
    g_port = free_port();
    ASSERT_NE(0, g_port);
    node_config c;
    c.label = "engine-test";
    c.seed = "test/engine/0";
    c.host_address = "127.0.0.1";
    c.http_port = g_port;
    c.registry_url = "http://127.0.0.1:9"; /* nothing listens: no registration */
    c.ndesc.label = c.label;
    c.ndesc.seed = c.seed;
    mtl_nmos::iface f;
    f.name = "p0";
    f.ip = "198.18.10.11";
    f.mac = "02-00-00-00-00-01";
    c.ndesc.ifaces = {f};
    c.log_level = log_err;
    c.log = [](int, const std::string&) {};
    n = std::make_unique<node>(std::move(c));
    n->start();
    add_video_tx();
  }
  void TearDown() override {
    if (n) n->remove(rec);
    n.reset();
  }

  void add_video_tx() {
    rec = std::make_shared<record>();
    rec->desc = video_tx();
    auto b = std::make_unique<fake_binding>();
    fb = b.get();
    rec->binding = std::move(b);
    init_state(*rec);
    ASSERT_EQ(0, n->add(rec));
    sender = utility::us2s(rec->id);
  }

  /* one more session, with a fake binding of its own */
  std::shared_ptr<record> add_session(const res_desc& d) {
    auto r = std::make_shared<record>();
    r->desc = d;
    r->binding = std::make_unique<fake_binding>();
    init_state(*r);
    EXPECT_EQ(0, n->add(r));
    return r;
  }
  static fake_binding& binding_of(const record& r) {
    return static_cast<fake_binding&>(*r.binding);
  }

  std::string conn(const std::string& tail) {
    return "/x-nmos/connection/v1.1/single/senders/" + sender + "/" + tail;
  }
  reply activate(const char* dst) {
    return http(
        req("PATCH", conn("staged"),
            std::string(R"({"master_enable":true,"activation":{"mode":)") +
                R"("activate_immediate"},"transport_params":[{"destination_ip":")" + dst +
                R"("}]})"));
  }
  value active() {
    const auto r = http(req("GET", conn("active")));
    EXPECT_EQ(200, r.status) << r.body;
    return value::parse(utility::s2us(r.body));
  }
};

}  // namespace

TEST_F(engine, activation_succeeds_and_active_follows) {
  const auto r = activate("239.10.0.77");
  ASSERT_EQ(200, r.status) << r.body;
  const auto a = active();
  EXPECT_TRUE(a.at(U("master_enable")).as_bool());
  EXPECT_EQ(U("239.10.0.77"),
            a.at(U("transport_params")).at(0).at(U("destination_ip")).as_string());
  const auto tf = http(req("GET", conn("transportfile")));
  EXPECT_NE(std::string::npos, tf.body.find("c=IN IP4 239.10.0.77/")) << tf.body;
}

/* IS-05: a failed activation answers 500 and leaves /active as it was; the error of MTL
 * is in the answer */
TEST_F(engine, failed_activation_restored_keeps_active) {
  fb->fail_next = 1; /* the activation fails, the rollback succeeds */
  const auto r = activate("239.10.0.77");
  ASSERT_EQ(500, r.status) << r.body;
  EXPECT_NE(std::string::npos, r.body.find("previous state restored")) << r.body;
  const auto a = active();
  EXPECT_TRUE(a.at(U("master_enable")).as_bool());
  EXPECT_EQ(U("239.10.0.1"),
            a.at(U("transport_params")).at(0).at(U("destination_ip")).as_string());
  ASSERT_EQ(2u, fb->calls.size());
  EXPECT_EQ(apply_purpose::restore, fb->calls[1].purpose);
}

/* the activation and its rollback fail: the session is muted, and the answer comes only
 * after /active says master_enable false, with the IS-04 subscription inactive */
TEST_F(engine, failed_rollback_commits_master_enable_false_before_the_answer) {
  fb->fail_next = 2;
  const auto r = activate("239.10.0.77");
  ASSERT_EQ(500, r.status) << r.body;
  EXPECT_NE(std::string::npos, r.body.find("rollback failed too")) << r.body;
  const auto a = active(); /* read at once: the commit is done */
  EXPECT_FALSE(a.at(U("master_enable")).as_bool()) << utility::us2s(a.serialize());
  EXPECT_EQ(U("239.10.0.1"),
            a.at(U("transport_params")).at(0).at(U("destination_ip")).as_string());
  const auto s = http(req("GET", "/x-nmos/node/v1.3/senders/" + sender));
  ASSERT_EQ(200, s.status) << s.body;
  EXPECT_FALSE(
      value::parse(utility::s2us(s.body)).at(U("subscription")).at(U("active")).as_bool())
      << s.body;
  ASSERT_EQ(3u, fb->calls.size());
  EXPECT_EQ(apply_purpose::safe, fb->calls[2].purpose);
  /* the next good activation brings it back */
  ASSERT_EQ(200, activate("239.10.0.78").status);
  EXPECT_TRUE(active().at(U("master_enable")).as_bool());
}

/* The heartbeats of the node run on the cpprest pool. A GET that the request gate let go
 * takes the model lock later, in a continuation on that pool (nmos-cpp api_router): when
 * an activation takes the lock in between, the GET holds its thread to the end of the
 * activation. Under a flood of GETs the pool must keep threads free. */
TEST_F(engine, the_pool_keeps_threads_during_an_activation_under_load) {
  /* each activation is one chance that GETs are past the gate when it takes the lock:
   * many short ones; a blocked thread shows as a wait of the whole activation */
  const auto k_activation = std::chrono::milliseconds(300);
  const int k_activations = 20, k_clients = 32;
  const double k_max_latency_s = 0.15;
  fb->activate_ms = (int)k_activation.count();
  std::atomic<bool> stop{false};
  std::vector<std::thread> flood;
  for (int i = 0; i < k_clients; i++)
    flood.emplace_back([&] {
      while (!stop) http(req("GET", "/x-nmos/node/v1.3/senders/"));
    });
  double worst = 0;
  for (int a = 0; a < k_activations; a++) {
    std::thread act([this] { EXPECT_EQ(200, activate("239.10.0.77").status); });
    const auto deadline = std::chrono::steady_clock::now() + k_activation;
    while (!fb->in_apply && std::chrono::steady_clock::now() < deadline)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    while (fb->in_apply) {
      const auto t0 = std::chrono::steady_clock::now();
      auto t = pplx::create_task([t0] {
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
            .count();
      });
      const auto limit = t0 + 5 * k_activation;
      while (!t.is_done() && std::chrono::steady_clock::now() < limit)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      worst = std::max(
          worst, t.is_done() ? t.get()
                             : std::chrono::duration<double>(5 * k_activation).count());
    }
    act.join();
  }
  stop = true;
  for (auto& f : flood) f.join();
  EXPECT_LT(worst, k_max_latency_s) << "a task waited that long for a thread of the pool";
}

/* the guard answers before nmos-cpp, and before the body is read */
TEST_F(engine, request_guard_refuses_before_nmos_cpp) {
  /* a refused body is answered at its next 4 KiB or its end (mtl_nmos.h) */
  auto r = http("PATCH " + conn("staged") +
                " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n"
                "Content-Type: application/json\r\nTransfer-Encoding: chunked\r\n\r\n"
                "2\r\n{}\r\n0\r\n\r\n");
  EXPECT_EQ(411, r.status) << r.head;
  /* the end of the body is the close of the sending side: the refusal is answered then */
  r = http(
      "GET /x-nmos/node/v1.3/ HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n"
      "Content-Length: -1\r\n\r\n",
      true);
  EXPECT_EQ(400, r.status) << r.head; /* not plain digits */
  r = http(req("GET", "/x-nmos/node/v1.3/" + std::string(3000, 'a')));
  EXPECT_EQ(414, r.status) << r.head;
  r = http(req("TRACE", "/x-nmos/node/v1.3/", "", "X-Secret: s3cr3t\r\n"));
  EXPECT_EQ(405, r.status) << r.head;
  EXPECT_EQ(std::string::npos, r.body.find("s3cr3t")); /* not echoed */
  const std::string big(9000, 'a');
  r = http(req("PATCH", conn("staged"), R"({"master_enable":true,"x":")" + big + "\"}"));
  EXPECT_EQ(400, r.status) << r.head;
  EXPECT_NE(std::string::npos, r.body.find("longer than 8192")) << r.body.substr(0, 300);
  EXPECT_EQ(0u, fb->calls.size()); /* nothing reached MTL */
}

/* the error of a failed activation answers that activation only: neither a later 500
 * without an error of the node, nor one of a session added again with the same name */
TEST_F(engine, an_old_activation_error_is_not_shown_again) {
  fb->fail_next = 1;
  ASSERT_EQ(500, activate("239.10.0.77").status);
  ASSERT_EQ(200, activate("239.10.0.78").status);
  fb->throw_next = true;
  auto r = activate("239.10.0.79");
  ASSERT_EQ(500, r.status) << r.body;
  EXPECT_EQ(std::string::npos, r.body.find("previous state restored")) << r.body;

  fb->fail_next = 1;
  ASSERT_EQ(500, activate("239.10.0.80").status);
  ASSERT_EQ(0, n->remove(rec));
  add_video_tx();
  fb->throw_next = true;
  r = activate("239.10.0.81");
  ASSERT_EQ(500, r.status) << r.body;
  EXPECT_EQ(std::string::npos, r.body.find("previous state restored")) << r.body;
}

/* an add that fails on the description leaves a start_disabled session as it was: not
 * muted, and nothing of it in the model */
TEST_F(engine, a_failed_add_does_not_mute_the_session) {
  auto a = std::make_shared<record>();
  a->desc = video_tx();
  a->desc.k = kind::st30p_tx;
  a->desc.name = "a1";
  a->desc.legs[0].dst_ip = "239.10.0.2";
  a->desc.audio.encoding = "L24";
  a->desc.audio.bit_depth = 24;
  a->desc.audio.channels = 2;
  a->desc.audio.sample_rate = 48000;
  a->desc.audio.channel_order = "SMPTE2110.(51)"; /* 6 channels, not 2 */
  a->desc.start_disabled = true;
  auto b = std::make_unique<fake_binding>();
  auto* ab = b.get();
  a->binding = std::move(b);
  init_state(*a);
  EXPECT_THROW(n->add(a), model_error);
  EXPECT_TRUE(ab->calls.empty()) << "the session was muted by an add that failed";
  EXPECT_EQ(1u, n->resource_count());
}

/* a start_disabled sender, muted at add, is inactive in IS-04 as in IS-05 */
TEST_F(engine, a_start_disabled_sender_is_published_inactive) {
  auto d = video_tx();
  d.name = d.label = d.group = "tx2";
  d.legs[0].dst_ip = "239.10.0.2";
  d.start_disabled = true;
  const auto tx2 = add_session(d);
  const auto& calls = binding_of(*tx2).calls;
  ASSERT_EQ(1u, calls.size());
  EXPECT_EQ(apply_purpose::safe, calls[0].purpose);
  EXPECT_FALSE(calls[0].tx_target.leg_on[0]);
  const auto id = utility::us2s(tx2->id);
  const auto s = http(req("GET", "/x-nmos/node/v1.3/senders/" + id));
  ASSERT_EQ(200, s.status) << s.body;
  EXPECT_FALSE(
      value::parse(utility::s2us(s.body)).at(U("subscription")).at(U("active")).as_bool())
      << s.body;
  const auto a =
      http(req("GET", "/x-nmos/connection/v1.1/single/senders/" + id + "/active"));
  ASSERT_EQ(200, a.status) << a.body;
  EXPECT_FALSE(value::parse(utility::s2us(a.body)).at(U("master_enable")).as_bool())
      << a.body;
}

/* IS-05: a receiver PATCH for the group and port that another receiver of the MTL port
 * takes (MTL cannot deliver one stream to two sessions) is refused at staging with 400,
 * and changes neither /staged, nor /active, nor MTL */
TEST_F(engine, a_receiver_patch_for_the_stream_of_another_is_a_bad_request) {
  add_session(video_rx("rx1", "239.10.0.50"));
  const auto rx2 = add_session(video_rx("rx2", "239.10.0.51"));
  const auto path =
      "/x-nmos/connection/v1.1/single/receivers/" + utility::us2s(rx2->id) + "/";
  const auto r = http(req("PATCH", path + "staged",
                          R"({"master_enable":true,"activation":{"mode":)"
                          R"("activate_immediate"},"transport_params":[{"multicast_ip":)"
                          R"("239.10.0.50"}]})"));
  EXPECT_EQ(400, r.status) << r.body;
  EXPECT_NE(std::string::npos, r.body.find("is already received by 'rx1'")) << r.body;
  for (const char* ep : {"staged", "active"}) {
    const auto e = http(req("GET", path + ep));
    ASSERT_EQ(200, e.status) << e.body;
    EXPECT_EQ(U("239.10.0.51"), value::parse(utility::s2us(e.body))
                                    .at(U("transport_params"))
                                    .at(0)
                                    .at(U("multicast_ip"))
                                    .as_string())
        << ep;
  }
  EXPECT_TRUE(binding_of(*rx2).calls.empty());
}

/* node create fails, naming the hook, on a server that nmos-cpp builds otherwise than
 * the pinned version */
TEST(engine_server, unsupported_layouts_name_the_hook) {
  value s;
  s[U("http_port")] = 3212; /* never opened */
  for (auto k : {U("events_port"), U("events_ws_port"), U("channelmapping_port"),
                 U("control_protocol_ws_port"), U("annotation_port"),
                 U("configuration_port"), U("settings_port"), U("logging_port")})
    s[k] = -1;
  nmos::insert_node_default_settings(s);
  nmos::node_model model;
  model.settings = s;
  nmos::experimental::log_model log_model;
  quiet_gate gate;
  const auto make = [&] {
    return nmos::experimental::make_node_server(
        model, nmos::experimental::node_implementation(), log_model, gate);
  };
  EXPECT_EQ("", unsupported_server(make(), s));
  auto more_threads = make();
  more_threads.thread_functions.push_back([] {});
  EXPECT_EQ(0u, unsupported_server(more_threads, s).find("thread prune: "));
  auto no_connection_router = make();
  no_connection_router.api_routers.erase({{}, nmos::fields::connection_port(s)});
  EXPECT_EQ(0u, unsupported_server(no_connection_router, s).find("error detail: "));
  auto fewer_listeners = make();
  fewer_listeners.http_listeners.pop_back();
  EXPECT_EQ(0u, unsupported_server(fewer_listeners, s).find("request guard: "));
}
