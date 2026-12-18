/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * model/ builders: IDs, IS-04 resources, BCP-004-01 caps, IS-05 constraints, auto
 * resolution, activation plans, staging validation, sender SDP, ops translation.
 */
// gtest before the nmos-cpp headers: the U() macro of cpprest breaks its templates
// clang-format off
#include <gtest/gtest.h>
#include <mtl/mtl_api.h>
#include <mtl/st30_pipeline_api.h>
#include <mtl/st_pipeline_api.h>

#include <cstring>

#include "model/model.h"
#include "nmos/json_fields.h"
#include "nmos/settings.h"
#include "nmos/sdp_utils.h"
#include "sdp/sdp.h"
// clang-format on

using namespace mtl_nmos;
using web::json::value;
using web::json::value_of;

namespace {

nmos::settings settings() {
  nmos::settings s =
      value_of({{U("seed_id"), U("x")}, {U("host_address"), U("198.18.10.11")}});
  nmos::insert_node_default_settings(s);
  return s;
}

res_desc video_tx(int legs = 1) {
  res_desc d;
  d.k = kind::st20p_tx;
  d.name = d.label = d.group = "tx1";
  d.role = "Video";
  d.payload_type = 96;
  for (int i = 0; i < legs; i++) {
    leg l;
    l.port_name = i ? "kernel:eth1" : "kernel:eth0";
    l.iface_ip = i ? "198.18.20.11" : "198.18.10.11";
    l.dst_ip = i ? "239.20.0.1" : "239.10.0.1";
    l.dst_port = 20000;
    l.src_port = 20000;
    d.legs.push_back(l);
  }
  d.video.width = 640;
  d.video.height = 360;
  d.video.rate = nmos::rational(25, 1);
  d.video.sampling = "YCbCr-4:2:2";
  d.video.depth = 10;
  d.video.packing = "2110BPM";
  return d;
}

res_desc video_rx(int legs = 1) {
  res_desc d = video_tx(legs);
  d.k = kind::st20p_rx;
  d.name = d.label = d.group = "rx1";
  for (auto& l : d.legs) {
    l.rx_ip = l.dst_ip;
    l.rx_port = 20000;
  }
  return d;
}

value tx_params(const char* dst, int port = 20000) {
  return value_of({{nmos::fields::source_ip, U("198.18.10.11")},
                   {nmos::fields::destination_ip, value::string(dst)},
                   {nmos::fields::source_port, 20000},
                   {nmos::fields::destination_port, port},
                   {nmos::fields::rtp_enabled, true}});
}

value rx_params(const value& mc, const value& src, int port = 20000, bool en = true,
                const char* ifip = "198.18.10.11") {
  return value_of({{nmos::fields::multicast_ip, mc},
                   {nmos::fields::source_ip, src},
                   {nmos::fields::interface_ip, value::string(ifip)},
                   {nmos::fields::destination_port, port},
                   {nmos::fields::rtp_enabled, en}});
}

}  // namespace

TEST(ids, repeatable_and_distinct) {
  const auto a = seed_uuid("host-a:3212");
  EXPECT_EQ(a, seed_uuid("host-a:3212"));
  EXPECT_NE(a, seed_uuid("host-b:3212"));
  const auto d = video_tx();
  EXPECT_EQ(make_res_ids(a, d).sender, make_res_ids(a, d).sender);
  auto r = d;
  r.k = kind::st20p_rx;
  EXPECT_NE(make_res_ids(a, d).sender, make_res_ids(a, r).sender);
  EXPECT_NE(make_res_ids(a, d).source, make_res_ids(seed_uuid("host-b:3212"), d).source);
  EXPECT_NE(node_id(a), device_id(a));
}

TEST(is04, sender_receiver_basics) {
  const auto seed = seed_uuid("s");
  const auto s = settings();
  auto d = video_tx(2);
  const auto snd = make_sender(seed, d, s);
  EXPECT_EQ(U("urn:x-nmos:transport:rtp"), nmos::fields::transport(snd.data));
  EXPECT_EQ(2u, snd.data.at(U("interface_bindings")).size());
  EXPECT_EQ(
      U("tx1:Video"),
      snd.data.at(U("tags")).at(U("urn:x-nmos:tag:grouphint/v1.0")).at(0).as_string());
  EXPECT_EQ(U("2110TPN"), snd.data.at(U("st2110_21_sender_type")).as_string());

  auto rd = video_rx();
  const auto rcv = make_receiver(seed, rd, s);
  const auto& cs = rcv.data.at(U("caps")).at(U("constraint_sets"));
  ASSERT_EQ(1u, cs.size());
  EXPECT_EQ(640, cs.at(0)
                     .at(U("urn:x-nmos:cap:format:frame_width"))
                     .at(U("enum"))
                     .at(0)
                     .as_integer());
  EXPECT_EQ(U("progressive"), cs.at(0)
                                  .at(U("urn:x-nmos:cap:format:interlace_mode"))
                                  .at(U("enum"))
                                  .at(0)
                                  .as_string());
}

TEST(is04, interlaced_caps_exclude_psf) {
  auto d = video_rx();
  d.video.interlaced = true;
  const auto caps = make_receiver_caps(d);
  const auto& im = caps.at(0).at(U("urn:x-nmos:cap:format:interlace_mode")).at(U("enum"));
  ASSERT_EQ(2u, im.size());
  for (auto& v : im.as_array()) EXPECT_NE(U("interlaced_psf"), v.as_string());
}

TEST(is05, constraints_tx_fixed_source) {
  const auto c = make_constraints(video_tx());
  ASSERT_EQ(1u, c.size());
  EXPECT_EQ(U("198.18.10.11"),
            c.at(0).at(U("source_ip")).at(U("enum")).at(0).as_string());
  EXPECT_EQ(20000, c.at(0).at(U("source_port")).at(U("enum")).at(0).as_integer());
}

