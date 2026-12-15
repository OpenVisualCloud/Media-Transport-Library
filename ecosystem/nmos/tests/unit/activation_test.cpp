/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Activation state machine against a fake binding: apply, mute, detach, rollback, and
 * the safe state after a failed rollback.
 */
// gtest before the nmos-cpp headers: the U() macro of cpprest breaks its templates
// clang-format off
#include <gtest/gtest.h>

#include <vector>

#include "engine/activation.h"
#include "nmos/json_fields.h"
// clang-format on

using namespace mtl_nmos;
using web::json::value;
using web::json::value_of;

namespace {

struct fake_binding : res_binding {
  std::vector<activation_request> calls;
  std::vector<int> results; /* consumed front to back; default 0 */
  int apply(const activation_request& r) override {
    calls.push_back(r);
    if (results.empty()) return 0;
    const int v = results.front();
    results.erase(results.begin());
    return v;
  }
};

res_desc desc(kind k, int legs = 1) {
  res_desc d;
  d.k = k;
  d.name = "s";
  for (int i = 0; i < legs; i++) {
    leg l;
    l.port_name = i ? "p1" : "p0";
    l.iface_ip = i ? "198.18.20.11" : "198.18.10.11";
    l.dst_ip = i ? "239.20.0.1" : "239.10.0.1";
    l.dst_port = l.src_port = 20000;
    l.rx_ip = l.dst_ip;
    l.rx_port = 20000;
    d.legs.push_back(l);
  }
  d.video.width = 640;
  d.video.height = 360;
  d.video.rate = nmos::rational(25, 1);
  d.video.sampling = "YCbCr-4:2:2";
  d.video.depth = 10;
  return d;
}

struct fixture {
  res_state s;
  fake_binding* fb;
  int forced_off = 0;
  explicit fixture(res_desc d) {
    s.desc = std::move(d);
    auto b = std::make_unique<fake_binding>();
    fb = b.get();
    s.binding = std::move(b);
    s.on_forced_off = [this] { forced_off++; };
    init_state(s);
  }
};

value tx_leg(const char* dst, bool on = true) {
  return value_of({{nmos::fields::source_ip, U("auto")},
                   {nmos::fields::destination_ip, value::string(dst)},
                   {nmos::fields::source_port, U("auto")},
                   {nmos::fields::destination_port, 20002},
                   {nmos::fields::rtp_enabled, on}});
}

value tx_tp(const char* dst) {
  return value_of({tx_leg(dst)});
}

value rx_leg(const value& mc, bool on = true) {
  return value_of({{nmos::fields::multicast_ip, mc},
                   {nmos::fields::source_ip, value::null()},
                   {nmos::fields::interface_ip, U("auto")},
                   {nmos::fields::destination_port, U("auto")},
                   {nmos::fields::rtp_enabled, on}});
}

value rx_tp(const value& mc) {
  return value_of({rx_leg(mc)});
}

}  // namespace

TEST(activation, tx_enable_applies_disable_mutes_every_port) {
  fixture f(desc(kind::st20p_tx, 2));
  auto tp = value_of({tx_leg("239.10.0.7"), tx_leg("239.20.0.7")});
  activate(f.s, true, tp);
  ASSERT_EQ(1u, f.fb->calls.size());
  EXPECT_TRUE(f.fb->calls[0].tx);
  EXPECT_EQ(apply_purpose::activate, f.fb->calls[0].purpose);
  EXPECT_EQ("239.10.0.7", f.fb->calls[0].tx_target.dst_ip[0]);
  EXPECT_TRUE(f.fb->calls[0].tx_target.leg_on[0]);
  EXPECT_TRUE(f.fb->calls[0].tx_target.leg_on[1]);
  EXPECT_EQ(U("198.18.10.11"),
            tp[0][nmos::fields::source_ip].as_string()); /* resolved in place */

  tp = value_of({tx_leg("239.10.0.7"), tx_leg("239.20.0.7")});
  activate(f.s, false, tp);
  ASSERT_EQ(2u, f.fb->calls.size()); /* a disable is an MTL call too: mute */
  EXPECT_FALSE(f.fb->calls[1].tx_target.leg_on[0]);
  EXPECT_FALSE(f.fb->calls[1].tx_target.leg_on[1]);
  EXPECT_FALSE(f.s.applied_tx.enable);

  tp = value_of({tx_leg("239.10.0.7"), tx_leg("239.20.0.7")});
  activate(f.s, true, tp);
  ASSERT_EQ(3u, f.fb->calls.size());
  EXPECT_TRUE(f.fb->calls[2].tx_target.leg_on[0]);
  EXPECT_TRUE(f.fb->calls[2].tx_target.leg_on[1]);
  EXPECT_EQ(0, f.forced_off);
}

