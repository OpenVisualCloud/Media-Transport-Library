/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * binding/: per-session adapter from an activation request to one MTL call. Virtual so
 * the activation state machine is unit tested with a fake.
 */
#ifndef MTL_NMOS_BINDING_H
#define MTL_NMOS_BINDING_H

#include <memory>
#include <string>

#include "../model/model.h"

namespace mtl_nmos {

/* why apply() is called: a new activation, the rollback to the last applied state after
 * a failed activation, or the safe state (every port muted or detached) after a failed
 * rollback and at start_disabled */
enum class apply_purpose { activate, restore, safe };

struct activation_request {
  bool tx = false;
  apply_purpose purpose = apply_purpose::activate;
  tx_plan tx_target; /* tx: update_destination; ports with !leg_on are muted */
  rx_plan rx_target; /* rx: update_source; ports with !leg_on are detached */
};

class res_binding {
 public:
  virtual ~res_binding() = default;
  /* 0 or -errno */
  virtual int apply(const activation_request& r) = 0;
};

/* the MTL bindings; the session handle stays owned by the application */
std::unique_ptr<res_binding> make_st20p_tx_binding(void* handle, const std::string& name);
std::unique_ptr<res_binding> make_st20p_rx_binding(void* handle, const std::string& name);
std::unique_ptr<res_binding> make_st30p_tx_binding(void* handle, const std::string& name);
std::unique_ptr<res_binding> make_st30p_rx_binding(void* handle, const std::string& name);

}  // namespace mtl_nmos

#endif