TEST(is05, constraints_rtp_enabled_unconstrained) {
  /* a port can be disabled alone: muted on a sender, detached on a receiver (nmos-cpp
   * also sets rtp_enabled false on the second leg for a one-leg SDP) */
  for (const auto& c : {make_constraints(video_rx(2)), make_constraints(video_tx(2))}) {
    ASSERT_EQ(2u, c.size());
    for (auto& l : c.as_array())
      EXPECT_FALSE(l.at(U("rtp_enabled")).has_field(U("enum")));
  }
  EXPECT_TRUE(
      make_constraints(video_rx()).at(0).at(U("interface_ip")).has_field(U("enum")));
}

TEST(is05, initial_active_reflects_session) {
  const auto seed = seed_uuid("s");
  auto d = video_tx();
  d.start_disabled = true;
  const auto conn = make_connection_sender(seed, d);
  const auto& act = conn.data.at(nmos::fields::endpoint_active);
  EXPECT_FALSE(act.at(U("master_enable")).as_bool());
  EXPECT_EQ(U("239.10.0.1"),
            act.at(U("transport_params")).at(0).at(U("destination_ip")).as_string());
}

/* /active of a receiver created with an SSM source shows that source */
TEST(is05, initial_rx_active_has_the_ssm_source) {
  auto d = video_rx();
  d.legs[0].ssm_ip = "198.18.10.21";
  const auto conn = make_connection_receiver(seed_uuid("s"), d);
  const auto& tp =
      conn.data.at(nmos::fields::endpoint_active).at(U("transport_params")).at(0);
  EXPECT_EQ(U("239.10.0.1"), tp.at(U("multicast_ip")).as_string());
  EXPECT_EQ(U("198.18.10.21"), tp.at(U("source_ip")).as_string());
}

TEST(resolve, tx_auto_keeps_configured_destination) {
  auto d = video_tx();
  value tp = value_of({value_of({{nmos::fields::source_ip, U("auto")},
                                 {nmos::fields::destination_ip, U("auto")},
                                 {nmos::fields::source_port, U("auto")},
                                 {nmos::fields::destination_port, U("auto")},
                                 {nmos::fields::rtp_enabled, true}})});
  resolve_auto(d, tp);
  EXPECT_EQ(U("198.18.10.11"), tp.at(0).at(U("source_ip")).as_string());
  EXPECT_EQ(U("239.10.0.1"), tp.at(0).at(U("destination_ip")).as_string());
  EXPECT_EQ(20000, tp.at(0).at(U("destination_port")).as_integer());
}

TEST(resolve, rx_auto) {
  auto d = video_rx();
  value tp = value_of({rx_params(value::null(), value::null(), 0)});
  tp[0][U("interface_ip")] = value::string(U("auto"));
  tp[0][U("destination_port")] = value::string(U("auto"));
  resolve_auto(d, tp);
  EXPECT_EQ(U("198.18.10.11"), tp.at(0).at(U("interface_ip")).as_string());
  EXPECT_EQ(20000, tp.at(0).at(U("destination_port")).as_integer());
}

TEST(plan, tx_limits) {
  auto d = video_tx();
  EXPECT_NO_THROW(plan_tx(d, true, value_of({tx_params("239.10.0.9")})));
  EXPECT_THROW(plan_tx(d, true, value_of({tx_params("ff0e::1")})), model_error);
  EXPECT_THROW(plan_tx(d, true, value_of({tx_params("0.0.0.0")})), model_error);
  auto p = tx_params("239.10.0.9");
  p[U("source_port")] = 5004;
  EXPECT_THROW(plan_tx(d, true, value_of({p})), model_error);
  /* as_integer() keeps the low 32 bits: 2^32 + 1 must not reach MTL as port 1 */
  p = tx_params("239.10.0.9");
  p[U("destination_port")] = value::number(int64_t(4294967297));
  EXPECT_THROW(plan_tx(d, true, value_of({p})), model_error);
}

TEST(plan, tx_source_ip_is_the_port_ip) {
  auto p = tx_params("239.10.0.9");
  p[U("source_ip")] = value::string(U("198.18.10.12"));
  EXPECT_THROW(plan_tx(video_tx(), true, value_of({p})), model_error);
}

TEST(plan, tx_port_disabled_is_muted) {
  auto d = video_tx(2);
  auto p1 = tx_params("239.10.0.9");
  auto p2 = tx_params("239.20.0.9");
  p2[U("source_ip")] = value::string(U("198.18.20.11"));
  auto plan = plan_tx(d, true, value_of({p1, p2}));
  EXPECT_TRUE(plan.leg_on[0]);
  EXPECT_TRUE(plan.leg_on[1]);
  p2[U("rtp_enabled")] = value::boolean(false);
  plan = plan_tx(d, true, value_of({p1, p2}));
  EXPECT_TRUE(plan.enable);
  EXPECT_TRUE(plan.leg_on[0]);
  EXPECT_FALSE(plan.leg_on[1]);
  EXPECT_EQ("239.20.0.9", plan.dst_ip[1]); /* kept for /active and the next enable */
  plan = plan_tx(d, false, value_of({p1, p2}));
  EXPECT_FALSE(plan.leg_on[0]);
  EXPECT_FALSE(plan.leg_on[1]);
}

TEST(plan, tx_same_destination_on_both_ports) {
  auto d = video_tx(2);
  auto p2 = tx_params("239.10.0.9");
  p2[U("source_ip")] = value::string(U("198.18.20.11"));
  const auto tp = value_of({tx_params("239.10.0.9"), p2});
  const auto plan = plan_tx(d, true, tp);
  EXPECT_EQ(plan.dst_ip[0], plan.dst_ip[1]);
  auto staged = value_of({{U("master_enable"), true}, {U("transport_params"), tp}});
  EXPECT_NO_THROW(validate_staged(d, staged, nullptr));
  staged[U("transport_params")] =
      value_of({tx_params("198.18.10.50"), tx_params("198.18.10.50")});
  EXPECT_NO_THROW(validate_staged(d, staged, nullptr));
}