TEST(activation, tx_one_port_disabled_is_muted_alone) {
  fixture f(desc(kind::st20p_tx, 2));
  auto tp = value_of({tx_leg("239.10.0.7"), tx_leg("239.20.0.7", false)});
  activate(f.s, true, tp);
  ASSERT_EQ(1u, f.fb->calls.size());
  EXPECT_TRUE(f.fb->calls[0].tx_target.enable);
  EXPECT_TRUE(f.fb->calls[0].tx_target.leg_on[0]);
  EXPECT_FALSE(f.fb->calls[0].tx_target.leg_on[1]);
}

TEST(activation, tx_same_destination_on_both_ports_is_applied) {
  fixture f(desc(kind::st20p_tx, 2));
  auto tp = value_of({tx_leg("239.10.0.7"), tx_leg("239.10.0.7")});
  EXPECT_NO_THROW(activate(f.s, true, tp));
  ASSERT_EQ(1u, f.fb->calls.size());
  EXPECT_EQ(f.fb->calls[0].tx_target.dst_ip[0], f.fb->calls[0].tx_target.dst_ip[1]);
}

TEST(activation, tx_new_destination_while_disabled_is_applied_at_enable) {
  fixture f(desc(kind::st20p_tx));
  auto tp = tx_tp("239.10.0.8");
  activate(f.s, false, tp);
  ASSERT_EQ(1u, f.fb->calls.size());
  EXPECT_FALSE(f.fb->calls[0].tx_target.leg_on[0]);
  EXPECT_EQ("239.10.0.8", f.s.applied_tx.dst_ip[0]); /* /active and the SDP follow */
  tp = tx_tp("239.10.0.8");
  activate(f.s, true, tp);
  ASSERT_EQ(2u, f.fb->calls.size());
  EXPECT_TRUE(f.fb->calls[1].tx_target.leg_on[0]);
  EXPECT_EQ("239.10.0.8", f.fb->calls[1].tx_target.dst_ip[0]);
  EXPECT_EQ(20002, f.fb->calls[1].tx_target.dst_port[0]);
}

TEST(activation, tx_failure_restores_previous_and_throws) {
  fixture f(desc(kind::st20p_tx));
  f.fb->results = {-EIO, 0};
  auto tp = tx_tp("198.18.10.99");
  EXPECT_THROW(activate(f.s, true, tp), activation_error);
  ASSERT_EQ(2u, f.fb->calls.size());
  EXPECT_EQ(apply_purpose::restore, f.fb->calls[1].purpose);
  EXPECT_EQ("239.10.0.1",
            f.fb->calls[1].tx_target.dst_ip[0]); /* restore to the created destination */
  EXPECT_TRUE(f.fb->calls[1].tx_target.leg_on[0]);
  EXPECT_EQ("239.10.0.1", f.s.applied_tx.dst_ip[0]);
  EXPECT_TRUE(f.s.applied_tx.enable);
  EXPECT_FALSE(f.s.forced_off);
  EXPECT_EQ(0, f.forced_off);
  EXPECT_EQ(1u, f.s.failures);
  EXPECT_EQ(1u, f.s.restores);
}

