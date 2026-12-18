/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * The request limits that the node checks before nmos-cpp sees a request (node.cpp
 * install_request_guard), apart from cpprest so that unit tests reach them.
 */
#ifndef MTL_NMOS_HTTP_GUARD_H
#define MTL_NMOS_HTTP_GUARD_H

#include <cstddef>
#include <string>

namespace mtl_nmos {

constexpr size_t k_max_uri = 2048, k_max_body = 4u << 20, k_max_json_string = 8192;

struct http_refusal {
  int status = 0; /* 0: the request may go on */
  std::string why;
};

/* Headers as cpprest keeps them, or nullptr. The node takes a body of a known length
 * only: a Content-Length of plain digits, and no Transfer-Encoding. */
http_refusal check_request_head(const std::string& method, size_t uri_size,
                                const std::string* content_length,
                                const std::string* transfer_encoding);

/* A POST to a decoded path with "/bulk/": each item must be an object with a string
 * "id" (400). */
http_refusal check_post_body(const std::string& path, const std::string& body);

}  // namespace mtl_nmos

#endif
