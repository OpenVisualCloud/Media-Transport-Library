/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * model/: pure builders. MTL session description -> IS-04 resources, BCP-004-01 caps,
 * IS-05 constraints, auto resolution and the activation plan. No network, no threads,
 * no MTL library calls (MTL headers are used for enums/structs only in translate.cpp).
 */
#ifndef MTL_NMOS_MODEL_H
#define MTL_NMOS_MODEL_H

#include <array>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

#include "cpprest/json.h"
#include "nmos/id.h"
#include "nmos/rational.h"
#include "nmos/resource.h"
#include "nmos/settings.h"

struct st20p_tx_ops;
struct st20p_rx_ops;
struct st30p_tx_ops;
struct st30p_rx_ops;
struct st_tx_dest_info;
struct st_rx_source_info;

namespace mtl_nmos {

enum class kind { st20p_tx, st20p_rx, st30p_tx, st30p_rx };
inline bool is_tx(kind k) {
  return k == kind::st20p_tx || k == kind::st30p_tx;
}
inline bool is_video(kind k) {
  return k == kind::st20p_tx || k == kind::st20p_rx;
}
const char* kind_name(kind k);

struct video_format {
  uint32_t width = 0;
  uint32_t height = 0;
  nmos::rational rate;
  bool interlaced = false;
  std::string sampling; /* SDP sampling, e.g. "YCbCr-4:2:2" */
  uint32_t depth = 0;
  std::string colorspace = "BT709";
  std::string tcs = "SDR";
  std::string packing = "2110GPM"; /* SDP PM */
  std::string tp = "2110TPN";      /* ST 2110-21 sender type */
};

struct audio_format {
  std::string encoding; /* "L16", "L24", "AM824" */
  uint32_t bit_depth = 0;
  uint32_t channels = 0;
  uint32_t sample_rate = 0;
  double ptime_ms = 1.0;
  std::string channel_order;
};

struct leg {
  std::string port_name; /* MTL port name == IS-04 interface name */
  std::string iface_ip;  /* MTL port IPv4 */
  bool kernel_socket =
      false; /* MTL_PMD_KERNEL_SOCKET: unicast RX binds (port IP, UDP port) */
  /* TX */
  std::string dst_ip;
  uint16_t dst_port = 0;
  uint16_t src_port = 0; /* what MTL puts on the wire: udp_src_port ?: dst port */
  /* RX */
  std::string rx_ip;  /* multicast group or unicast sender (MTL ip_addr) */
  std::string ssm_ip; /* source filter, "" = none */
  uint16_t rx_port = 0;
};

struct res_desc {
  kind k = kind::st20p_tx;
  std::string name;
  std::string label;
  std::string description;
  std::string group;        /* BCP-002-01 group */
  std::string role;         /* BCP-002-01 role */
  uint8_t payload_type = 0; /* RX: 0 = any. TX: never 0 (MTL's default is filled in) */
  uint32_t ssrc = 0;        /* RX: 0 = any */
  std::vector<leg> legs;
  video_format video;
  audio_format audio;
  bool start_disabled = false;
};

struct iface {
  std::string name;
  /* aa-bb-cc-dd-ee-ff as mtl_port_mac_addr() gives it; all zero for an interface without
   * one (loopback): published as it is, and never used as the chassis id */
  std::string mac;
  std::string ip;
  /* the port's IP also lives on a kernel netdev (kernel socket, AF_XDP, AF_PACKET
   * backends); false for a DPDK-owned (PCI PMD) port, whose IP no socket can bind */
  bool kernel_netdev = false;
  bool kernel_socket = false; /* MTL_PMD_KERNEL_SOCKET */
};

struct node_desc {
  std::string label;
  std::string seed;
  std::vector<iface> ifaces;
};

/* errors */
struct model_error : std::runtime_error {
  using std::runtime_error::runtime_error;
};

/* ops -> desc (port names/IPs resolved by the caller through port_ip()) */
using port_ip_fn = std::string (*)(void* ctx, const char* port_name);
res_desc desc_from_st20p_tx(const st20p_tx_ops* ops, const char* name, port_ip_fn ip,
                            void* ctx);
res_desc desc_from_st20p_rx(const st20p_rx_ops* ops, const char* name, port_ip_fn ip,
                            void* ctx);
res_desc desc_from_st30p_tx(const st30p_tx_ops* ops, const char* name, port_ip_fn ip,
                            void* ctx);
res_desc desc_from_st30p_rx(const st30p_rx_ops* ops, const char* name, port_ip_fn ip,
                            void* ctx);

/* node configuration policy (pure, unit tested) */
struct host_check {
  int err = 0;       /* 0 or a positive errno */
  bool warn = false; /* accepted, but msg must be logged as a warning */
  std::string msg;
};
/* host_address is required and must be an IPv4 literal. Equal to the IP of a DPDK-owned
 * MTL port: EINVAL (nothing can listen there). Equal to the IP of a kernel-backed MTL
 * port: accepted with a warning (the unauthenticated NMOS APIs sit on the media network)
 */
host_check check_host_address(const std::string& host, const std::vector<iface>& ifaces);
/* MTL's ARP wait for a unicast destination runs inside the activation, with the model
 * lock held: "" for 1 to 3 s, else why the node cannot be created */
std::string check_arp_timeout(unsigned arp_timeout_s);
/* the static Registration API URL: http, a host, no credentials; "" = fine, else why not
 */
std::string check_registry_url(const std::string& url);
/* "4-5,9" -> {4, 5, 9}; throws model_error on bad syntax */
std::vector<int> parse_cpuset(const std::string& s);
std::string format_mac(const uint8_t mac[6]);

/* IDs: repeatable from seed + session name */
nmos::id seed_uuid(const std::string& seed);
nmos::id node_id(const nmos::id& seed);
nmos::id device_id(const nmos::id& seed);
struct res_ids {
  nmos::id source, flow, sender, receiver;
};
res_ids make_res_ids(const nmos::id& seed, const res_desc& d);

/* IS-04 */
nmos::resource make_node(const nmos::id& seed, const node_desc& n,
                         const nmos::settings& s);
nmos::resource make_device(const nmos::id& seed, const nmos::settings& s);
nmos::resource make_source(const nmos::id& seed, const res_desc& d,
                           const nmos::settings& s);
nmos::resource make_flow(const nmos::id& seed, const res_desc& d,
                         const nmos::settings& s);
nmos::resource make_sender(const nmos::id& seed, const res_desc& d,
                           const nmos::settings& s);
nmos::resource make_receiver(const nmos::id& seed, const res_desc& d,
                             const nmos::settings& s);
web::json::value make_receiver_caps(const res_desc& d);
/* IS-05: constraints + initial /staged and /active reflecting the session as created */
nmos::resource make_connection_sender(const nmos::id& seed, const res_desc& d);
nmos::resource make_connection_receiver(const nmos::id& seed, const res_desc& d);
web::json::value make_constraints(const res_desc& d);

/* activation */
struct tx_plan {
  bool enable = false;
  int legs = 1;
  /* false: port muted (master_enable or rtp_enabled false); its destination is kept for
   * /active and applied when the port is enabled again */
  std::array<bool, 2> leg_on{{false, false}};
  std::array<std::string, 2> dst_ip;
  std::array<uint16_t, 2> dst_port{{0, 0}};
};
struct rx_plan {
  bool enable = false;
  int legs = 1;
  /* false: port detached (master_enable or rtp_enabled false, or no address given) */
  std::array<bool, 2> leg_on{{false, false}};
  std::array<std::string, 2> ip; /* MTL ip_addr: group or unicast sender */
  std::array<std::string, 2> ssm;
  std::array<uint16_t, 2> port{{0, 0}};
};
/* resolve every "auto" in place (sender: source_ip, destination_ip, ports; receiver:
 * interface_ip, destination_port); throws model_error if impossible */
void resolve_auto(const res_desc& d, web::json::value& transport_params);
/* validate against MTL limits; throws model_error */
tx_plan plan_tx(const res_desc& d, bool master_enable, const web::json::value& tp);
rx_plan plan_rx(const res_desc& d, bool master_enable, const web::json::value& tp);
/* PATCH-time (static) checks of the merged /staged: MTL limits the constraints cannot
 * express (address classes, a unicast receiver leg without a source), and for receivers
 * the staged SDP against BCP-004-01 caps, the fixed payload type and SSRC. receiver =
 * IS-04 receiver data (caps), may be null for senders. own_ips = this node's MTL port IPs
 * (a sender must not target itself). Throws model_error (the engine maps it to 400). */
void validate_staged(const res_desc& d, const web::json::value& staged,
                     const web::json::value* receiver,
                     const std::vector<std::string>& own_ips = {});
/* one enabled receiver leg: what it occupies on an MTL port */
struct rx_use {
  std::string owner;     /* session name */
  std::string port_name; /* MTL port */
  bool kernel_socket = false;
  std::string ip; /* multicast group or unicast source */
  uint16_t port = 0;
};
std::vector<rx_use> rx_uses(const res_desc& d, const rx_plan& p);
/* MTL cannot serve one (group or unicast source, UDP port) on one MTL port to two
 * sessions (kernel backend: bind clash, rx_socket_init_fd in mt_dp_socket.c; DPDK: one
 * flow per tuple). On a kernel-socket port two unicast legs also clash on the UDP port
 * alone. Throws model_error naming the other receiver. */
void check_rx_conflict(const res_desc& d, const rx_plan& p,
                       const std::vector<rx_use>& others);
/* staging-time form: resolves a copy of the merged /staged; a no-op unless
 * master_enable is true and an activation is requested */
void check_rx_conflict_staged(const res_desc& d, const web::json::value& staged,
                              const std::vector<rx_use>& others);
void validate_receiver_sdp(const res_desc& d, const web::json::value& receiver,
                           const std::string& sdp);
/* plan -> the argument of st*_tx_update_destination / st*_rx_update_source: a port that
 * is off is muted / detached and carries no address. 0 or -EINVAL (bad address). */
int to_dest_info(const tx_plan& p, st_tx_dest_info* dst);
int to_source_info(const rx_plan& p, st_rx_source_info* src);

/* SDP for a sender from IS-04 resources + active transport params (CRLF) */
std::string make_sender_sdp(const web::json::value& node, const web::json::value& source,
                            const web::json::value& flow, const web::json::value& sender,
                            const res_desc& d, const web::json::value& transport_params);

/* helpers */
bool is_ipv4(const std::string& s);
bool is_multicast_v4(const std::string& s);

}  // namespace mtl_nmos

#endif