TEST(activation, tx_failed_rollback_mutes_every_port_and_recovers) {
  fixture f(desc(kind::st20p_tx, 2));
  f.fb->results = {-EIO, -ETIMEDOUT};
  auto tp = value_of({tx_leg("198.18.10.99"), tx_leg("198.18.20.99")});
  try {
    activate(f.s, true, tp);
    FAIL() << "must throw";
  } catch (const activation_error& e) {
    const std::string what = e.what();
    EXPECT_NE(std::string::npos, what.find("Input/output error (-5)")) << what;
    EXPECT_NE(std::string::npos, what.find("rollback failed too")) << what;
    EXPECT_NE(std::string::npos, what.find("master_enable forced to false")) << what;
  }
  ASSERT_EQ(3u, f.fb->calls.size()); /* activate, restore, mute */
  EXPECT_EQ(apply_purpose::safe, f.fb->calls[2].purpose);
  EXPECT_FALSE(f.fb->calls[2].tx_target.leg_on[0]);
  EXPECT_FALSE(f.fb->calls[2].tx_target.leg_on[1]);
  EXPECT_TRUE(f.s.forced_off);
  EXPECT_EQ(1, f.forced_off);
  EXPECT_FALSE(f.s.applied_tx.enable);
  EXPECT_EQ("239.10.0.1", f.s.applied_tx.dst_ip[0]); /* the last good destination stays */
  /* a failure in this state restores the muted state, which reads no address */
  f.fb->results = {-EIO, 0};
  tp = value_of({tx_leg("198.18.10.99"), tx_leg("198.18.20.99")});
  EXPECT_THROW(activate(f.s, true, tp), activation_error);
  ASSERT_EQ(5u, f.fb->calls.size());
  EXPECT_EQ(apply_purpose::restore, f.fb->calls[4].purpose);
  EXPECT_FALSE(f.fb->calls[4].tx_target.leg_on[0]);
  EXPECT_TRUE(f.s.forced_off); /* no success yet */
  EXPECT_EQ(1, f.forced_off);
  /* the next good activation recovers */
  tp = value_of({tx_leg("239.10.0.7"), tx_leg("239.20.0.7")});
  activate(f.s, true, tp);
  EXPECT_FALSE(f.s.forced_off);
  EXPECT_TRUE(f.s.applied_tx.enable);
  EXPECT_EQ("239.10.0.7", f.s.applied_tx.dst_ip[0]);
}

TEST(activation, rx_failed_rollback_detaches_every_port_and_recovers) {
  fixture f(desc(kind::st20p_rx, 2));
  f.fb->results = {-EIO, -EIO};
  auto tp = value_of(
      {rx_leg(value::string(U("239.10.0.5"))), rx_leg(value::string(U("239.20.0.5")))});
  EXPECT_THROW(activate(f.s, true, tp), activation_error);
  ASSERT_EQ(3u, f.fb->calls.size()); /* activate, restore, detach */
  EXPECT_EQ(apply_purpose::restore, f.fb->calls[1].purpose);
  EXPECT_EQ(apply_purpose::safe, f.fb->calls[2].purpose);
  EXPECT_FALSE(f.fb->calls[2].rx_target.leg_on[0]);
  EXPECT_FALSE(f.fb->calls[2].rx_target.leg_on[1]);
  EXPECT_TRUE(f.s.forced_off);
  EXPECT_EQ(1, f.forced_off);
  EXPECT_FALSE(f.s.applied_rx.enable);
  EXPECT_TRUE(
      rx_uses(f.s.desc, f.s.applied_rx).empty()); /* occupies no (group, port) now */
  /* the detach failing too changes nothing in the state machine */
  fixture g(desc(kind::st20p_rx));
  g.fb->results = {-EIO, -EIO, -EIO};
  tp = rx_tp(value::string(U("239.10.0.5")));
  EXPECT_THROW(activate(g.s, true, tp), activation_error);
  EXPECT_TRUE(g.s.forced_off);
  EXPECT_EQ(1, g.forced_off);
  /* recovery */
  tp = value_of(
      {rx_leg(value::string(U("239.10.0.6"))), rx_leg(value::string(U("239.20.0.6")))});
  activate(f.s, true, tp);
  EXPECT_FALSE(f.s.forced_off);
  EXPECT_TRUE(f.s.applied_rx.leg_on[0]);
  EXPECT_EQ("239.10.0.6", f.s.applied_rx.ip[0]);
}

TEST(activation, rx_check_runs_before_mtl) {
  fixture f(desc(kind::st20p_rx));
  auto tp = rx_tp(value::string(U("239.10.0.5")));
  EXPECT_THROW(activate(f.s, true, tp, [](const rx_plan&) { throw model_error("dup"); }),
               model_error);
  EXPECT_TRUE(f.fb->calls.empty());
  EXPECT_EQ("239.10.0.1", f.s.applied_rx.ip[0]);
}

TEST(activation, rx_failure_restores) {
  fixture f(desc(kind::st20p_rx));
  f.fb->results = {-EINVAL, 0};
  auto tp = rx_tp(value::string(U("239.10.0.5")));
  EXPECT_THROW(activate(f.s, true, tp), activation_error);
  ASSERT_EQ(2u, f.fb->calls.size());
  EXPECT_EQ("239.10.0.5", f.fb->calls[0].rx_target.ip[0]);
  EXPECT_EQ("239.10.0.1", f.fb->calls[1].rx_target.ip[0]);
  EXPECT_EQ(20000, f.fb->calls[1].rx_target.port[0]);
  EXPECT_FALSE(f.s.forced_off);
}

