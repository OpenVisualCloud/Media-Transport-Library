/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * engine/http_guard: the request limits checked before nmos-cpp sees a request.
 */
#include "engine/http_guard.h"

#include <gtest/gtest.h>

using namespace mtl_nmos;

namespace {

int status(const std::string& method, const char* content_length,
           const char* transfer_encoding = nullptr, size_t uri = 20) {
  const std::string cl = content_length ? content_length : "";
  const std::string te = transfer_encoding ? transfer_encoding : "";
  return check_request_head(method, uri, content_length ? &cl : nullptr,
                            transfer_encoding ? &te : nullptr)
      .status;
}

}  // namespace

TEST(http_guard, uri_length) {
  EXPECT_EQ(0, status("GET", nullptr, nullptr, k_max_uri));
  EXPECT_EQ(414, status("GET", nullptr, nullptr, k_max_uri + 1));
}

TEST(http_guard, body_methods_need_a_content_length) {
  EXPECT_EQ(0, status("GET", nullptr));
  EXPECT_EQ(0, status("DELETE", nullptr));
  for (const char* m : {"PATCH", "POST", "PUT"}) {
    EXPECT_EQ(411, status(m, nullptr)) << m;
    EXPECT_EQ(0, status(m, "0")) << m;
    EXPECT_EQ(0, status(m, "123")) << m;
  }
}

/* a Content-Length is plain digits that fit in 64 bits */
TEST(http_guard, content_length_is_plain_digits) {
  for (const char* m : {"GET", "PATCH"})
    for (const char* v : {"-1", "", "+1", "1e3", "0x10", "12abc", " 1", "1 2", "1,1",
                          "18446744073709551615", "99999999999999999999"})
      EXPECT_EQ(400, status(m, v)) << m << " '" << v << "'";
}

TEST(http_guard, body_limit_for_every_method) {
  const auto max = std::to_string(k_max_body);
  const auto over = std::to_string(k_max_body + 1);
  for (const char* m : {"GET", "HEAD", "OPTIONS", "DELETE", "PATCH", "POST"}) {
    EXPECT_EQ(0, status(m, max.c_str())) << m;
    EXPECT_EQ(413, status(m, over.c_str())) << m;
    EXPECT_EQ(413, status(m, "9999999999999999999")) << m;
  }
  EXPECT_EQ(0, status("PATCH", "0000000000000000001"));
}

/* the node takes a body of a known length only, also next to a Content-Length */
TEST(http_guard, transfer_encoding_is_refused) {
  for (const char* m : {"GET", "PATCH"})
    for (const char* v : {"chunked", "gzip, chunked", "identity", ""})
      EXPECT_EQ(411, status(m, nullptr, v)) << m << " '" << v << "'";
  EXPECT_EQ(411, status("PATCH", "2", "chunked"));
}

/* each bulk item is an object with a string id */
TEST(http_guard, bulk_items_need_a_string_id) {
  const std::string bulk = "/x-nmos/connection/v1.1/bulk/receivers";
  const auto check = [&](const std::string& body) {
    return check_post_body(bulk, body).status;
  };
  const std::string ok = R"({"id":"a","params":{}})";
  EXPECT_EQ(0, check("[]"));
  EXPECT_EQ(0, check("[" + ok + "," + ok + "]"));
  for (const char* bad :
       {"1", "\"a\"", "null", "[]", "{}", R"({"id":1})", R"({"id":null})"}) {
    EXPECT_EQ(400, check("[" + ok + "," + bad + "]")) << bad;
    EXPECT_EQ(400, check(std::string("[") + bad + "]")) << bad;
  }
  /* not a JSON array: nmos-cpp refuses it before it stages anything */
  for (const char* other : {"", "{}", "1", "[", R"({"id":1})", "[1"})
    EXPECT_EQ(0, check(other)) << other;
}

TEST(http_guard, only_a_bulk_path_has_its_body_checked) {
  EXPECT_EQ(400, check_post_body("/x-nmos/connection/v1.1/bul%6b/senders", "[1]").status);
  EXPECT_EQ(400, check_post_body("/x-nmos/connection/v1.1/bulk%2Fsenders", "[1]").status);
  for (const char* path : {"/x-nmos/channelmapping/v1.0/map/activations",
                           "/x-nmos/connection/v1.1/single/senders/a/staged", "/bulk"})
    EXPECT_EQ(0, check_post_body(path, "[1]").status) << path;
}