TEST(plan, mute_and_detach_reach_mtl) {
  tx_plan t;
  t.enable = true;
  t.legs = 2;
  t.leg_on = {{true, false}};
  t.dst_ip = {{"239.10.0.9", "239.20.0.9"}};
  t.dst_port = {{20000, 20002}};
  struct st_tx_dest_info dst;
  memset(&dst, 0xff, sizeof(dst));
  ASSERT_EQ(0, to_dest_info(t, &dst));
  EXPECT_FALSE(dst.mute[0]);
  EXPECT_TRUE(dst.mute[1]);
  EXPECT_EQ(239, dst.dip_addr[0][0]);
  EXPECT_EQ(9, dst.dip_addr[0][3]);
  EXPECT_EQ(20000, dst.udp_port[0]);
  EXPECT_EQ(0, dst.dip_addr[1][0]); /* a muted port carries no address */
  EXPECT_EQ(0, dst.udp_port[1]);
  t.leg_on = {{false, false}};
  t.dst_ip = {
      {"", "not-an-address"}}; /* never read: mute all cannot fail on an address */
  ASSERT_EQ(0, to_dest_info(t, &dst));
  EXPECT_TRUE(dst.mute[0]);
  EXPECT_TRUE(dst.mute[1]);
  t.leg_on = {{true, true}};
  EXPECT_EQ(-EINVAL, to_dest_info(t, &dst));
  t.legs = 1;
  t.dst_ip[0] = "198.18.10.50";
  ASSERT_EQ(0, to_dest_info(t, &dst));
  EXPECT_FALSE(dst.mute[0]);
  EXPECT_FALSE(dst.mute[1]); /* beyond the session's ports: zero */

  rx_plan r;
  r.enable = true;
  r.legs = 2;
  r.leg_on = {{false, true}};
  r.ip = {{"239.10.0.1", "239.20.0.1"}};
  r.ssm = {{"", "198.18.20.21"}};
  r.port = {{20000, 20000}};
  struct st_rx_source_info src;
  memset(&src, 0xff, sizeof(src));
  ASSERT_EQ(0, to_source_info(r, &src));
  EXPECT_TRUE(src.detach[0]);
  EXPECT_FALSE(src.detach[1]);
  EXPECT_EQ(0, src.ip_addr[0][0]); /* a detached port carries no address */
  EXPECT_EQ(0, src.udp_port[0]);
  EXPECT_EQ(239, src.ip_addr[1][0]);
  EXPECT_EQ(198, src.mcast_sip_addr[1][0]);
  EXPECT_EQ(20000, src.udp_port[1]);
  r.leg_on = {{false, false}};
  ASSERT_EQ(0, to_source_info(r, &src));
  EXPECT_TRUE(src.detach[0]);
  EXPECT_TRUE(src.detach[1]);
}

TEST(plan, mtl_structs_have_mute_and_detach) {
  /* the library needs an MTL with per-port mute and detach in the update structs */
  EXPECT_EQ(sizeof(bool) * MTL_SESSION_PORT_MAX, sizeof(st_tx_dest_info::mute));
  EXPECT_EQ(sizeof(bool) * MTL_SESSION_PORT_MAX, sizeof(st_rx_source_info::detach));
  /* and no field that to_dest_info() and to_source_info() leave unset */
  struct st_tx_dest_info dst;
  EXPECT_EQ(sizeof(dst.dip_addr) + sizeof(dst.udp_port) + sizeof(dst.mute), sizeof(dst));
  struct st_rx_source_info src;
  EXPECT_EQ(sizeof(src.ip_addr) + sizeof(src.udp_port) + sizeof(src.mcast_sip_addr) +
                sizeof(src.detach),
            sizeof(src));
}

TEST(plan, rx_unconfigured_is_detached_not_error) {
  auto d = video_rx();
  const auto plan = plan_rx(d, true, value_of({rx_params(value::null(), value::null())}));
  EXPECT_TRUE(plan.enable);
  EXPECT_FALSE(plan.leg_on[0]);
}

TEST(plan, rx_second_leg_disabled_is_detached) {
  auto d = video_rx(2);
  auto l1 = rx_params(value::string(U("239.10.0.1")), value::null());
  auto l2 = rx_params(value::null(), value::null(), 20000, false, "198.18.20.11");
  const auto plan = plan_rx(d, true, value_of({l1, l2}));
  EXPECT_TRUE(plan.leg_on[0]);
  EXPECT_FALSE(plan.leg_on[1]);
  EXPECT_EQ("239.10.0.1", plan.ip[0]);
}

TEST(plan, rx_multicast_ssm_and_unicast) {
  auto d = video_rx();
  auto plan = plan_rx(d, true,
                      value_of({rx_params(value::string(U("239.10.0.1")),
                                          value::string(U("198.18.10.21")))}));
  EXPECT_EQ("239.10.0.1", plan.ip[0]);
  EXPECT_EQ("198.18.10.21", plan.ssm[0]);
  plan = plan_rx(d, true,
                 value_of({rx_params(value::null(), value::string(U("198.18.10.21")))}));
  EXPECT_EQ("198.18.10.21", plan.ip[0]);
  EXPECT_TRUE(plan.ssm[0].empty());
  plan = plan_rx(d, false,
                 value_of({rx_params(value::string(U("239.10.0.1")), value::null())}));
  EXPECT_FALSE(plan.leg_on[0]);
  EXPECT_THROW(plan_rx(d, true,
                       value_of({rx_params(value::string(U("239.10.0.1")), value::null(),
                                           20000, true, "198.18.10.99")})),
               model_error);
}

