/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */

/**
 * @file mtl_nmos.h
 *
 * Optional NMOS node for Media Transport Library st20p and st30p sessions, implementing
 * the AMWA IS-04 Node API and IS-05 Connection API, built on sony/nmos-cpp.
 *
 * The application creates its MTL sessions as usual and adds them to one NMOS node. The
 * Source, Flow and Sender, or the Receiver, are derived from the session ops. An IS-05
 * activation re-targets the session in place with st20p/st30p_tx_update_destination or
 * st20p/st30p_rx_update_source; format, payload type, SSRC, number of ports and the
 * interfaces stay as created.
 *
 * master_enable false mutes every port of a sender and detaches every port of a receiver
 * (rtp_enabled false does it for one port). The application is not told and keeps its
 * frame loop running: a muted sender takes frames at its cadence and sends no packet, a
 * detached receiver delivers no frame.
 *
 * Clock: the node advertises an internal clock in IS-04 and a=ts-refclk:localmac in the
 * SDP of its senders, also when MTL runs on PTP time, so an application whose senders
 * are PTP-locked cannot advertise that yet. The node takes TAI, the time of IS-05
 * scheduled activations, as CLOCK_REALTIME + 37 s, for a CLOCK_REALTIME on UTC. With
 * MTL_FLAG_PTP_ENABLE and MTL_FLAG_PHC2SYS_ENABLE, MTL sets CLOCK_REALTIME to the PTP
 * time, which is TAI, and the node takes CLOCK_REALTIME as TAI. The live nodes of a
 * process share one TAI clock: node create fails if it differs from theirs. The
 * deployment rules of README.md list the effects of CLOCK_REALTIME on TAI.
 *
 * Threading: every function may be called from any application thread, but not from the
 * log callback, which may run with an internal lock held (-EDEADLK or NULL there). Call
 * mtl_nmos_remove() before freeing a session that was added; after it returns the library
 * does not touch the session handle again.
 *
 * Errors: functions returning a handle return NULL and log the reason; functions
 * returning int return 0 or a negative errno.
 *
 * The node has no authentication: anyone who reaches it can connect and disconnect its
 * senders and receivers. All APIs share one endpoint, host_address:http_port. Requests
 * are limited to a 2048 byte URI, a 4 MiB body and 8192 byte JSON strings; a request
 * with any Transfer-Encoding gets 411, one whose Content-Length is not plain digits 400,
 * and one beyond 256 waiting requests 503, writing requests (PATCH, POST, PUT, DELETE)
 * run two at a time, and a refused request with a body is answered only when 4 KiB more
 * of the body or the close of the connection arrive (a client that waits on Expect:
 * 100-continue waits out its own timeout). Keep the node on a management network: the
 * node bounds the size of a request and the requests that wait, not the number of
 * connections or how long one stays open.
 */

#ifndef _MTL_NMOS_HEAD_H_
#define _MTL_NMOS_HEAD_H_

#include <mtl/mtl_api.h>
#include <mtl/st30_pipeline_api.h>
#include <mtl/st_pipeline_api.h>

