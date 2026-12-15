/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */
#include "activation.h"

#include <cstring>

namespace mtl_nmos {

void init_state(res_state& s) {
  const auto& d = s.desc;
  s.forced_off = false;
  s.applied_tx = tx_plan{};
  s.applied_rx = rx_plan{};
  s.applied_tx.legs = s.applied_rx.legs = (int)d.legs.size();
  for (size_t i = 0; i < d.legs.size() && i < s.applied_tx.dst_ip.size(); i++) {
    s.applied_tx.dst_ip[i] = d.legs[i].dst_ip;
    s.applied_tx.dst_port[i] = d.legs[i].dst_port;
    s.applied_tx.leg_on[i] = !d.start_disabled;
    s.applied_rx.ip[i] = d.legs[i].rx_ip;
    s.applied_rx.ssm[i] = d.legs[i].ssm_ip;
    s.applied_rx.port[i] = d.legs[i].rx_port;
    s.applied_rx.leg_on[i] = !d.start_disabled;
  }
  s.applied_tx.enable = s.applied_rx.enable = !d.start_disabled;
}

static int apply_tx(res_state& s, const tx_plan& p, apply_purpose why) {
  activation_request r;
  r.tx = true;
  r.purpose = why;
  r.tx_target = p;
  return s.binding->apply(r);
}

static int apply_rx(res_state& s, const rx_plan& p, apply_purpose why) {
  activation_request r;
  r.tx = false;
  r.purpose = why;
  r.rx_target = p;
  return s.binding->apply(r);
}

int apply_initial(res_state& s) {
  if (!s.desc.start_disabled) return 0;
  return is_tx(s.desc.k) ? apply_tx(s, s.applied_tx, apply_purpose::safe)
                         : apply_rx(s, s.applied_rx, apply_purpose::safe);
}

static void log(res_state& s, int level, const std::string& m) {
  if (s.log) s.log(level, s.desc.name + ": " + m);
}

static std::string describe(const tx_plan& p) {
  std::string r = p.enable ? "enable" : "disable";
  for (int i = 0; i < p.legs; i++)
    r += " " + p.dst_ip[i] + ":" + std::to_string(p.dst_port[i]) +
         (p.leg_on[i] ? "" : "(mute)");
  return r;
}

static std::string describe(const rx_plan& p) {
  std::string r = p.enable ? "enable" : "disable";
  for (int i = 0; i < p.legs; i++) {
    if (!p.leg_on[i]) {
      r += " detach";
      continue;
    }
    r += " " + p.ip[i] + (p.ssm[i].empty() ? "" : "(src " + p.ssm[i] + ")") + ":" +
         std::to_string(p.port[i]);
  }
  return r;
}

static std::string err_text(int ret) {
  return std::string(strerror(-ret)) + " (" + std::to_string(ret) + ")";
}

/* the activation and the rollback both failed, so what MTL sends or receives is unknown.
 * Mute or detach every port: that call reads no address, so neither ARP nor a join can
 * fail it. The last good addresses stay in applied_* for /active. */
static void force_off(res_state& s) {
  int ret;
  if (is_tx(s.desc.k)) {
    s.applied_tx.enable = false;
    s.applied_tx.leg_on = {{false, false}};
    ret = apply_tx(s, s.applied_tx, apply_purpose::safe);
  } else {
    s.applied_rx.enable = false;
    s.applied_rx.leg_on = {{false, false}};
    ret = apply_rx(s, s.applied_rx, apply_purpose::safe);
  }
  log(s, log_err,
      std::string(is_tx(s.desc.k) ? "mute" : "detach") +
          " of every port after the failed rollback " +
          (ret < 0 ? "FAILED too, " + err_text(ret) + ": the session state is unknown"
                   : "done") +
          "; master_enable forced to false");
  s.forced++;
  s.forced_off = true;
  if (s.on_forced_off) s.on_forced_off();
}

[[noreturn]] static void fail(const char* call, int ret, int r2) {
  throw activation_error(
      std::string("MTL ") + call + " failed: " + err_text(ret) +
      (r2 < 0 ? "; rollback failed too: " + err_text(r2) +
                    "; session muted or detached, master_enable forced to false"
              : "; previous state restored"));
}

void activate(res_state& s, bool me, web::json::value& tp, const rx_check_fn& rx_check) {
  s.activations++;
  resolve_auto(s.desc, tp); /* pure; throws model_error */

  if (is_tx(s.desc.k)) {
    const auto plan = plan_tx(s.desc, me, tp);
    log(s, log_info, "activate tx: " + describe(plan));
    /* every activation calls MTL, also a re-activation of the same parameters and a
     * disable (which mutes and so reads no address) */
    const int ret = apply_tx(s, plan, apply_purpose::activate);
    if (ret < 0) {
      s.failures++;
      const int r2 = apply_tx(s, s.applied_tx, apply_purpose::restore);
      s.restores++;
      log(s, r2 < 0 ? 0 : 1,
          "update_destination failed " + std::to_string(ret) + ", restore " +
              describe(s.applied_tx) +
              (r2 < 0 ? " FAILED " + std::to_string(r2) : " ok"));
      if (r2 < 0) force_off(s);
      fail("update_destination", ret, r2);
    }
    s.applied_tx = plan;
    s.forced_off = false;
    return;
  }

  const auto plan = plan_rx(s.desc, me, tp);
  if (rx_check) rx_check(plan); /* throws model_error before MTL is touched */
  log(s, log_info, "activate rx: " + describe(plan));
  const int ret = apply_rx(s, plan, apply_purpose::activate);
  if (ret < 0) {
    s.failures++;
    /* MTL frees the old queue and flow before it sets up the new ones, so a failed
     * update leaves the session without a source: put the previous one back */
    const int r2 = apply_rx(s, s.applied_rx, apply_purpose::restore);
    s.restores++;
    log(s, r2 < 0 ? 0 : 1,
        "update_source failed " + std::to_string(ret) + ", restore " +
            describe(s.applied_rx) + (r2 < 0 ? " FAILED " + std::to_string(r2) : " ok"));
    if (r2 < 0) force_off(s);
    fail("update_source", ret, r2);
  }
  s.applied_rx = plan;
  s.forced_off = false;
}

}  // namespace mtl_nmos