/* MTL refuses one unicast source on both ST 2022-7 legs; one group on both is fine */
TEST(plan, rx_2022_7_same_unicast_source_on_both_legs) {
  auto d = video_rx(2);
  auto l1 = rx_params(value::null(), value::string(U("198.18.10.21")));
  auto l2 = rx_params(value::null(), value::string(U("198.18.10.21")), 20000, true,
                      "198.18.20.11");
  EXPECT_THROW(plan_rx(d, true, value_of({l1, l2})), model_error);
  l2[U("rtp_enabled")] = value::boolean(false);
  EXPECT_NO_THROW(plan_rx(d, true, value_of({l1, l2}))); /* the second leg is off */
  auto m2 = rx_params(value::string(U("239.10.0.1")), value::null(), 20000, true,
                      "198.18.20.11");
  EXPECT_NO_THROW(plan_rx(
      d, true, value_of({rx_params(value::string(U("239.10.0.1")), value::null()), m2})));
}

TEST(staging, static_checks) {
  auto staged = value_of({{U("master_enable"), true},
                          {U("transport_params"), value_of({tx_params("ff0e::1")})}});
  EXPECT_THROW(validate_staged(video_tx(), staged, nullptr), model_error);
  staged[U("transport_params")] = value_of({tx_params("0.0.0.0")});
  EXPECT_THROW(validate_staged(video_tx(), staged, nullptr), model_error);
  staged[U("transport_params")] = value_of({tx_params("auto")});
  EXPECT_NO_THROW(validate_staged(video_tx(), staged, nullptr));
}

TEST(staging, address_classes) {
  auto staged =
      value_of({{U("master_enable"), true}, {U("transport_params"), value::array()}});
  for (auto bad : {"255.255.255.255", "224.0.0.1", "127.0.0.1", "0.1.2.3", "240.0.0.1",
                   "198.18.10.11"}) {
    staged[U("transport_params")] = value_of({tx_params(bad)});
    EXPECT_THROW(validate_staged(video_tx(), staged, nullptr, {"198.18.10.11"}),
                 model_error)
        << bad;
  }
  for (auto good : {"239.1.2.3", "198.18.10.13", "232.0.0.1"}) {
    staged[U("transport_params")] = value_of({tx_params(good)});
    EXPECT_NO_THROW(validate_staged(video_tx(), staged, nullptr, {"198.18.10.11"}))
        << good;
  }
  /* receivers: group must be routable multicast, source a usable unicast address (its own
   * IP is fine: a sender in the same host) */
  const auto rx = [&](const value& mc, const value& src) {
    staged[U("transport_params")] = value_of({rx_params(mc, src)});
    validate_staged(video_rx(), staged, nullptr, {"198.18.10.11"});
  };
  EXPECT_THROW(rx(value::string(U("224.0.0.1")), value::null()), model_error);
  EXPECT_THROW(rx(value::string(U("198.18.10.5")), value::null()), model_error);
  EXPECT_THROW(rx(value::string(U("239.1.1.1")), value::string(U("127.0.0.1"))),
               model_error);
  EXPECT_THROW(rx(value::null(), value::string(U("255.255.255.255"))), model_error);
  EXPECT_THROW(rx(value::null(), value::string(U("ff0e::1"))), model_error);
  EXPECT_NO_THROW(rx(value::string(U("239.1.1.1")), value::string(U("198.18.10.11"))));
  EXPECT_NO_THROW(rx(value::null(), value::string(U("198.18.10.11"))));
  /* corner c13: with a group set, a multicast source_ip was accepted at staging and
   * failed at activation (500); the lenient "group in source_ip" form (no multicast_ip)
   * stays */
  EXPECT_THROW(rx(value::string(U("239.1.1.1")), value::string(U("239.2.2.2"))),
               model_error);
  EXPECT_THROW(rx(value::string(U("239.1.1.1")), value::string(U("224.0.0.1"))),
               model_error);
  EXPECT_NO_THROW(rx(value::null(), value::string(U("239.2.2.2"))));
}

/* corner c11: a port that came from a transport file (m=video 99999) bypasses the PATCH
 * schema; it must be refused at staging, not at activation */
TEST(staging, rx_port_range) {
  for (int port : {0, -1, 65536, 99999}) {
    auto staged = value_of(
        {{U("master_enable"), true},
         {U("transport_params"),
          value_of({rx_params(value::string(U("239.1.1.1")), value::null(), port)})}});
    EXPECT_THROW(validate_staged(video_rx(), staged, nullptr), model_error) << port;
  }
  /* beyond 32 bits, as the SDP parser gives them (m=video 9007199254740993) */
  for (auto port :
       {value::number(int64_t(4294967297)), value::number(int64_t(-4294967295)),
        value::number(uint64_t(9007199254740993ull))}) {
    auto leg = rx_params(value::string(U("239.1.1.1")), value::null());
    leg[U("destination_port")] = port;
    auto staged =
        value_of({{U("master_enable"), true}, {U("transport_params"), value_of({leg})}});
    EXPECT_THROW(validate_staged(video_rx(), staged, nullptr), model_error)
        << utility::us2s(port.serialize());
  }
  auto staged = value_of(
      {{U("master_enable"), true},
       {U("transport_params"),
        value_of({rx_params(value::string(U("239.1.1.1")), value::null(), 65535)})}});
  EXPECT_NO_THROW(validate_staged(video_rx(), staged, nullptr));
}

/* a unicast leg that got a transport file or a port but no source address
 * cannot receive in MTL: 400, not a silent detach. A leg with nothing set stays detached.
 */