#if defined(__cplusplus)
extern "C" {
#endif

/** Handle to an NMOS node */
typedef struct mtl_nmos_node* mtl_nmos_node_handle;
/** Handle to a session added to an NMOS node */
typedef struct mtl_nmos_res* mtl_nmos_res_handle;

/** The structure describing how to create an NMOS node. */
struct mtl_nmos_node_ops {
  /** Mandatory. The handle to the MTL instance of the sessions. */
  mtl_handle mt;
  /**
   * Mandatory. The parameters mt was created with; port, pmd and arp_timeout_s are read
   * during mtl_nmos_node_create() only. arp_timeout_s must be 1 to 3: a unicast
   * activation waits that long per port for ARP while the NMOS APIs are blocked, and a
   * wait near the registry expiry makes the node drop out of the registry.
   */
  const struct mtl_init_params* mtl_params;
  /** Mandatory. Label of the IS-04 Node and Device. */
  const char* label;
  /**
   * Mandatory. Seed of every UUID of the node: unique per node in the facility and the
   * same after a restart, e.g. "<facility>/<host>/<instance>". Two running nodes with one
   * seed overwrite each other in the registry.
   */
  const char* seed;
  /**
   * Mandatory. IPv4 management address: the only address the APIs listen on and the one
   * in every href. The IP of a DPDK based MTL port is refused, the IP of a kernel based
   * MTL port is accepted with a warning.
   */
  const char* host_address;
  /** Mandatory. Registration API to register with, e.g. "http://10.0.0.2:8010". */
  const char* registry_url;
  /** Optional. HTTP port of the APIs, 3212 if zero. */
  uint16_t http_port;
  /**
   * Optional. CPU list for the NMOS threads, e.g. "4-5,9". NULL: they inherit the
   * affinity of the thread calling mtl_nmos_node_create(), which by default includes
   * the MTL lcores; see doc/performance/isolation.md. They run at nice +10 either way.
   */
  const char* cpus;
  /** Optional. Lowest level passed to log, as in mtl_init_params (zero is debug). */
  enum mtl_log_level log_level;
  /** Optional. Log sink, stderr if NULL. Do not call mtl_nmos functions from it. */
  void (*log)(void* priv, enum mtl_log_level level, const char* msg);
  /** Optional. Private data for log. */
  void* priv;
};

/** The structure describing what the session ops cannot tell. All members optional. */
struct mtl_nmos_res_meta {
  /** Name, unique in the node and part of the UUIDs. NULL: the name in the ops. */
  const char* name;
  /** IS-04 label. NULL: name. */
  const char* label;
  /** IS-04 description. NULL: label. */
  const char* description;
  /** BCP-002-01 group hint "<group>[:<role>]". NULL: name. */
  const char* group_hint;
  /** Colorspace of a video Flow, "BT709" if NULL. */
  const char* colorspace;
  /** Transfer characteristic of a video Flow, "SDR" if NULL. */
  const char* transfer;
  /** ST 2110-30 channel order of an audio Source, e.g. "SMPTE2110.(ST)". */
  const char* channel_order;
  /**
   * Start with master_enable false: the session is muted (sender) or detached (receiver)
   * inside mtl_nmos_add_*, so it sends or receives from its create until that call.
   */
  bool start_disabled;
};

/**
 * Create an NMOS node and start its threads.
 *
 * @param ops
 *   The pointer to the structure describing the node.
 * @return
 *   - NULL on error, the reason is logged.
 *   - Otherwise, the handle to the node.
 */
mtl_nmos_node_handle mtl_nmos_node_create(const struct mtl_nmos_node_ops* ops);

/**
 * Unregister an NMOS node and stop its threads.
 *
 * @param node
 *   The handle to the node.
 * @return
 *   - 0: Success.
 *   - -EBUSY: Sessions are still added; remove them first. The node stays usable.
 *   - <0: Error code.
 */
int mtl_nmos_node_free(mtl_nmos_node_handle node);

/**
 * Add a st20p tx session to the node as an IS-04 Source, Flow and Sender.
 * udp_port and udp_src_port of every port in the ops must be non-zero.
 *
 * @param node
 *   The handle to the node.
 * @param tx
 *   The handle to the session.
 * @param ops
 *   The ops the session was created with; read during the call only.
 * @param meta
 *   The pointer to the structure describing the resource, or NULL.
 * @return
 *   - NULL on error, the reason is logged.
 *   - Otherwise, the handle for mtl_nmos_remove().
 */
mtl_nmos_res_handle mtl_nmos_add_st20p_tx(mtl_nmos_node_handle node, st20p_tx_handle tx,
                                          const struct st20p_tx_ops* ops,
                                          const struct mtl_nmos_res_meta* meta);

/**
 * Add a st20p rx session to the node as an IS-04 Receiver.
 * Parameters and return value as mtl_nmos_add_st20p_tx().
 */
mtl_nmos_res_handle mtl_nmos_add_st20p_rx(mtl_nmos_node_handle node, st20p_rx_handle rx,
                                          const struct st20p_rx_ops* ops,
                                          const struct mtl_nmos_res_meta* meta);

/**
 * Add a st30p tx session to the node as an IS-04 Source, Flow and Sender.
 * Parameters and return value as mtl_nmos_add_st20p_tx().
 */
mtl_nmos_res_handle mtl_nmos_add_st30p_tx(mtl_nmos_node_handle node, st30p_tx_handle tx,
                                          const struct st30p_tx_ops* ops,
                                          const struct mtl_nmos_res_meta* meta);

/**
 * Add a st30p rx session to the node as an IS-04 Receiver.
 * Parameters and return value as mtl_nmos_add_st20p_tx().
 */
mtl_nmos_res_handle mtl_nmos_add_st30p_rx(mtl_nmos_node_handle node, st30p_rx_handle rx,
                                          const struct st30p_rx_ops* ops,
                                          const struct mtl_nmos_res_meta* meta);

/**
 * Remove a session from its node and free the handle. Waits for an activation of the
 * session that is running; a scheduled one is dropped. The session keeps the
 * destination or source, mute and detach state of its last activation.
 *
 * @param res
 *   The handle returned by mtl_nmos_add_*.
 * @return
 *   - 0: Success.
 *   - <0: Error code.
 */
int mtl_nmos_remove(mtl_nmos_res_handle res);

#if defined(__cplusplus)
}
#endif

#endif
