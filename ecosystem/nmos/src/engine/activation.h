/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Activation state machine. Runs inside nmos-cpp's resolve_auto hook, i.e. on the
 * connection_activation thread, with the model write lock held, on a copy of /staged
 * that becomes /active only if this returns. Throwing keeps /active unchanged and makes
 * an immediate activation return HTTP 500.
 */
#ifndef MTL_NMOS_ACTIVATION_H
#define MTL_NMOS_ACTIVATION_H

#include <functional>
#include <memory>
#include <string>

#include "../binding/binding.h"
#include "../model/model.h"

namespace mtl_nmos {

/* the levels of the log, most severe first */
enum log_level { log_err, log_warning, log_info, log_debug };

struct activation_error : std::runtime_error {
  using std::runtime_error::runtime_error;
};

struct res_state {
  res_desc desc;
  std::unique_ptr<res_binding> binding;
  /* what MTL was last told (restore target on failure) */
  tx_plan applied_tx;
  rx_plan applied_rx;
  /* an activation and its rollback both failed: every port was muted or detached and
   * applied_* says so, but /active does not yet. Called once per such failure, with the
   * model lock held; the engine commits master_enable false to /active later. Cleared
   * by the next successful activation. */
  bool forced_off = false;
  std::function<void()> on_forced_off;
  std::function<void(int, const std::string&)> log; /* level: a log_level */
  /* counters for tests */
  unsigned activations = 0, failures = 0, restores = 0, forced = 0;
};

/* initialise applied_* from the desc (the session as created) */
void init_state(res_state& s);
/* start_disabled: mute or detach every port now, so the wire matches /active before the
 * resource is visible. 0 or -errno. */
int apply_initial(res_state& s);

/* resolve auto, validate, apply. Throws activation_error / model_error.
 * rx_check (optional) sees the receiver plan before MTL is touched and may throw
 * model_error (the engine uses it for the cross-receiver duplicate check). */
using rx_check_fn = std::function<void(const rx_plan&)>;
void activate(res_state& s, bool master_enable, web::json::value& transport_params,
              const rx_check_fn& rx_check = {});

}  // namespace mtl_nmos

#endif
