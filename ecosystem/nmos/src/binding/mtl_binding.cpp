/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */
#include <mtl/mtl_api.h>
#include <mtl/st30_pipeline_api.h>
#include <mtl/st_pipeline_api.h>

#include <cerrno>

#include "binding.h"

namespace mtl_nmos {

namespace {

template <typename H, int (*Update)(H, st_tx_dest_info*)>
class tx_binding : public res_binding {
 public:
  explicit tx_binding(void* h) : h_((H)h) {
  }
  int apply(const activation_request& r) override {
    if (!r.tx) return -EINVAL;
    st_tx_dest_info dst;
    const int ret = to_dest_info(r.tx_target, &dst);
    if (ret < 0) return ret;
    return Update(h_, &dst);
  }

 private:
  H h_;
};

template <typename H, int (*Update)(H, st_rx_source_info*)>
class rx_binding : public res_binding {
 public:
  explicit rx_binding(void* h) : h_((H)h) {
  }
  int apply(const activation_request& r) override {
    if (r.tx) return -EINVAL;
    st_rx_source_info src;
    const int ret = to_source_info(r.rx_target, &src);
    if (ret < 0) return ret;
    return Update(h_, &src);
  }

 private:
  H h_;
};

}  // namespace

std::unique_ptr<res_binding> make_st20p_tx_binding(void* h) {
  return std::make_unique<tx_binding<st20p_tx_handle, st20p_tx_update_destination>>(h);
}
std::unique_ptr<res_binding> make_st20p_rx_binding(void* h) {
  return std::make_unique<rx_binding<st20p_rx_handle, st20p_rx_update_source>>(h);
}
std::unique_ptr<res_binding> make_st30p_tx_binding(void* h) {
  return std::make_unique<tx_binding<st30p_tx_handle, st30p_tx_update_destination>>(h);
}
std::unique_ptr<res_binding> make_st30p_rx_binding(void* h) {
  return std::make_unique<rx_binding<st30p_rx_handle, st30p_rx_update_source>>(h);
}

}  // namespace mtl_nmos