TEST(staging, rx_unicast_without_source) {
  auto leg = rx_params(value::null(), value::null());
  auto staged =
      value_of({{U("master_enable"), true}, {U("transport_params"), value_of({leg})}});
  EXPECT_THROW(validate_staged(video_rx(), staged, nullptr), model_error); /* port set */
  staged[U("master_enable")] = value::boolean(false);
  EXPECT_NO_THROW(validate_staged(video_rx(), staged, nullptr)); /* disabled: detached */
  staged[U("master_enable")] = value::boolean(true);
  leg[U("destination_port")] = value::string(U("auto"));
  staged[U("transport_params")] = value_of({leg});
  EXPECT_NO_THROW(
      validate_staged(video_rx(), staged, nullptr)); /* all-null leg: unconfigured */
  staged[U("transport_file")] =
      value_of({{U("type"), U("application/sdp")}, {U("data"), U("v=0\r\n")}});
  EXPECT_THROW(validate_staged(video_rx(), staged, nullptr),
               model_error); /* SDP without source */
  leg[U("rtp_enabled")] = value::boolean(false);
  staged[U("transport_params")] = value_of({leg});
  EXPECT_NO_THROW(validate_staged(video_rx(), staged, nullptr)); /* leg disabled */
}

/* one (group or source, port) on an MTL port cannot go to two receivers */
TEST(staging, rx_duplicate_group_port) {
  auto d = video_rx();
  rx_plan p;
  p.enable = true;
  p.legs = 1;
  p.leg_on[0] = true;
  p.ip[0] = "239.10.0.1";
  p.port[0] = 20000;
  std::vector<rx_use> others = {{"rx9", "kernel:eth0", true, "239.10.0.1", 20000}};
  EXPECT_THROW(check_rx_conflict(d, p, others), model_error);
  try {
    check_rx_conflict(d, p, others);
  } catch (const model_error& e) {
    EXPECT_NE(std::string::npos, std::string(e.what()).find("rx9"));
  }
  others[0].port = 20002;
  EXPECT_NO_THROW(check_rx_conflict(d, p, others)); /* other port */
  others[0] = {"rx9", "kernel:eth1", true, "239.10.0.1", 20000};
  EXPECT_NO_THROW(check_rx_conflict(d, p, others)); /* other MTL port */
  others[0] = {"rx1", "kernel:eth0", true, "239.10.0.1", 20000};
  EXPECT_NO_THROW(check_rx_conflict(d, p, others)); /* itself */
  others[0] = {"rx9", "kernel:eth0", true, "239.10.0.2", 20000};
  EXPECT_NO_THROW(check_rx_conflict(d, p, others)); /* other group, same port */
  p.leg_on[0] = false;
  others[0] = {"rx9", "kernel:eth0", true, "239.10.0.1", 20000};
  EXPECT_NO_THROW(check_rx_conflict(d, p, others)); /* a detached leg uses nothing */
  /* unicast: same source+port always; on a kernel-socket port the UDP port alone */
  p.leg_on[0] = true;
  p.ip[0] = "198.18.10.21";
  others[0] = {"rx9", "kernel:eth0", true, "198.18.10.22", 20000};
  EXPECT_NO_THROW(check_rx_conflict(d, p, others));
  d.legs[0].kernel_socket = true;
  EXPECT_THROW(check_rx_conflict(d, p, others), model_error);
  /* staged form: only when master_enable and an activation is requested */
  d = video_rx();
  others[0] = {"rx9", "kernel:eth0", false, "239.10.0.1", 20000};
  auto staged =
      value_of({{U("master_enable"), true},
                {U("activation"), value_of({{U("mode"), U("activate_immediate")}})},
                {U("transport_params"),
                 value_of({rx_params(value::string(U("239.10.0.1")), value::null())})}});
  EXPECT_THROW(check_rx_conflict_staged(d, staged, others), model_error);
  staged[U("activation")][U("mode")] = value::null();
  EXPECT_NO_THROW(check_rx_conflict_staged(d, staged, others));
  staged[U("activation")][U("mode")] = value::string(U("activate_immediate"));
  staged[U("master_enable")] = value::boolean(false);
  EXPECT_NO_THROW(check_rx_conflict_staged(d, staged, others));
}

TEST(config, host_address_policy) {
  std::vector<iface> ifs = {
      {"0000:af:01.0", "02-00-00-00-00-01", "192.168.96.2", false, false},
      {"kernel:eth0", "02-00-00-00-00-02", "198.18.10.11", true, true}};
  EXPECT_EQ(EINVAL, check_host_address("", ifs).err);           /* required, no default */
  EXPECT_EQ(EINVAL, check_host_address("node-a.lab", ifs).err); /* IPv4 literal */
  EXPECT_EQ(EINVAL, check_host_address("0.0.0.0", ifs).err);
  EXPECT_EQ(EINVAL, check_host_address("192.168.96.2", ifs).err); /* DPDK-owned port IP */
  auto r = check_host_address("198.18.10.11", ifs); /* kernel-backed port IP: warn */
  EXPECT_EQ(0, r.err);
  EXPECT_TRUE(r.warn);
  EXPECT_FALSE(r.msg.empty());
  r = check_host_address("10.0.0.5", ifs);
  EXPECT_EQ(0, r.err);
  EXPECT_FALSE(r.warn);
}

TEST(config, registry_url_required_and_http) {
  EXPECT_FALSE(check_registry_url("").empty()); /* no DNS-SD fallback */
  EXPECT_TRUE(check_registry_url("http://10.0.0.2:8010").empty());
  EXPECT_TRUE(check_registry_url("http://registry.lab/x-nmos/registration/v1.3").empty());
  EXPECT_FALSE(check_registry_url("10.0.0.2:8010").empty());
  EXPECT_FALSE(check_registry_url("https://10.0.0.2").empty());
  EXPECT_FALSE(check_registry_url("http://").empty());
  EXPECT_FALSE(check_registry_url("http://user:pw@10.0.0.2").empty());
}

