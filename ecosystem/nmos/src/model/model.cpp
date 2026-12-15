/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */
#include "model.h"

#include <arpa/inet.h>

#include <cerrno>
#include <cstdio>
#include <regex>
#include <set>
#include <sstream>

#include "nmos/capabilities.h"
#include "nmos/channels.h"
#include "nmos/clock_name.h"
#include "nmos/colorspace.h"
#include "nmos/connection_api.h"
#include "nmos/connection_resources.h"
#include "nmos/format.h"
#include "nmos/interlace_mode.h"
#include "nmos/json_fields.h"
#include "nmos/media_type.h"
#include "nmos/node_interfaces.h"
#include "nmos/node_resource.h"
#include "nmos/node_resources.h"
#include "nmos/sdp_utils.h"
#include "nmos/transfer_characteristic.h"
#include "nmos/transport.h"
#include "nmos/version.h"
#include "sdp/json.h"
#include "sdp/sdp.h"

namespace mtl_nmos {

using web::json::value;
using web::json::value_of;

/* fixed namespace for all MTL NMOS repeatable ids (random v4, never change it) */
static const nmos::id k_mtl_namespace = U("8a5f6b1c-2d47-4e3a-9c1b-5e6f7a8b9c0d");

const char* kind_name(kind k) {
  switch (k) {
    case kind::st20p_tx:
      return "st20p_tx";
    case kind::st20p_rx:
      return "st20p_rx";
    case kind::st30p_tx:
      return "st30p_tx";
    case kind::st30p_rx:
      return "st30p_rx";
  }
  return "?";
}

bool is_ipv4(const std::string& s) {
  struct in_addr a;
  return 1 == inet_pton(AF_INET, s.c_str(), &a);
}

bool is_multicast_v4(const std::string& s) {
  struct in_addr a;
  if (1 != inet_pton(AF_INET, s.c_str(), &a)) return false;
  return (ntohl(a.s_addr) >> 28) == 0xe;
}

/* 0 = usable unicast, else why not */
static const char* bad_unicast(const std::string& s) {
  struct in_addr a;
  if (1 != inet_pton(AF_INET, s.c_str(), &a)) return "is not IPv4 (MTL is IPv4 only)";
  const uint32_t h = ntohl(a.s_addr);
  if ((h >> 24) == 0) return "is in 0.0.0.0/8 (\"this network\"), rejected by MTL";
  if ((h >> 24) == 127) return "is a loopback address";
  if (h == 0xffffffffu) return "is the limited broadcast address";
  if ((h >> 28) == 0xf) return "is in the reserved range 240.0.0.0/4";
  return nullptr;
}

static const char* bad_multicast(const std::string& s) {
  struct in_addr a;
  if (1 != inet_pton(AF_INET, s.c_str(), &a)) return "is not IPv4 (MTL is IPv4 only)";
  const uint32_t h = ntohl(a.s_addr);
  if ((h >> 28) != 0xe) return "is not an IPv4 multicast address";
  if ((h >> 8) == 0xe00000)
    return "is link-local multicast (224.0.0.0/24), not usable for media";
  return nullptr;
}

/* ---------------------------------------------------------------- node config */

host_check check_host_address(const std::string& host, const std::vector<iface>& ifaces) {
  host_check r;
  if (host.empty()) {
    r.err = EINVAL;
    r.msg =
        "host_address is required: the management IP the NMOS APIs listen on; there "
        "is no default";
    return r;
  }
  if (const char* why = bad_unicast(host)) {
    r.err = EINVAL;
    r.msg = "host_address '" + host + "' " + why;
    return r;
  }
  for (auto& i : ifaces) {
    if (i.ip != host) continue;
    if (!i.kernel_netdev) {
      r.err = EINVAL;
      r.msg =
          "host_address " + host + " is the IP of MTL port " + i.name +
          ", which DPDK owns: no socket can listen there; use the management interface";
      return r;
    }
    r.warn = true;
    r.msg = "host_address " + host + " is the IP of kernel-backed MTL port " + i.name +
            ": the unauthenticated NMOS Node and Connection APIs are reachable from the "
            "media network; use a separate management interface in production";
  }
  return r;
}

std::string check_arp_timeout(unsigned arp_timeout_s) {
  if (arp_timeout_s >= 1 && arp_timeout_s <= 3) return {};
  return "mtl_init_params.arp_timeout_s is " +
         (arp_timeout_s ? std::to_string(arp_timeout_s) + " s"
                        : std::string("0 (60 s in MTL)")) +
         ", it must be 1 to 3: a unicast activation waits that long per port for ARP "
         "while "
         "the NMOS APIs are blocked, and a wait near the registry expiry makes the node "
         "drop "
         "out of the registry";
}

std::string check_registry_url(const std::string& url) {
  if (url.empty())
    return "registry_url is required, e.g. \"http://10.0.0.2:8010\" (DNS-SD discovery is "
           "not supported)";
  try {
    const web::uri u(utility::s2us(url));
    if (u.scheme() != U("http"))
      return "registry_url '" + url + "' must start with http://";
    if (u.host().empty()) return "registry_url '" + url + "' has no host";
    if (!u.user_info().empty())
      return "registry_url '" + url + "' must not carry credentials";
  } catch (const std::exception& e) {
    return "registry_url '" + url + "' is not a URL: " + e.what();
  }
  return {};
}

std::vector<int> parse_cpuset(const std::string& s) {
  std::set<int> out;
  std::stringstream ss(s);
  std::string item;
  while (std::getline(ss, item, ',')) {
    if (item.empty()) continue;
    const auto dash = item.find('-');
    int a, b;
    try {
      size_t used = 0;
      const auto first = item.substr(0, dash);
      a = std::stoi(first, &used);
      if (used != first.size()) throw std::invalid_argument(first);
      b = a;
      if (dash != std::string::npos) {
        const auto last = item.substr(dash + 1);
        b = std::stoi(last, &used);
        if (used != last.size()) throw std::invalid_argument(last);
      }
    } catch (const std::exception&) {
      throw model_error("bad cpu list '" + s + "'");
    }
    if (a < 0 || b < a || b >= 1024) throw model_error("bad cpu list '" + s + "'");
    for (int c = a; c <= b; c++) out.insert(c);
  }
  if (out.empty()) throw model_error("bad cpu list '" + s + "'");
  return {out.begin(), out.end()};
}

std::string format_mac(const uint8_t mac[6]) {
  char buf[18];
  (void)snprintf(buf, sizeof(buf), "%02x-%02x-%02x-%02x-%02x-%02x", mac[0], mac[1],
                 mac[2], mac[3], mac[4], mac[5]);
  return buf;
}

/* ---------------------------------------------------------------- ids */

nmos::id seed_uuid(const std::string& seed) {
  return nmos::make_repeatable_id(k_mtl_namespace, U("/x-mtl/seed/") + seed);
}
nmos::id node_id(const nmos::id& seed) {
  return nmos::make_repeatable_id(seed, U("/x-mtl/node"));
}
nmos::id device_id(const nmos::id& seed) {
  return nmos::make_repeatable_id(seed, U("/x-mtl/device/0"));
}
res_ids make_res_ids(const nmos::id& seed, const res_desc& d) {
  /* the session type is part of the name: a format class change (video->audio) or a
   * direction change gives new ids, as IS-04 identifier mapping recommends */
  const auto base = std::string("/x-mtl/") + kind_name(d.k) + "/" + d.name;
  res_ids ids;
  ids.source = nmos::make_repeatable_id(seed, base + "/source");
  ids.flow = nmos::make_repeatable_id(seed, base + "/flow");
  ids.sender = nmos::make_repeatable_id(seed, base + "/sender");
  ids.receiver = nmos::make_repeatable_id(seed, base + "/receiver");
  return ids;
}

/* ---------------------------------------------------------------- IS-04 */

static void set_label(nmos::resource& r, const res_desc& d, const char* suffix) {
  r.data[nmos::fields::label] = value::string(d.label + suffix);
  r.data[nmos::fields::description] =
      value::string(d.description.empty() ? d.label + suffix : d.description);
}

static void set_group_hint(nmos::resource& r, const res_desc& d) {
  if (d.group.empty()) return;
  r.data[nmos::fields::tags][U("urn:x-nmos:tag:grouphint/v1.0")] =
      value_of({value::string(d.group + ":" + d.role)});
}

static std::vector<utility::string_t> leg_names(const res_desc& d) {
  std::vector<utility::string_t> names;
  for (auto& l : d.legs) names.push_back(l.port_name);
  return names;
}

nmos::resource make_node(const nmos::id& seed, const node_desc& n,
                         const nmos::settings& s) {
  std::map<utility::string_t, nmos::node_interface> ifs;
  /* one chassis for the node: the first port that has a MAC; null if none has */
  static const std::string no_mac = "00-00-00-00-00-00";
  std::string chassis;
  for (auto& i : n.ifaces)
    if (chassis.empty() && i.mac != no_mac) chassis = i.mac;
  for (auto& i : n.ifaces)
    ifs[i.name] = nmos::node_interface{chassis, i.mac, i.name, U(""), U("")};
  const auto clocks = value_of({nmos::make_internal_clock(nmos::clock_names::clk0)});
  return nmos::make_node(node_id(seed), clocks, nmos::make_node_interfaces(ifs), s);
}

nmos::resource make_device(const nmos::id& seed, const nmos::settings& s) {
  return nmos::make_device(device_id(seed), node_id(seed), {}, {}, s);
}

nmos::resource make_source(const nmos::id& seed, const res_desc& d,
                           const nmos::settings& s) {
  const auto ids = make_res_ids(seed, d);
  nmos::resource r;
  if (is_video(d.k)) {
    r = nmos::make_video_source(ids.source, device_id(seed), nmos::clock_names::clk0,
                                d.video.rate, s);
  } else {
    /* IS-04 channel symbols and the SDP channel-order must agree: take
     * the symbols from the session's channel-order if it has one, else Undefined 1..n */
    std::vector<nmos::channel_symbol> sym;
    if (!d.audio.channel_order.empty()) {
      try {
        sym = nmos::parse_fmtp_channel_order(d.audio.channel_order);
      } catch (const std::exception&) {
        sym.clear();
      }
      if (sym.size() != d.audio.channels)
        throw model_error("channel_order '" + d.audio.channel_order +
                          "' does not describe " + std::to_string(d.audio.channels) +
                          " channels");
    }
    std::vector<nmos::channel> ch;
    for (uint32_t i = 0; i < d.audio.channels; i++)
      ch.push_back({U("Channel ") + std::to_string(i + 1),
                    sym.empty() ? nmos::channel_symbols::Undefined(i + 1) : sym[i]});
    r = nmos::make_audio_source(ids.source, device_id(seed), nmos::clock_names::clk0, {},
                                ch, s);
  }
  set_label(r, d, "");
  return r;
}

nmos::resource make_flow(const nmos::id& seed, const res_desc& d,
                         const nmos::settings& s) {
  const auto ids = make_res_ids(seed, d);
  nmos::resource r;
  if (is_video(d.k)) {
    const auto& v = d.video;
    r = nmos::make_raw_video_flow(
        ids.flow, ids.source, device_id(seed), v.rate, v.width, v.height,
        v.interlaced ? nmos::interlace_modes::interlaced_tff
                     : nmos::interlace_modes::progressive,
        nmos::colorspace{v.colorspace}, nmos::transfer_characteristic{v.tcs},
        sdp::sampling{v.sampling}, v.depth, s);
  } else {
    const auto& a = d.audio;
    r = nmos::make_raw_audio_flow(
        ids.flow, ids.source, device_id(seed), nmos::rational(a.sample_rate, 1),
        nmos::media_types::audio_L(a.bit_depth), a.bit_depth, s);
  }
  set_label(r, d, "");
  return r;
}

nmos::resource make_sender(const nmos::id& seed, const res_desc& d,
                           const nmos::settings& s) {
  const auto ids = make_res_ids(seed, d);
  /* transport is the RTP base URN: IS-05 can move the destination between unicast and
   * multicast, and an IS-04 Sender's transport must not change for a fixed id */
  auto r = nmos::make_sender(
      ids.sender, ids.flow, nmos::transports::rtp, device_id(seed),
      nmos::make_connection_api_transportfile(ids.sender, s).to_string(), leg_names(d),
      s);
  if (is_video(d.k))
    r.data[nmos::fields::st2110_21_sender_type] = value::string(d.video.tp);
  r.data[nmos::fields::subscription][nmos::fields::active] =
      value::boolean(!d.start_disabled);
  set_label(r, d, "");
  set_group_hint(r, d);
  return r;
}

web::json::value make_receiver_caps(const res_desc& d) {
  value set;
  if (is_video(d.k)) {
    const auto& v = d.video;
    /* MTL interlaced sessions carry fields; PsF ("segmented") is not supported */
    const auto im =
        v.interlaced
            ? std::vector<utility::string_t>{nmos::interlace_modes::interlaced_tff.name,
                                             nmos::interlace_modes::interlaced_bff.name}
            : std::vector<utility::string_t>{nmos::interlace_modes::progressive.name};
    set = value_of({
        {nmos::caps::format::frame_width, nmos::make_caps_integer_constraint({v.width})},
        {nmos::caps::format::frame_height,
         nmos::make_caps_integer_constraint({v.height})},
        {nmos::caps::format::grain_rate, nmos::make_caps_rational_constraint({v.rate})},
        {nmos::caps::format::interlace_mode, nmos::make_caps_string_constraint(im)},
        {nmos::caps::format::color_sampling,
         nmos::make_caps_string_constraint({v.sampling})},
        {nmos::caps::format::component_depth,
         nmos::make_caps_integer_constraint({v.depth})},
    });
  } else {
    const auto& a = d.audio;
    set = value_of({
        {nmos::caps::format::channel_count,
         nmos::make_caps_integer_constraint({a.channels})},
        {nmos::caps::format::sample_rate,
         nmos::make_caps_rational_constraint({nmos::rational(a.sample_rate, 1)})},
        {nmos::caps::format::sample_depth,
         nmos::make_caps_integer_constraint({a.bit_depth})},
        {nmos::caps::transport::packet_time,
         nmos::make_caps_number_constraint({a.ptime_ms})},
    });
  }
  /* BCP-004-01 meta (optional) */
  set[nmos::caps::meta::label] = value::string(
      is_video(d.k)
          ? std::to_string(d.video.width) + "x" + std::to_string(d.video.height) +
                (d.video.interlaced ? "i " : "p ") + d.video.sampling + " " +
                std::to_string(d.video.depth) + "-bit"
          : d.audio.encoding + " " + std::to_string(d.audio.channels) + "ch " +
                std::to_string(d.audio.sample_rate) + " Hz");
  set[nmos::caps::meta::preference] = 0;
  set[nmos::caps::meta::enabled] = value::boolean(true);
  return value_of({set});
}

nmos::resource make_receiver(const nmos::id& seed, const res_desc& d,
                             const nmos::settings& s) {
  const auto ids = make_res_ids(seed, d);
  const bool video = is_video(d.k);
  auto r = nmos::make_receiver(ids.receiver, device_id(seed), nmos::transports::rtp,
                               leg_names(d),
                               video ? nmos::formats::video : nmos::formats::audio,
                               {video ? nmos::media_types::video_raw
                                      : nmos::media_types::audio_L(d.audio.bit_depth)},
                               s);
  r.data[nmos::fields::caps][nmos::fields::constraint_sets] = make_receiver_caps(d);
  r.data[nmos::fields::version] = r.data[nmos::fields::caps][nmos::fields::version] =
      value::string(nmos::make_version());
  /* receiving from a non-NMOS (configured) stream: active but sender_id null */
  r.data[nmos::fields::subscription][nmos::fields::active] =
      value::boolean(!d.start_disabled);
  set_label(r, d, "");
  set_group_hint(r, d);
  return r;
}

/* ---------------------------------------------------------------- IS-05 */

static value enum_of(const value& v) {
  return value_of({{nmos::fields::constraint_enum, value_of({v})}});
}

web::json::value make_constraints(const res_desc& d) {
  value legs = value::array();
  for (auto& l : d.legs) {
    value c;
    if (is_tx(d.k)) {
      c[nmos::fields::source_ip] = enum_of(value::string(l.iface_ip));
      c[nmos::fields::destination_ip] = value::object();
      /* MTL cannot change the UDP source port after create */
      c[nmos::fields::source_port] = enum_of(value::number(l.src_port));
      c[nmos::fields::destination_port] = value::object();
    } else {
      c[nmos::fields::source_ip] = value::object();
      c[nmos::fields::interface_ip] = enum_of(value::string(l.iface_ip));
      c[nmos::fields::destination_port] = value::object();
      c[nmos::fields::multicast_ip] = value::object();
    }
    /* a disabled port is muted (sender) or detached (receiver) */
    c[nmos::fields::rtp_enabled] = value::object();
    web::json::push_back(legs, c);
  }
  return legs;
}

static value initial_tx_params(const res_desc& d) {
  value legs = value::array();
  for (auto& l : d.legs) {
    web::json::push_back(
        legs, value_of({{nmos::fields::source_ip, value::string(l.iface_ip)},
                        {nmos::fields::destination_ip, value::string(l.dst_ip)},
                        {nmos::fields::source_port, l.src_port},
                        {nmos::fields::destination_port, l.dst_port},
                        {nmos::fields::rtp_enabled, true}}));
  }
  return legs;
}

static value initial_rx_params(const res_desc& d) {
  value legs = value::array();
  for (auto& l : d.legs) {
    const bool mc = is_multicast_v4(l.rx_ip);
    value src = mc ? (l.ssm_ip.empty() ? value::null() : value::string(l.ssm_ip))
                   : (l.rx_ip.empty() ? value::null() : value::string(l.rx_ip));
    web::json::push_back(
        legs, value_of({{nmos::fields::source_ip, src},
                        {nmos::fields::multicast_ip,
                         mc ? value::string(l.rx_ip) : value::null()},
                        {nmos::fields::interface_ip, value::string(l.iface_ip)},
                        {nmos::fields::destination_port, l.rx_port},
                        {nmos::fields::rtp_enabled, true}}));
  }
  return legs;
}

nmos::resource make_connection_sender(const nmos::id& seed, const res_desc& d) {
  const auto ids = make_res_ids(seed, d);
  auto r = nmos::make_connection_rtp_sender(ids.sender, d.legs.size() > 1);
  r.data[nmos::fields::endpoint_constraints] = make_constraints(d);
  /* /active and /staged describe the session as the application created it, so a bare
   * activation of /staged does not silently change anything */
  for (auto ep : {nmos::fields::endpoint_staged, nmos::fields::endpoint_active}) {
    auto& e = r.data[ep];
    e[nmos::fields::master_enable] = value::boolean(!d.start_disabled);
    e[nmos::fields::transport_params] = initial_tx_params(d);
  }
  return r;
}

nmos::resource make_connection_receiver(const nmos::id& seed, const res_desc& d) {
  const auto ids = make_res_ids(seed, d);
  auto r = nmos::make_connection_rtp_receiver(ids.receiver, d.legs.size() > 1);
  r.data[nmos::fields::endpoint_constraints] = make_constraints(d);
  for (auto ep : {nmos::fields::endpoint_staged, nmos::fields::endpoint_active}) {
    auto& e = r.data[ep];
    e[nmos::fields::master_enable] = value::boolean(!d.start_disabled);
    e[nmos::fields::transport_params] = initial_rx_params(d);
  }
  return r;
}

/* ---------------------------------------------------------------- activation */

static bool is_auto(const value& v) {
  return v.is_string() && v.as_string() == U("auto");
}

static void resolve(value& params, const utility::string_t& key, const value& v) {
  if (params.has_field(key) && is_auto(params.at(key))) params[key] = v;
}

void resolve_auto(const res_desc& d, web::json::value& tp) {
  if (!tp.is_array() || tp.size() != d.legs.size())
    throw model_error("transport_params must have " + std::to_string(d.legs.size()) +
                      " leg(s)");
  for (size_t i = 0; i < d.legs.size(); i++) {
    auto& p = tp[i];
    const auto& l = d.legs[i];
    if (is_tx(d.k)) {
      resolve(p, nmos::fields::source_ip, value::string(l.iface_ip));
      /* "the sender chooses": keep the destination the application configured */
      resolve(p, nmos::fields::destination_ip, value::string(l.dst_ip));
      resolve(p, nmos::fields::source_port, value::number(l.src_port));
      resolve(p, nmos::fields::destination_port, value::number(l.dst_port));
    } else {
      resolve(p, nmos::fields::interface_ip, value::string(l.iface_ip));
      resolve(p, nmos::fields::destination_port, value::number(l.rx_port));
    }
  }
  /* anything else (FEC/RTCP are not advertised) gets the spec defaults */
  nmos::resolve_rtp_auto(is_tx(d.k) ? nmos::types::sender : nmos::types::receiver, tp);
}

static std::string str_or_empty(const value& p, const utility::string_t& key) {
  if (!p.has_field(key) || p.at(key).is_null()) return {};
  if (!p.at(key).is_string()) throw model_error(key + " must be a string");
  return p.at(key).as_string();
}

/* a JSON integer in 1-65535, else 0. as_integer() keeps only the low 32 bits, so
 * 2^32 + 1 would read as port 1 */
static int port_value(const value& v) {
  if (!v.is_integer() || !v.as_number().is_int64()) return 0;
  const int64_t x = v.as_number().to_int64();
  return x >= 1 && x <= 65535 ? (int)x : 0;
}

static uint16_t port_of(const value& p, const utility::string_t& key, int leg) {
  if (!p.has_field(key) || !p.at(key).is_integer())
    throw model_error("leg " + std::to_string(leg) + ": " + key + " unresolved");
  const int v = port_value(p.at(key));
  if (!v) throw model_error("leg " + std::to_string(leg) + ": bad " + key);
  return (uint16_t)v;
}

static bool leg_rtp_on(const value& p) {
  return !(p.has_field(nmos::fields::rtp_enabled) &&
           p.at(nmos::fields::rtp_enabled).is_boolean() &&
           !p.at(nmos::fields::rtp_enabled).as_bool());
}

tx_plan plan_tx(const res_desc& d, bool me, const web::json::value& tp) {
  if (!tp.is_array() || tp.size() != d.legs.size())
    throw model_error("wrong number of legs");
  tx_plan plan;
  plan.enable = me;
  plan.legs = (int)d.legs.size();
  for (int i = 0; i < plan.legs; i++) {
    const auto& p = tp.at(i);
    const auto& l = d.legs[i];
    const auto sip = str_or_empty(p, nmos::fields::source_ip);
    if (sip != l.iface_ip)
      throw model_error("leg " + std::to_string(i) + ": source_ip must be " + l.iface_ip);
    const auto dip = str_or_empty(p, nmos::fields::destination_ip);
    if (!is_ipv4(dip))
      throw model_error("leg " + std::to_string(i) + ": destination_ip '" + dip +
                        "' is not IPv4 (MTL is IPv4 only)");
    if (dip == "0.0.0.0")
      throw model_error("leg " + std::to_string(i) + ": 0.0.0.0 rejected by MTL");
    plan.dst_ip[i] = dip;
    plan.dst_port[i] = port_of(p, nmos::fields::destination_port, i);
    if (port_of(p, nmos::fields::source_port, i) != l.src_port)
      throw model_error("leg " + std::to_string(i) + ": source_port is fixed at create");
    plan.leg_on[i] = me && leg_rtp_on(p);
  }
  return plan;
}

rx_plan plan_rx(const res_desc& d, bool me, const web::json::value& tp) {
  if (!tp.is_array() || tp.size() != d.legs.size())
    throw model_error("wrong number of legs");
  rx_plan plan;
  plan.enable = me;
  plan.legs = (int)d.legs.size();
  for (int i = 0; i < plan.legs; i++) {
    const auto& p = tp.at(i);
    const auto& l = d.legs[i];
    const auto ifip = str_or_empty(p, nmos::fields::interface_ip);
    if (ifip != l.iface_ip)
      throw model_error("leg " + std::to_string(i) + ": interface_ip must be " +
                        l.iface_ip);
    auto mc = str_or_empty(p, nmos::fields::multicast_ip);
    auto src = str_or_empty(p, nmos::fields::source_ip);
    plan.port[i] = port_of(p, nmos::fields::destination_port, i);
    const bool rtp_on = leg_rtp_on(p);
    if (mc.empty() && is_multicast_v4(src))
      std::swap(mc, src); /* lenient: group in source_ip */
    if (!mc.empty()) {
      if (!is_multicast_v4(mc))
        throw model_error("leg " + std::to_string(i) + ": multicast_ip '" + mc +
                          "' is not IPv4 multicast");
      if (!src.empty() && (!is_ipv4(src) || is_multicast_v4(src)))
        throw model_error("leg " + std::to_string(i) + ": source_ip '" + src +
                          "' is not an IPv4 unicast source");
      plan.ip[i] = mc;
      plan.ssm[i] = src;
    } else if (!src.empty()) {
      if (!is_ipv4(src))
        throw model_error("leg " + std::to_string(i) + ": source_ip '" + src +
                          "' is not IPv4 (MTL is IPv4 only)");
      plan.ip[i] = src; /* MTL unicast: ip_addr is the sender */
    }
    /* no address = unconfigured (a controller may activate master_enable true with
     * nulls): the port stays detached and the activation succeeds */
    plan.leg_on[i] = me && rtp_on && !plan.ip[i].empty();
  }
  if (plan.legs > 1 && plan.leg_on[0] && plan.leg_on[1] && !is_multicast_v4(plan.ip[0]) &&
      plan.ip[0] == plan.ip[1])
    throw model_error("MTL rejects the same unicast source on both ST 2022-7 legs");
  return plan;
}

void validate_receiver_sdp(const res_desc& d, const web::json::value& receiver,
                           const std::string& sdp_text) {
  nmos::sdp_parameters sdp_params;
  try {
    const auto sd = sdp::parse_session_description(sdp_text);
    sdp_params = nmos::get_session_description_sdp_parameters(sd);
  } catch (const std::exception& e) {
    return; /* unparseable: nmos-cpp's parser already answered 500 */
  }
  try {
    /* BCP-004-01: media type + constraint sets (format is fixed per session) */
    nmos::validate_sdp_parameters(receiver, sdp_params);
  } catch (const std::exception& e) {
    throw model_error(std::string("SDP not supported by this receiver: ") + e.what());
  }
  if (d.payload_type && sdp_params.rtpmap.payload_type != d.payload_type)
    throw model_error(
        "SDP payload type " + std::to_string(sdp_params.rtpmap.payload_type) +
        " differs from the session's fixed " + std::to_string(d.payload_type));
  if (d.ssrc) {
    static const std::regex ssrc_re("\na=ssrc:(\\d+)");
    std::smatch m;
    if (std::regex_search(sdp_text, m, ssrc_re) &&
        (m[1].length() > 10 || std::stoul(m[1].str()) != d.ssrc))
      throw model_error("SDP ssrc " + m[1].str() + " differs from the session's fixed " +
                        std::to_string(d.ssrc));
  }
}

void validate_staged(const res_desc& d, const web::json::value& staged,
                     const web::json::value* receiver,
                     const std::vector<std::string>& own_ips) {
  const auto& tp = nmos::fields::transport_params(staged);
  /* returns the address, "" for null/auto/absent */
  const auto addr = [](const value& p, const utility::string_t& key) -> std::string {
    if (!p.has_field(key)) return {};
    const auto& v = p.at(key);
    if (v.is_null() || is_auto(v) || !v.is_string()) return {};
    return v.as_string();
  };
  const auto leg_err = [](size_t i, const utility::string_t& key, const std::string& v,
                          const char* why) {
    return model_error("leg " + std::to_string(i) + ": " + key + " '" + v + "' " + why);
  };
  const bool me = staged.has_field(nmos::fields::master_enable) &&
                  staged.at(nmos::fields::master_enable).is_boolean() &&
                  staged.at(nmos::fields::master_enable).as_bool();
  bool has_sdp = false;
  if (!is_tx(d.k) && staged.has_field(nmos::fields::transport_file)) {
    const auto& tf = nmos::fields::transport_file(staged);
    has_sdp = tf.has_field(nmos::fields::data) && tf.at(nmos::fields::data).is_string();
  }
  if (tp.is_array()) {
    for (size_t i = 0; i < tp.size(); i++) {
      const auto& p = tp.at(i);
      if (is_tx(d.k)) {
        const auto dst = addr(p, nmos::fields::destination_ip);
        if (dst.empty()) continue;
        if (!is_ipv4(dst))
          throw leg_err(i, nmos::fields::destination_ip, dst,
                        "is not IPv4 (MTL is IPv4 only)");
        if (is_multicast_v4(dst)) {
          if (const char* why = bad_multicast(dst))
            throw leg_err(i, nmos::fields::destination_ip, dst, why);
        } else {
          if (const char* why = bad_unicast(dst))
            throw leg_err(i, nmos::fields::destination_ip, dst, why);
          for (auto& own : own_ips)
            if (own == dst)
              throw leg_err(i, nmos::fields::destination_ip, dst,
                            "is this node's own MTL port address");
        }
      } else {
        const auto mc = addr(p, nmos::fields::multicast_ip);
        const auto src = addr(p, nmos::fields::source_ip);
        if (!mc.empty())
          if (const char* why = bad_multicast(mc))
            throw leg_err(i, nmos::fields::multicast_ip, mc, why);
        if (!mc.empty() && !src.empty() && is_multicast_v4(src))
          throw leg_err(i, nmos::fields::source_ip, src,
                        "is a multicast address; with multicast_ip set, source_ip is the "
                        "unicast SSM source");
        if (!src.empty() &&
            !(mc.empty() && is_multicast_v4(src))) /* lenient: group in source_ip */
          if (const char* why = bad_unicast(src))
            throw leg_err(i, nmos::fields::source_ip, src, why);
        /* a port taken from a transport file is not covered by the PATCH schema */
        if (p.has_field(nmos::fields::destination_port) &&
            p.at(nmos::fields::destination_port).is_integer() &&
            !port_value(p.at(nmos::fields::destination_port)))
          throw model_error(
              "leg " + std::to_string(i) + ": destination_port " +
              utility::us2s(p.at(nmos::fields::destination_port).serialize()) +
              " is outside 1-65535");
        if (!src.empty() && mc.empty() && is_multicast_v4(src))
          if (const char* why = bad_multicast(src))
            throw leg_err(i, nmos::fields::source_ip, src, why);
        /* MTL unicast RX needs the sender's address (st20_api.h st_rx_port.ip_addr,
         * rte_rx_flow_create in mt_flow.c): a leg that was given a transport file or a
         * port but no address cannot receive anything. A leg with nothing configured
         * stays detached.
         */
        if (me && leg_rtp_on(p) && mc.empty() && src.empty()) {
          const bool port_set = p.has_field(nmos::fields::destination_port) &&
                                p.at(nmos::fields::destination_port).is_integer();
          if (has_sdp)
            throw model_error(
                "leg " + std::to_string(i) +
                ": the transport file describes a unicast stream without "
                "a=source-filter; MTL needs the sender's address (set source_ip)");
          if (port_set)
            throw model_error(
                "leg " + std::to_string(i) +
                ": destination_port is set but neither multicast_ip nor source_ip; "
                "MTL needs the group or the unicast sender's address "
                "(or set rtp_enabled/master_enable false)");
        }
      }
    }
  }
  if (has_sdp && receiver)
    validate_receiver_sdp(
        d, *receiver,
        utility::us2s(
            nmos::fields::transport_file(staged).at(nmos::fields::data).as_string()));
}

std::vector<rx_use> rx_uses(const res_desc& d, const rx_plan& p) {
  std::vector<rx_use> out;
  for (int i = 0; i < p.legs && i < (int)d.legs.size(); i++) {
    if (!p.leg_on[i]) continue;
    out.push_back(
        {d.name, d.legs[i].port_name, d.legs[i].kernel_socket, p.ip[i], p.port[i]});
  }
  return out;
}

void check_rx_conflict(const res_desc& d, const rx_plan& p,
                       const std::vector<rx_use>& others) {
  const auto mine = rx_uses(d, p);
  for (size_t i = 0; i < mine.size(); i++) {
    const auto& m = mine[i];
    const bool m_mc = is_multicast_v4(m.ip);
    for (auto& o : others) {
      if (o.owner == d.name || o.port_name != m.port_name || o.port != m.port) continue;
      const bool same_ip = o.ip == m.ip;
      const bool ucast_port_clash = m.kernel_socket && !m_mc && !is_multicast_v4(o.ip);
      if (!same_ip && !ucast_port_clash) continue;
      throw model_error(
          std::string(m_mc ? "multicast group " : "unicast source ") + m.ip + ":" +
          std::to_string(m.port) + " on " + m.port_name +
          (same_ip ? " is already received by '"
                   : " clashes on the UDP port (kernel socket backend) with '") +
          o.owner + "' (" + o.ip + ":" + std::to_string(o.port) +
          "); MTL cannot deliver one stream to two sessions of a node: "
          "disable or move that receiver first");
    }
  }
}

void check_rx_conflict_staged(const res_desc& d, const web::json::value& staged,
                              const std::vector<rx_use>& others) {
  if (is_tx(d.k) || others.empty()) return;
  if (!staged.has_field(nmos::fields::master_enable) ||
      !staged.at(nmos::fields::master_enable).is_boolean() ||
      !staged.at(nmos::fields::master_enable).as_bool())
    return;
  if (!staged.has_field(nmos::fields::activation)) return;
  const auto& act = staged.at(nmos::fields::activation);
  if (!act.has_field(nmos::fields::mode) || act.at(nmos::fields::mode).is_null()) return;
  auto tp =
      nmos::fields::transport_params(staged); /* copy: resolve must not touch /staged */
  resolve_auto(d, tp);
  check_rx_conflict(d, plan_rx(d, true, tp), others);
}

/* ---------------------------------------------------------------- SDP */

std::string make_sender_sdp(const value& node, const value& source, const value& flow,
                            const value& sender, const res_desc& d, const value& tp) {
  const std::vector<utility::string_t> mids =
      d.legs.size() > 1 ? std::vector<utility::string_t>{U("PRIMARY"), U("SECONDARY")}
                        : std::vector<utility::string_t>{};
  const auto ts_refclk = nmos::details::make_ts_refclk(node, source, sender, {});
  nmos::sdp_parameters params;
  if (is_video(d.k)) {
    auto vp = nmos::make_video_raw_parameters(node, source, flow, sender,
                                              sdp::type_parameter{d.video.tp});
    vp.pm = sdp::packing_mode{d.video.packing}; /* IS-04 has no PM: from the session */
    params = nmos::make_sdp_parameters(nmos::fields::label(sender), vp, d.payload_type,
                                       mids, ts_refclk);
  } else {
    /* channel-order derived by nmos-cpp from the Source channels (see make_source) */
    auto ap = nmos::make_audio_L_parameters(node, source, flow, sender, d.audio.ptime_ms);
    params = nmos::make_sdp_parameters(nmos::fields::label(sender), ap, d.payload_type,
                                       mids, ts_refclk);
  }
  const auto sd = nmos::make_session_description(params, tp);
  auto text = sdp::make_session_description(sd);
  /* ptime and maxptime as integers ("a=ptime:1"), the form of RFC 8866 6.4, which
   * SDPoker checks */
  static const std::regex ptime_re("(a=(max)?ptime:[0-9]+)\\.0+\r\n");
  return std::regex_replace(text, ptime_re, "$1\r\n");
}

}  // namespace mtl_nmos
