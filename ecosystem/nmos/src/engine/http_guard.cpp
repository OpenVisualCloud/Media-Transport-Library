/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */
#include "http_guard.h"

#include <cpprest/base_uri.h>
#include <cpprest/json.h>

#include <cstdint>

namespace mtl_nmos {

http_refusal check_request_head(const std::string& method, size_t uri_size,
                                const std::string* content_length,
                                const std::string* transfer_encoding) {
  if (uri_size > k_max_uri) return {414, "request URI longer than 2048 bytes"};
  if (transfer_encoding)
    return {411, "Transfer-Encoding is not supported, send a Content-Length"};
  const bool needs_body = method == "PATCH" || method == "POST" || method == "PUT";
  if (!content_length) {
    if (needs_body) return {411, "Content-Length is required"};
    return {};
  }
  const auto& v = *content_length;
  /* 2^64 - 1 has 20 digits; 19 digits cannot overflow the sum below */
  if (v.empty() || v.size() > 19) return {400, "Content-Length is not a number of bytes"};
  uint64_t n = 0;
  for (char c : v) {
    if (c < '0' || c > '9') return {400, "Content-Length is not a number of bytes"};
    n = n * 10 + (uint64_t)(c - '0');
  }
  if (n > k_max_body) return {413, "request body larger than 4 MiB"};
  return {};
}

http_refusal check_post_body(const std::string& path, const std::string& body) {
  std::string decoded = path;
  try {
    decoded = web::uri::decode(path);
  } catch (...) {
  }
  if (decoded.find("/bulk/") == std::string::npos) return {};
  std::error_code ec;
  const auto v = web::json::value::parse(body, ec);
  if (ec || !v.is_array()) return {};
  const auto& items = v.as_array();
  for (size_t i = 0; i < items.size(); i++) {
    const auto& item = items.at(i);
    if (!item.is_object() || !item.has_string_field(U("id")))
      return {400,
              "bulk item " + std::to_string(i) + " is not an object with a string id"};
  }
  return {};
}

}  // namespace mtl_nmos