TEST(config, arp_timeout_must_be_1_to_3) {
  EXPECT_FALSE(check_arp_timeout(0).empty()); /* 60 s in MTL */
  EXPECT_TRUE(check_arp_timeout(1).empty());
  EXPECT_TRUE(check_arp_timeout(3).empty());
  EXPECT_FALSE(check_arp_timeout(4).empty());
  EXPECT_FALSE(check_arp_timeout(60).empty());
}

TEST(is04, interface_port_id_and_chassis_from_port_mac) {
  const uint8_t mac[6] = {0x02, 0xAB, 0x00, 0x10, 0xff, 0x01};
  EXPECT_EQ("02-ab-00-10-ff-01", format_mac(mac));
  const uint8_t none[6] = {0};
  node_desc n;
  n.label = "n";
  n.ifaces = {{"kernel:lo", format_mac(none), "127.0.0.1", true, true},
              {"0000:af:01.0", format_mac(mac), "192.168.96.2", false, false}};
  auto ifs = make_node(seed_uuid("s"), n, settings()).data.at(U("interfaces"));
  ASSERT_EQ(2u, ifs.size());
  for (auto& i : ifs.as_array()) {
    /* one chassis for the node: the first port that has a MAC */
    EXPECT_EQ(U("02-ab-00-10-ff-01"), i.at(U("chassis_id")).as_string());
    EXPECT_EQ(i.at(U("name")).as_string() == U("kernel:lo") ? U("00-00-00-00-00-00")
                                                            : U("02-ab-00-10-ff-01"),
              i.at(U("port_id")).as_string());
  }
  n.ifaces.pop_back();
  ifs = make_node(seed_uuid("s"), n, settings()).data.at(U("interfaces"));
  EXPECT_TRUE(ifs.at(0).at(U("chassis_id")).is_null());
  EXPECT_EQ(U("00-00-00-00-00-00"), ifs.at(0).at(U("port_id")).as_string());
}

static std::string rx_sdp(unsigned w, int pt, const char* extra = "") {
  return std::string("v=0\r\no=- 1 1 IN IP4 198.18.10.21\r\ns=t\r\nt=0 0\r\n") +
         "m=video 20000 RTP/AVP " + std::to_string(pt) +
         "\r\nc=IN IP4 239.10.0.1/32\r\na=source-filter: incl IN IP4 239.10.0.1 "
         "198.18.10.21\r\n"
         "a=ts-refclk:localmac=02-00-00-00-00-01\r\na=mediaclk:direct=0\r\n" +
         "a=rtpmap:" + std::to_string(pt) + " raw/90000\r\na=fmtp:" + std::to_string(pt) +
         " sampling=YCbCr-4:2:2; width=" + std::to_string(w) +
         "; height=360; exactframerate=25; depth=10; TCS=SDR; colorimetry=BT709; "
         "PM=2110GPM; "
         "SSN=ST2110-20:2017; TP=2110TPN; \r\n" +
         extra;
}

TEST(staging, receiver_sdp_caps_pt_ssrc) {
  const auto seed = seed_uuid("s");
  auto d = video_rx();
  const auto rcv = make_receiver(seed, d, settings());
  EXPECT_NO_THROW(validate_receiver_sdp(d, rcv.data, rx_sdp(640, 96)));
  EXPECT_THROW(validate_receiver_sdp(d, rcv.data, rx_sdp(1920, 96)), model_error);
  EXPECT_THROW(validate_receiver_sdp(d, rcv.data, rx_sdp(640, 97)), model_error);
  d.payload_type = 0; /* PT filter off: any PT */
  EXPECT_NO_THROW(validate_receiver_sdp(d, rcv.data, rx_sdp(640, 97)));
  d.ssrc = 1234;
  EXPECT_THROW(
      validate_receiver_sdp(d, rcv.data, rx_sdp(640, 97, "a=ssrc:999 cname:x\r\n")),
      model_error);
  EXPECT_NO_THROW(
      validate_receiver_sdp(d, rcv.data, rx_sdp(640, 97, "a=ssrc:1234 cname:x\r\n")));
}

/* a staged SDP whose ssrc is beyond 32 bits is the controller's error (400): only the
 * a=ssrc line counts, not an attribute value that holds "a=ssrc:" */
TEST(staging, receiver_sdp_ssrc_out_of_range) {
  auto d = video_rx();
  d.payload_type = 0;
  d.ssrc = 1234567890;
  const auto rcv = make_receiver(seed_uuid("s"), d, settings());
  EXPECT_THROW(validate_receiver_sdp(d, rcv.data,
                                     rx_sdp(640, 97,
                                            "a=x-note:a=ssrc:99999999999999999999\r\n"
                                            "a=ssrc:12345678901 cname:x\r\n")),
               model_error);
}

TEST(staging, receiver_sdp_ssrc_from_its_line_only) {
  auto d = video_rx();
  d.payload_type = 0;
  d.ssrc = 1234;
  const auto rcv = make_receiver(seed_uuid("s"), d, settings());
  EXPECT_NO_THROW(validate_receiver_sdp(
      d, rcv.data, rx_sdp(640, 97, "a=x-note:a=ssrc:5\r\na=ssrc:1234 cname:x\r\n")));
}

TEST(sdp, sender_two_legs_dup_crlf_pm) {
  const auto seed = seed_uuid("s");
  const auto s = settings();
  node_desc nd;
  nd.label = "n";
  nd.ifaces = {{"kernel:eth0", "02-42-c6-12-0a-0b", "198.18.10.11"},
               {"kernel:eth1", "02-42-c6-12-14-0b", "198.18.20.11"}};
  auto d = video_tx(2);
  const auto node = make_node(seed, nd, s);
  const auto src = make_source(seed, d, s);
  const auto flow = make_flow(seed, d, s);
  const auto snd = make_sender(seed, d, s);
  auto p2 = tx_params("239.20.0.1");
  p2[U("source_ip")] = value::string(U("198.18.20.11"));
  const auto sdp = make_sender_sdp(node.data, src.data, flow.data, snd.data, d,
                                   value_of({tx_params("239.10.0.1"), p2}));
  EXPECT_NE(std::string::npos, sdp.find("a=group:DUP PRIMARY SECONDARY\r\n"));
  EXPECT_NE(std::string::npos, sdp.find("PM=2110BPM"));
  EXPECT_NE(std::string::npos, sdp.find("a=ts-refclk:localmac=02-42-C6-12-0A-0B"));
  EXPECT_NE(std::string::npos, sdp.find("m=video 20000 RTP/AVP 96\r\n"));
  EXPECT_EQ(std::string::npos, sdp.find("\n\n"));
  for (size_t i = sdp.find('\n'); i != std::string::npos; i = sdp.find('\n', i + 1))
    ASSERT_EQ('\r', sdp[i - 1]);
}

