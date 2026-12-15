/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */
#include <mtl/mtl_api.h>
#include <mtl/st30_pipeline_api.h>
#include <mtl/st_pipeline_api.h>

#include <cerrno>
#include <cstdlib>
#include <fstream>

#include "binding.h"

namespace mtl_nmos {

#ifdef MTL_NMOS_TEST_HOOKS
/* Failure injection, compiled into test builds only. The file named by the environment
 * variable MTL_NMOS_TEST_FAIL_APPLY holds one line "<session name|*> <mode>":
 *   apply          the activation calls MTL, then reports -EIO, so the rollback has real
 *                  work to do;
 *   apply+restore  as above, and the rollback fails without calling MTL; the safe state
 *                  that follows is real;
 *   all            the safe state fails too.
 * Returns 0: no injection, 1: call MTL then fail, 2: fail without calling MTL. */
static int injected(const std::string& name, apply_purpose why) {
  const char* path = getenv("MTL_NMOS_TEST_FAIL_APPLY");
  if (!path || !path[0]) return 0;
  std::ifstream f(path);
  if (!f) return 0;
  std::string who, mode;
  f >> who >> mode;
  if (who != "*" && who != name) return 0;
  if (mode.empty()) mode = "apply";
  switch (why) {
    case apply_purpose::activate:
      return 1;
    case apply_purpose::restore:
      return mode == "apply" ? 0 : 2;
    case apply_purpose::safe:
      return mode == "all" ? 2 : 0;
  }
  return 0;
}
#else
static inline int injected(const std::string&, apply_purpose) {
  return 0;
}
#endif

namespace {

template <typename H, int (*Update)(H, st_tx_dest_info*)>
class tx_binding : public res_binding {
 public:
  tx_binding(void* h, std::string name) : h_((H)h), name_(std::move(name)) {
  }
  int apply(const activation_request& r) override {
    if (!r.tx) return -EINVAL;
    const int inj = injected(name_, r.purpose);
    if (inj == 2) return -EIO;
    st_tx_dest_info dst;
    int ret = to_dest_info(r.tx_target, &dst);
    if (ret < 0) return ret;
    ret = Update(h_, &dst);
    return inj && ret >= 0 ? -EIO : ret;
  }

 private:
  H h_;
  std::string name_;
};

template <typename H, int (*Update)(H, st_rx_source_info*)>
class rx_binding : public res_binding {
 public:
  rx_binding(void* h, std::string name) : h_((H)h), name_(std::move(name)) {
  }
  int apply(const activation_request& r) override {
    if (r.tx) return -EINVAL;
    const int inj = injected(name_, r.purpose);
    if (inj == 2) return -EIO;
    st_rx_source_info src;
    int ret = to_source_info(r.rx_target, &src);
    if (ret < 0) return ret;
    ret = Update(h_, &src);
    return inj && ret >= 0 ? -EIO : ret;
  }

 private:
  H h_;
  std::string name_;
};

}  // namespace

std::unique_ptr<res_binding> make_st20p_tx_binding(void* h, const std::string& name) {
  return std::make_unique<tx_binding<st20p_tx_handle, st20p_tx_update_destination>>(h,
                                                                                    name);
}
std::unique_ptr<res_binding> make_st20p_rx_binding(void* h, const std::string& name) {
  return std::make_unique<rx_binding<st20p_rx_handle, st20p_rx_update_source>>(h, name);
}
std::unique_ptr<res_binding> make_st30p_tx_binding(void* h, const std::string& name) {
  return std::make_unique<tx_binding<st30p_tx_handle, st30p_tx_update_destination>>(h,
                                                                                    name);
}
std::unique_ptr<res_binding> make_st30p_rx_binding(void* h, const std::string& name) {
  return std::make_unique<rx_binding<st30p_rx_handle, st30p_rx_update_source>>(h, name);
}

}  // namespace mtl_nmos