TEST(activation, rx_disable_detaches_and_unconfigured_stays_detached) {
  fixture f(desc(kind::st20p_rx));
  auto tp = rx_tp(value::string(U("239.10.0.5")));
  activate(f.s, false, tp);
  ASSERT_EQ(1u, f.fb->calls.size());
  EXPECT_FALSE(f.fb->calls[0].rx_target.leg_on[0]);
  tp = rx_tp(value::null());
  activate(f.s, true, tp); /* master_enable true, no address: detached, success */
  ASSERT_EQ(2u, f.fb->calls.size());
  EXPECT_FALSE(f.fb->calls[1].rx_target.leg_on[0]);
  EXPECT_TRUE(f.s.applied_rx.enable);
  tp = rx_tp(value::string(U("239.10.0.5")));
  activate(f.s, true, tp);
  EXPECT_TRUE(f.fb->calls[2].rx_target.leg_on[0]);
  EXPECT_EQ("239.10.0.5", f.fb->calls[2].rx_target.ip[0]);
}

TEST(activation, rx_one_port_disabled_is_detached_alone) {
  fixture f(desc(kind::st20p_rx, 2));
  auto tp = value_of({rx_leg(value::string(U("239.10.0.5"))),
                      rx_leg(value::string(U("239.20.0.5")), false)});
  activate(f.s, true, tp);
  ASSERT_EQ(1u, f.fb->calls.size());
  EXPECT_TRUE(f.fb->calls[0].rx_target.leg_on[0]);
  EXPECT_FALSE(f.fb->calls[0].rx_target.leg_on[1]);
}

TEST(activation, rx_resolve_error_never_applies) {
  fixture f(desc(kind::st20p_rx));
  auto tp = value_of(
      {rx_leg(value::string(U("239.10.0.5"))), rx_leg(value::string(U("239.10.0.6")))});
  EXPECT_THROW(activate(f.s, true, tp), model_error); /* two legs for a one-leg session */
  EXPECT_TRUE(f.fb->calls.empty());
}

TEST(activation, start_disabled_mutes_or_detaches_once_at_add) {
  for (kind k : {kind::st20p_rx, kind::st20p_tx, kind::st30p_tx, kind::st30p_rx}) {
    auto d = desc(k, 2);
    d.start_disabled = true;
    fixture f(d);
    EXPECT_EQ(0, apply_initial(f.s));
    ASSERT_EQ(1u, f.fb->calls.size());
    EXPECT_EQ(apply_purpose::safe, f.fb->calls[0].purpose);
    EXPECT_EQ(is_tx(k), f.fb->calls[0].tx);
    if (is_tx(k)) {
      EXPECT_FALSE(f.fb->calls[0].tx_target.leg_on[0]);
      EXPECT_FALSE(f.fb->calls[0].tx_target.leg_on[1]);
    } else {
      EXPECT_FALSE(f.fb->calls[0].rx_target.leg_on[0]);
      EXPECT_FALSE(f.fb->calls[0].rx_target.leg_on[1]);
    }
    f.fb->results = {-ENOTSUP};
    EXPECT_EQ(-ENOTSUP, apply_initial(f.s)); /* reported to the caller of add */
  }
  fixture g(desc(kind::st20p_tx));
  EXPECT_EQ(0, apply_initial(g.s));
  EXPECT_TRUE(g.fb->calls.empty()); /* not start_disabled: MTL untouched at add */
}

/* the engine commits master_enable false only for the latest failed rollback (the seq
 * of commit_forced_off is s.forced): each one must count */
TEST(activation, each_failed_rollback_counts_once) {
  fixture f(desc(kind::st20p_tx));
  f.fb->results = {-EIO, -EIO};
  auto tp = tx_tp("239.10.0.7");
  EXPECT_THROW(activate(f.s, true, tp), activation_error);
  EXPECT_EQ(1u, f.s.forced);
  f.fb->results = {-EIO, -EIO};
  tp = tx_tp("239.10.0.8");
  EXPECT_THROW(activate(f.s, true, tp), activation_error);
  EXPECT_EQ(2u, f.s.forced);
  EXPECT_EQ(2, f.forced_off);
  tp = tx_tp("239.10.0.9");
  activate(f.s, true, tp);
  EXPECT_EQ(2u, f.s.forced); /* a success clears forced_off, the count stays */
  EXPECT_FALSE(f.s.forced_off);
}