static std::string ip_of(void*, const char* port) {
  return std::string(port) == "kernel:eth1" ? "198.18.20.11" : "198.18.10.11";
}

TEST(translate, interlaced_rate_and_ports) {
  st20p_tx_ops ops;
  memset(&ops, 0, sizeof(ops));
  ops.name = "tx1";
  ops.port.num_port = 1;
  (void)snprintf(ops.port.port[0], MTL_PORT_MAX_LEN, "kernel:eth0");
  uint8_t ip[4] = {239, 10, 0, 1};
  memcpy(ops.port.dip_addr[0], ip, 4);
  ops.port.udp_port[0] = 20000;
  ops.port.udp_src_port[0] = 20000;
  ops.port.payload_type = 96;
  ops.width = 1920;
  ops.height = 1080;
  ops.fps = ST_FPS_P59_94;
  ops.interlaced = true;
  ops.transport_fmt = ST20_FMT_YUV_422_10BIT;
  auto d = desc_from_st20p_tx(&ops, nullptr, ip_of, nullptr);
  /* MTL fps is the field rate for interlaced: 59.94 fields = 29.97 frames */
  EXPECT_EQ(nmos::rational(30000, 1001), d.video.rate);
  EXPECT_EQ("239.10.0.1", d.legs[0].dst_ip);
  ops.interlaced = false;
  EXPECT_EQ(nmos::rational(60000, 1001),
            desc_from_st20p_tx(&ops, nullptr, ip_of, nullptr).video.rate);
  ops.port.udp_src_port[0] = 0;
  EXPECT_THROW(desc_from_st20p_tx(&ops, nullptr, ip_of, nullptr), model_error);
  ops.port.udp_src_port[0] = 20000;
  ops.transport_fmt = ST20_FMT_YUV_422_PLANAR10LE;
  EXPECT_THROW(desc_from_st20p_tx(&ops, nullptr, ip_of, nullptr), model_error);
}

/* payload_type 0 means "MTL default" on TX: advertise what is on the wire */
TEST(translate, tx_payload_type_zero_is_mtl_default) {
  st20p_tx_ops v;
  memset(&v, 0, sizeof(v));
  v.name = "tx1";
  v.port.num_port = 1;
  (void)snprintf(v.port.port[0], MTL_PORT_MAX_LEN, "kernel:eth0");
  uint8_t ip[4] = {239, 10, 0, 1};
  memcpy(v.port.dip_addr[0], ip, 4);
  v.port.udp_port[0] = v.port.udp_src_port[0] = 20000;
  v.width = 640;
  v.height = 360;
  v.fps = ST_FPS_P25;
  v.transport_fmt = ST20_FMT_YUV_422_10BIT;
  auto d = desc_from_st20p_tx(&v, nullptr, ip_of, nullptr);
  EXPECT_EQ(112, d.payload_type);
  const auto seed = seed_uuid("s");
  const auto s = settings();
  node_desc nd;
  nd.ifaces = {{"kernel:eth0", "02-42-c6-12-0a-0b", "198.18.10.11"}};
  auto sdp = make_sender_sdp(make_node(seed, nd, s).data, make_source(seed, d, s).data,
                             make_flow(seed, d, s).data, make_sender(seed, d, s).data, d,
                             value_of({tx_params("239.10.0.1")}));
  EXPECT_NE(std::string::npos, sdp.find("m=video 20000 RTP/AVP 112\r\n"));
  EXPECT_NE(std::string::npos, sdp.find("a=rtpmap:112 raw/90000"));
  v.port.payload_type = 96;
  EXPECT_EQ(96, desc_from_st20p_tx(&v, nullptr, ip_of, nullptr).payload_type);

  st30p_tx_ops a;
  memset(&a, 0, sizeof(a));
  a.name = "txa";
  a.port.num_port = 1;
  (void)snprintf(a.port.port[0], MTL_PORT_MAX_LEN, "kernel:eth0");
  memcpy(a.port.dip_addr[0], ip, 4);
  a.port.udp_port[0] = a.port.udp_src_port[0] = 20004;
  a.fmt = ST30_FMT_PCM24;
  a.channel = 2;
  a.sampling = ST30_SAMPLING_48K;
  a.ptime = ST30_PTIME_1MS;
  auto da = desc_from_st30p_tx(&a, nullptr, ip_of, nullptr);
  EXPECT_EQ(111, da.payload_type);
  sdp = make_sender_sdp(make_node(seed, nd, s).data, make_source(seed, da, s).data,
                        make_flow(seed, da, s).data, make_sender(seed, da, s).data, da,
                        value_of({tx_params("239.10.0.1", 20004)}));
  EXPECT_NE(std::string::npos, sdp.find("a=rtpmap:111 L24/48000/2"));
  /* receivers keep 0 = accept any */
  st20p_rx_ops r;
  memset(&r, 0, sizeof(r));
  r.name = "rx1";
  r.port.num_port = 1;
  (void)snprintf(r.port.port[0], MTL_PORT_MAX_LEN, "kernel:eth0");
  memcpy(r.port.ip_addr[0], ip, 4);
  r.port.udp_port[0] = 20000;
  r.width = 640;
  r.height = 360;
  r.fps = ST_FPS_P25;
  r.transport_fmt = ST20_FMT_YUV_422_10BIT;
  EXPECT_EQ(0, desc_from_st20p_rx(&r, nullptr, ip_of, nullptr).payload_type);
}

/* c25: IDs depend on seed + kind + name only */
/* the ST 2110-21 sender type and the packing mode of the session reach the SDP fields */
TEST(translate, pacing_and_packing) {
  st20p_tx_ops v;
  memset(&v, 0, sizeof(v));
  v.name = "tx1";
  v.port.num_port = 1;
  (void)snprintf(v.port.port[0], MTL_PORT_MAX_LEN, "kernel:eth0");
  uint8_t ip[4] = {239, 10, 0, 1};
  memcpy(v.port.dip_addr[0], ip, 4);
  v.port.udp_port[0] = v.port.udp_src_port[0] = 20000;
  v.width = 640;
  v.height = 360;
  v.fps = ST_FPS_P25;
  v.transport_fmt = ST20_FMT_YUV_422_10BIT;
  const std::pair<st21_pacing, const char*> tps[] = {{ST21_PACING_NARROW, "2110TPN"},
                                                     {ST21_PACING_WIDE, "2110TPW"},
                                                     {ST21_PACING_LINEAR, "2110TPNL"}};
  for (const auto& [p, tp] : tps) {
    v.transport_pacing = p;
    EXPECT_EQ(tp, desc_from_st20p_tx(&v, nullptr, ip_of, nullptr).video.tp);
  }
  const std::pair<st20_packing, const char*> pms[] = {{ST20_PACKING_BPM, "2110BPM"},
                                                      {ST20_PACKING_GPM, "2110GPM"},
                                                      {ST20_PACKING_GPM_SL, "2110GPM"}};
  for (const auto& [p, pm] : pms) {
    v.transport_packing = p;
    EXPECT_EQ(pm, desc_from_st20p_tx(&v, nullptr, ip_of, nullptr).video.packing);
  }
}

TEST(ids, independent_of_creation_order_and_other_names) {
  const auto seed = seed_uuid("facility/host/app");
  auto a = video_tx(), b = video_tx();
  b.name = "tx2";
  const auto a1 = make_res_ids(seed, a), b1 = make_res_ids(seed, b);
  const auto b2 = make_res_ids(seed, b), a2 = make_res_ids(seed, a);
  EXPECT_EQ(a1.sender, a2.sender);
  EXPECT_EQ(b1.flow, b2.flow);
  EXPECT_NE(a1.sender, b1.sender);
  b.name = "tx2-renamed";
  EXPECT_NE(b1.sender, make_res_ids(seed, b).sender);
  EXPECT_EQ(a1.source, make_res_ids(seed, a).source);
}

TEST(translate, rx_ssrc_pt) {
  st20p_rx_ops ops;
  memset(&ops, 0, sizeof(ops));
  ops.name = "rx1";
  ops.port.num_port = 1;
  (void)snprintf(ops.port.port[0], MTL_PORT_MAX_LEN, "kernel:eth0");
  uint8_t ip[4] = {239, 10, 0, 1};
  memcpy(ops.port.ip_addr[0], ip, 4);
  ops.port.udp_port[0] = 20000;
  ops.port.payload_type = 0;
  ops.port.ssrc = 77;
  ops.width = 640;
  ops.height = 360;
  ops.fps = ST_FPS_P25;
  ops.transport_fmt = ST20_FMT_YUV_422_10BIT;
  auto d = desc_from_st20p_rx(&ops, "custom", ip_of, nullptr);
  EXPECT_EQ("custom", d.name);
  EXPECT_EQ(0, d.payload_type);
  EXPECT_EQ(77u, d.ssrc);
}

TEST(cpuset, parse) {
  EXPECT_EQ((std::vector<int>{2, 3, 4, 9}), parse_cpuset("2-4,9"));
  EXPECT_THROW(parse_cpuset("4-2"), model_error);
  EXPECT_THROW(parse_cpuset("x"), model_error);
  EXPECT_THROW(parse_cpuset("2x"), model_error);
  EXPECT_THROW(parse_cpuset(","), model_error);
}

TEST(sdp, audio_channel_order_matches_source_and_ptime_format) {
  const auto seed = seed_uuid("s");
  const auto s = settings();
  node_desc nd;
  nd.ifaces = {{"kernel:eth0", "02-42-c6-12-0a-0b", "198.18.10.11"}};
  res_desc d = video_tx();
  d.k = kind::st30p_tx;
  d.payload_type = 97;
  d.audio.encoding = "L24";
  d.audio.bit_depth = 24;
  d.audio.channels = 2;
  d.audio.sample_rate = 48000;
  d.audio.ptime_ms = 1;
  d.audio.channel_order = "SMPTE2110.(ST)";
  const auto src = make_source(seed, d, s);
  const auto& ch = src.data.at(U("channels"));
  ASSERT_EQ(2u, ch.size());
  EXPECT_EQ(U("L"), ch.at(0).at(U("symbol")).as_string());
  EXPECT_EQ(U("R"), ch.at(1).at(U("symbol")).as_string());
  const auto sdp = make_sender_sdp(
      make_node(seed, nd, s).data, src.data, make_flow(seed, d, s).data,
      make_sender(seed, d, s).data, d, value_of({tx_params("239.10.0.3")}));
  EXPECT_NE(std::string::npos, sdp.find("channel-order=SMPTE2110.(ST)"));
  EXPECT_NE(std::string::npos, sdp.find("a=ptime:1\r\n"));
  d.audio.channel_order = "SMPTE2110.(51)"; /* 6 symbols for 2 channels */
  EXPECT_THROW(make_source(seed, d, s), model_error);
}
