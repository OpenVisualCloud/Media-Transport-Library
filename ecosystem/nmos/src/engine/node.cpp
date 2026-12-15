/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */
#include "node.h"

#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <exception>
#include <map>
#include <mutex>
#include <stdexcept>
#include <thread>

#include "cpprest/containerstream.h"
#include "cpprest/json.h"
#include "cpprest/uri.h"
#include "http_guard.h"
#include "nmos/activation_mode.h"
#include "nmos/api_utils.h"
#include "nmos/connection_api.h"
#include "nmos/connection_resources.h"
#include "nmos/json_fields.h"
#include "nmos/log_model.h"
#include "nmos/mdns.h"
#include "nmos/model.h"
#include "nmos/node_resources.h"
#include "nmos/node_server.h"
#include "nmos/resources.h"
#include "nmos/server.h"
#include "nmos/settings.h"
#include "nmos/slog.h"
#include "nmos/version.h"
#include "pplx/threadpool.h"
#include "request_gate.h"

namespace mtl_nmos {

using web::json::value;
using web::json::value_of;

namespace {

class bridge_gate : public slog::base_gate {
 public:
  bridge_gate(int level, log_fn sink)
      : threshold_(to_sev(level)), sink_(std::move(sink)) {
  }
  bool pertinent(slog::severity s) const override {
    return s >= threshold_;
  }
  void log(const slog::log_message& m) const override {
    const auto s = m.level();
    const int lvl = s >= slog::severities::error     ? 0
                    : s >= slog::severities::warning ? 1
                    : s >= slog::severities::info    ? 2
                                                     : 3;
    if (sink_) sink_(lvl, m.str());
  }

 private:
  static slog::severity to_sev(int level) {
    switch (level) {
      case 0:
        return slog::severities::error;
      case 1:
        return slog::severities::warning;
      case 2:
        return slog::severities::info;
      default:
        return slog::severities::too_much_info;
    }
  }
  slog::severity threshold_;
  log_fn sink_;
};

/* cpprest keeps one process-wide pool for its HTTP server, its clients and pplx tasks,
 * created on first use with 40 threads; the node needs far fewer */
const size_t k_http_threads = 8;
/* request_gate.h; 2 writers at once, as each holds a pool thread to its answer: more wait
 * in order, unbounded, behind later readers, and are applied even if their client left.
 * nmos-cpp runs the route that takes the model lock in a continuation of the request
 * (api_router), after the gate let it go: an activation that takes the lock in between
 * holds the thread of that continuation. So readers are bounded too, to keep
 * k_free_threads of the pool for the heartbeats and the registration of the node. */
const size_t k_max_queued = 256, k_max_writers = 2, k_free_threads = 2;
const size_t k_max_readers = k_http_threads - k_max_writers - k_free_threads;

}  // namespace

class node::impl {
 public:
  explicit impl(node_config c) : cfg(std::move(c)), gate(cfg.log_level, cfg.log) {
  }

  node_config cfg;
  nmos::node_model model;
  nmos::experimental::log_model log_model;
  bridge_gate gate;
  nmos::id seed, node_id, device_id;

  /* before server: outlives its listeners. The handlers hold a weak_ptr: a body read
   * that completes after the node is freed finds no gate and refuses the request. */
  std::shared_ptr<request_gate> requests;
  std::unique_ptr<nmos::server> server;
  std::thread engine;
  std::mutex mtx; /* engine thread state + registry (not the model) */
  std::condition_variable cv;
  bool started = false, stop_req = false, failed = false, stopped = false;
  std::string error;
  std::string registry; /* current Registration API, "" = none */

  std::map<nmos::id, std::shared_ptr<record>> records; /* guarded by model lock */

  /* last activation error per resource, for the 500 response body, and the pending
   * out-of-band commits (own mutex: used on HTTP threads without the model lock) */
  std::mutex emtx;
  std::map<nmos::id, std::string> last_error;
  pplx::task<void> commits = pplx::task_from_result();

  /* An activation and its rollback failed: resolve_auto threw, so nmos-cpp left /active
   * as it was, but the session is muted or detached now. nmos-cpp has no hook after a
   * failed activation and the resource cannot be modified from inside resolve_auto, so
   * the commit runs as a task on the cpprest pool: under the model write lock it sets
   * /active master_enable false, bumps the IS-05 and IS-04 versions and makes the IS-04
   * subscription inactive (which node_behaviour sends to the registry). Skipped if the
   * resource was removed or a later activation already succeeded. */
  void commit_forced_off(const std::shared_ptr<record>& r, unsigned seq) {
    auto lock = model.write_lock();
    if (records.find(r->id) == records.end() || !r->forced_off || r->forced != seq) {
      log(log_info,
          r->desc.name +
              ": master_enable false not committed (removed or activated again)");
      return;
    }
    const auto at = nmos::tai_now();
    nmos::id connected;
    const bool ok =
        nmos::modify_resource(model.connection_resources, r->id, [&](nmos::resource& c) {
          c.data[nmos::fields::version] = value::string(nmos::make_version(at));
          auto& active = nmos::fields::endpoint_active(c.data);
          active[nmos::fields::master_enable] = value::boolean(false);
          const auto& cid = is_tx(r->desc.k) ? nmos::fields::receiver_id(active)
                                             : nmos::fields::sender_id(active);
          if (!cid.is_null()) connected = cid.as_string();
        });
    if (ok)
      nmos::modify_resource(model.node_resources, r->id, [&](nmos::resource& res) {
        nmos::set_resource_subscription(res, false, connected, at);
      });
    model.notify();
    log(log_err, r->desc.name + ": /active master_enable false committed" +
                     (ok ? "" : " (connection resource missing)"));
  }

  /* model lock held (activation thread) */
  void post_forced_off(const std::shared_ptr<record>& r) {
    const unsigned seq = r->forced;
    auto t = pplx::create_task([this, r, seq] {
      try {
        commit_forced_off(r, seq);
      } catch (const std::exception& e) {
        log(log_err,
            r->desc.name + ": commit of master_enable false failed: " + e.what());
      }
    });
    std::lock_guard<std::mutex> l(emtx);
    commits = commits && t;
  }

  void set_thread_prio() {
    if (!cfg.cpus.empty()) {
      cpu_set_t set;
      CPU_ZERO(&set);
      for (int c : cfg.cpus) CPU_SET(c, &set);
      if (pthread_setaffinity_np(pthread_self(), sizeof(set), &set))
        log(log_warning,
            std::string("setting the affinity of the NMOS threads failed: ") +
                strerror(errno));
    }
    /* Linux nice is per thread and inherited by threads created afterwards */
    if (cfg.nice && setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), cfg.nice))
      log(log_warning, "setpriority(" + std::to_string(cfg.nice) + ") failed");
  }

  void log(int lvl, const std::string& m) {
    if (cfg.log && lvl <= cfg.log_level) cfg.log(lvl, m);
  }

  std::shared_ptr<record> find(const nmos::id& id) {
    auto it = records.find(id);
    return it == records.end() ? nullptr : it->second;
  }

  /* called with the model lock held */
  std::string build_sdp(record& r, const value& sender, const value& tp) {
    auto& res = model.node_resources;
    auto n = nmos::find_resource(res, {node_id, nmos::types::node});
    auto src = nmos::find_resource(res, {r.ids.source, nmos::types::source});
    auto flw = nmos::find_resource(res, {r.ids.flow, nmos::types::flow});
    if (res.end() == n || res.end() == src || res.end() == flw)
      throw std::logic_error("node, source or flow not found");
    return make_sender_sdp(n->data, src->data, flw->data, sender, r.desc, tp);
  }

  void device_list(const nmos::id& id, bool sender, bool add) {
    nmos::modify_resource(model.node_resources, device_id, [&](nmos::resource& d) {
      auto& arr = d.data[sender ? U("senders") : U("receivers")];
      value out = value::array();
      for (auto& v : arr.as_array())
        if (v.as_string() != id) web::json::push_back(out, v);
      if (add) web::json::push_back(out, value::string(id));
      arr = out;
      d.data[nmos::fields::version] = value::string(nmos::make_version());
    });
  }

  void erase_record(record& r) {
    auto& res = model.node_resources;
    if (is_tx(r.desc.k)) {
      nmos::erase_resource(model.connection_resources, r.ids.sender);
      nmos::erase_resource(res, r.ids.sender);
      nmos::erase_resource(res, r.ids.flow);
      nmos::erase_resource(res, r.ids.source);
      device_list(r.ids.sender, true, false);
    } else {
      nmos::erase_resource(model.connection_resources, r.ids.receiver);
      nmos::erase_resource(res, r.ids.receiver);
      device_list(r.ids.receiver, false, false);
    }
  }

  std::vector<std::string> own_ips;

  /* enabled legs of every other receiver; model lock held */
  std::vector<rx_use> other_rx_uses(const record& self) {
    std::vector<rx_use> out;
    for (auto& kv : records) {
      const auto& o = *kv.second;
      if (&o == &self || is_tx(o.desc.k)) continue;
      const auto u = rx_uses(o.desc, o.applied_rx);
      out.insert(out.end(), u.begin(), u.end());
    }
    return out;
  }

  /* The answer to a failed immediate activation names its error: a route placed between
   * the API routes and the "finally" handler (api_router::pop_back / support /
   * add_api_finally_handler, all public) rewrites the body of a 500 answer to PATCH
   * .../single/{senders,receivers}/{id}/staged with the error recorded for that resource.
   * It also holds the answer back until a pending commit_forced_off() is done, so the
   * client never reads the old /active after it. */
  void install_error_detail() {
    using namespace web::http::experimental::listener::api_router_using_declarations;
    auto& api =
        server->api_routers.at({{}, nmos::fields::connection_port(model.settings)});
    api.pop_back(); /* the finally handler nmos::support_api added last */
    api.support(U("/x-nmos/connection/[^/]+/single/(?:senders|receivers)/[^/]+/staged/?"),
                methods::PATCH,
                [this](http_request req, http_response res, const string_t&,
                       const route_parameters&) {
                  if (res.status_code() != status_codes::InternalError)
                    return pplx::task_from_result(true);
                  const auto parts = web::uri::split_path(req.request_uri().path());
                  if (parts.size() < 7) return pplx::task_from_result(true);
                  std::string text;
                  pplx::task<void> pending;
                  {
                    std::lock_guard<std::mutex> l(emtx);
                    auto e = last_error.find(utility::us2s(parts[5]));
                    if (e != last_error.end()) text = e->second;
                    pending = commits;
                  }
                  return pending.then([res, text]() mutable {
                    if (!text.empty())
                      set_reply(res, status_codes::InternalError,
                                nmos::make_error_response_body(
                                    status_codes::InternalError,
                                    U("Internal Server Error; activation failed"),
                                    utility::s2us(text)));
                    return true; /* go on to the finally handler */
                  });
                });
    /* bulk: the answer is 200 with one {id, code, error, debug} per item */
    api.support(
        U("/x-nmos/connection/[^/]+/bulk/(?:senders|receivers)/?"), methods::POST,
        [this](http_request, http_response res, const string_t&,
               const route_parameters&) {
          if (res.status_code() != status_codes::OK) return pplx::task_from_result(true);
          pplx::task<void> pending;
          {
            std::lock_guard<std::mutex> l(emtx);
            pending = commits;
          }
          return pending.then([res]() mutable { return res.extract_json(true); })
              .then([this, res](pplx::task<value> t) mutable {
                value body;
                try {
                  body = t.get();
                } catch (const std::exception&) {
                  return true;
                }
                if (body.is_array()) {
                  for (auto& item : body.as_array()) {
                    if (!item.is_object() || !item.has_integer_field(U("code")) ||
                        item.at(U("code")).as_integer() != 500 ||
                        !item.has_string_field(U("id")))
                      continue;
                    std::lock_guard<std::mutex> l(emtx);
                    auto e = last_error.find(utility::us2s(item.at(U("id")).as_string()));
                    if (e == last_error.end()) continue;
                    item[U("error")] =
                        value::string(U("Internal Server Error; activation failed"));
                    item[U("debug")] = value::string(utility::s2us(e->second));
                  }
                }
                set_reply(res, status_codes::OK, body);
                return true;
              });
        });
    nmos::add_api_finally_handler(api, gate);
  }

  /* Request limits, checked before nmos-cpp sees the request: the length of the URL, of
   * the body and of each JSON string in it. The handlers nmos::support_api installed on
   * each listener are replaced by the same three handlers with the checks in front (the
   * limits of the request head and of a bulk body are in http_guard.cpp). A request that
   * passes them goes to nmos-cpp through the request gate (request_gate.h). */

  static size_t longest_json_string(const std::vector<unsigned char>& b) {
    size_t best = 0, cur = 0;
    bool in = false, esc = false;
    for (unsigned char ch : b) {
      if (!in) {
        if (ch == '"') in = true, cur = 0;
      } else if (esc) {
        esc = false, cur++;
      } else if (ch == '\\') {
        esc = true, cur++;
      } else if (ch == '"') {
        in = false, best = std::max(best, cur);
      } else {
        cur++;
      }
    }
    return in ? std::max(best, cur) : best;
  }

  void install_request_guard() {
    using namespace web::http;
    requests = std::make_shared<request_gate>(
        [this] {
          if (!model.mutex.try_lock_shared()) return false;
          model.mutex.unlock_shared();
          return true;
        },
        k_max_queued, k_max_writers, k_max_readers);
    requests->start();
    size_t idx = 0;
    for (auto& kv : server->api_routers) {
      auto& listener = server->http_listeners[idx++];
      if (listener.uri().port() < 0) continue;
      auto router = kv.second;
      const auto refuse = [](http_request req, status_code code,
                             const utility::string_t& why) {
        /* cpprest answers once the body is complete: fail the body's buffer, so that the
         * read completes the body at its next write, as its only completer. */
        const auto out = req._get_impl()->outstream();
        if (out.is_valid())
          out.close(std::make_exception_ptr(std::runtime_error("request refused")))
              .then([](pplx::task<void> t) {
                try {
                  t.get();
                } catch (...) {
                }
              });
        http_response res;
        set_reply(res, code, nmos::make_error_response_body(code, {}, why));
        res.headers().add(header_names::connection, U("close"));
        req.reply(res);
      };
      auto pass = [router, refuse, waits = std::weak_ptr<request_gate>(requests)](
                      http_request req) mutable {
        /* as nmos::support_api does: nmos-cpp's handlers read the received time */
        req.headers().add(nmos::details::received_time, nmos::make_version());
        const auto& m = req.method();
        const bool writer = m == methods::PATCH || m == methods::POST ||
                            m == methods::PUT || m == methods::DEL;
        auto job = [router, refuse, req](std::shared_ptr<void> slot) mutable {
          try {
            if (!slot)
              return refuse(req, status_codes::ServiceUnavailable,
                            U("too many requests are waiting for this node"));
            req.get_response().then([slot](pplx::task<http_response>) {});
            router(req);
          } catch (...) {
            req._reply_if_not_already(status_codes::InternalError); /* frees the slot */
          }
        };
        const auto gate = waits.lock();
        if (!gate)
          return refuse(req, status_codes::ServiceUnavailable, U("the node is stopping"));
        gate->submit(writer, std::move(job));
      };
      auto api = [refuse, pass](http_request req) mutable {
        const auto& h = req.headers();
        const auto cl = h.find(header_names::content_length);
        const auto te = h.find(header_names::transfer_encoding);
        const std::string cl_value = cl == h.end() ? "" : utility::us2s(cl->second);
        const std::string te_value = te == h.end() ? "" : utility::us2s(te->second);
        const auto& m = req.method();
        const auto r = check_request_head(
            utility::us2s(m), req.request_uri().to_string().size(),
            cl == h.end() ? nullptr : &cl_value, te == h.end() ? nullptr : &te_value);
        if (r.status) return refuse(req, (status_code)r.status, utility::s2us(r.why));
        if (m != methods::PATCH && m != methods::POST && m != methods::PUT)
          return pass(req);
        const bool had_type = req.headers().has(header_names::content_type);
        const auto type = req.headers().content_type();
        req.extract_vector().then([refuse, pass, req, had_type, type](
                                      pplx::task<std::vector<unsigned char>> t) mutable {
          std::vector<unsigned char> body;
          try {
            body = t.get();
          } catch (const std::exception&) {
            return refuse(req, status_codes::BadRequest,
                          U("request body could not be read"));
          }
          if (longest_json_string(body) > k_max_json_string)
            return refuse(req, status_codes::BadRequest,
                          U("a string in the request body is longer than 8192 bytes"));
          if (req.method() == methods::POST) {
            const auto r = check_post_body(utility::us2s(req.relative_uri().path()),
                                           std::string(body.begin(), body.end()));
            if (r.status) return refuse(req, (status_code)r.status, utility::s2us(r.why));
          }
          const auto n = body.size();
          req.set_body(concurrency::streams::bytestream::open_istream(std::move(body)), n,
                       had_type ? type : utility::string_t(U("application/json")));
          if (!had_type) req.headers().remove(header_names::content_type);
          pass(req);
        });
      };
      listener.support(api);
      /* TRACE is refused (405), as the node implements no TRACE */
      listener.support(methods::TRCE, [refuse](http_request req) {
        refuse(req, status_codes::MethodNotAllowed, U("TRACE is not supported"));
      });
      listener.support(methods::OPTIONS, api);
      listener.support(methods::HEAD, [api](http_request req) mutable {
        /* as nmos::support_api does: nmos-cpp answers HEAD as a GET without the body */
        req.headers().add(nmos::details::actual_method, methods::HEAD);
        req.set_method(methods::GET);
        api(req);
      });
    }
  }

  nmos::experimental::node_implementation make_impl() {
    nmos::experimental::node_implementation ni;
    /* the default parser checks the SDP against the BCP-004-01 caps and any failure in it
     * becomes 500 (transport_file_error in connection_api.cpp, IS-05 issue 40). Parse
     * only here; the caps, payload type and SSRC are checked at staging in
     * validate_merged (400). */
    ni.on_parse_transport_file([](const nmos::resource& receiver,
                                  const nmos::resource& conn,
                                  const utility::string_t& type,
                                  const utility::string_t& data, slog::base_gate& g) {
        try {
          return nmos::details::parse_rtp_transport_file(
              [](const value&, const nmos::sdp_parameters&) {}, receiver, conn, type,
              data, g);
        } catch (const std::exception& e) {
          /* nmos-cpp turns a json_exception/runtime_error from here into 500 "Transport
           * file error" (transport_file_error). A malformed SDP is the controller's
           * error: http_exception is not caught there and the API handler answers 400. */
          throw web::http::http_exception(
              utility::s2us(std::string("transport file not usable: ") + e.what()));
        }
      })
        .on_validate_connection_resource_patch(
            [this](const nmos::resource& res, const nmos::resource& conn,
                   const value& merged, slog::base_gate&) {
              auto r = find(conn.id);
              if (!r) return;
              try {
                validate_staged(r->desc, merged, is_tx(r->desc.k) ? nullptr : &res.data,
                                own_ips);
                if (!is_tx(r->desc.k))
                  check_rx_conflict_staged(r->desc, merged, other_rx_uses(*r));
              } catch (const model_error& e) {
                throw web::json::json_exception(
                    e.what()); /* -> 400 (nmos::add_api_finally_handler) */
              }
            })
        .on_resolve_auto([this](const nmos::resource& res, const nmos::resource& conn,
                                value& tp) {
          auto r = find(conn.id);
          if (!r) {
            nmos::resolve_rtp_auto(conn.type, tp);
            return;
          }
          const bool me =
              nmos::fields::master_enable(nmos::fields::endpoint_staged(conn.data));
          /* throws: /active unchanged; an immediate activation answers 500 whatever the
           * exception type (nmos::connection_activation_thread) */
          try {
            if (is_tx(r->desc.k)) {
              /* build the transport file first, on a resolved copy: a failure here must
               * leave /active and MTL untouched (set_transportfile runs after /active
               * changed and must not fail) */
              auto resolved = tp;
              resolve_auto(r->desc, resolved);
              r->pending_sdp = build_sdp(*r, res.data, resolved);
              r->has_pending_sdp = true;
            }
            const auto others =
                is_tx(r->desc.k) ? std::vector<rx_use>{} : other_rx_uses(*r);
            activate(*r, me, tp,
                     [&](const rx_plan& p) { check_rx_conflict(r->desc, p, others); });
            std::lock_guard<std::mutex> l(emtx);
            last_error.erase(r->id);
          } catch (const std::exception& e) {
            r->has_pending_sdp = false;
            log(log_err, r->desc.name + ": activation failed: " + e.what());
            std::lock_guard<std::mutex> l(emtx);
            last_error[r->id] = e.what();
            throw;
          }
        })
        .on_set_transportfile([this](const nmos::resource& sender,
                                     const nmos::resource& conn, value& tf) {
          auto r = find(conn.id);
          if (!r) return;
          /* no catch: an error here propagates to nmos-cpp (500, staged unlocked) instead
           * of leaving a stale /transportfile silently */
          if (r->has_pending_sdp) {
            r->sdp = std::move(r->pending_sdp);
            r->has_pending_sdp = false;
          } else {
            r->sdp = build_sdp(
                *r, sender.data,
                nmos::fields::transport_params(nmos::fields::endpoint_active(conn.data)));
          }
          tf = nmos::make_connection_rtp_sender_transportfile(r->sdp);
        })
        /* required by nmos-cpp; MTL was already updated in resolve_auto */
        .on_connection_activated([](const nmos::resource&, const nmos::resource&) {})
        .on_registration_changed([this](const web::uri& uri) {
          std::lock_guard<std::mutex> l(mtx);
          registry = uri.is_empty() ? std::string() : utility::us2s(uri.to_string());
          cv.notify_all();
          log(log_info,
              "registration: " + (registry.empty() ? std::string("none") : registry));
        });
    return ni;
  }

  void engine_main() {
    /* every thread created from here (cpprest pool, nmos-cpp workers) inherits this
     * thread's affinity and nice value */
    set_thread_prio();
    pthread_setname_np(pthread_self(), "mtl_nmos_eng");
    try {
      /* size the cpprest pool here, before its first use, so that its threads are created
       * from this thread; it throws if the application or an earlier node already
       * started the pool, whose size and thread attributes then stay as they are */
      try {
        crossplat::threadpool::initialize_with_threads(k_http_threads);
      } catch (const std::exception&) {
        log(log_debug, "cpprest thread pool already running, left as it is");
      }
      server = std::make_unique<nmos::server>(
          nmos::experimental::make_node_server(model, make_impl(), log_model, gate));
      const auto unsupported = unsupported_server(*server, model.settings);
      if (!unsupported.empty())
        throw std::runtime_error(unsupported +
                                 ": this nmos-cpp version is not supported");
      /* make_node_server starts five behaviour threads; events (IS-07) messages, events
       * expiry and channel mapping (IS-08) activation serve APIs this node does not
       * expose. nmos-cpp has no switch for them: drop them by position. */
      {
        auto& tf = server->thread_functions;
        tf.erase(tf.begin() + 4);
        tf.erase(tf.begin() + 2);
        tf.erase(tf.begin() + 1);
      }
      install_error_detail();
      install_request_guard();
      /* Open the HTTP listeners here first, where a bind error throws, so that node
       * create fails on a port that is taken; nmos-cpp's open() then finds them open
       * and skips them. open() returns once
       * the socket listens or fails: nothing remote is waited for. */
      for (auto& l : server->http_listeners)
        if (0 <= l.uri().port()) l.open().wait();
      server->open().wait();
    } catch (const std::exception& e) {
      std::lock_guard<std::mutex> l(mtx);
      failed = true;
      error = e.what();
      cv.notify_all();
      return;
    }
    std::unique_lock<std::mutex> l(mtx);
    started = true;
    cv.notify_all();
    cv.wait(l, [&] { return stop_req; });
    l.unlock();
    if (requests) requests->stop();
    try {
      server->close().wait();
    } catch (const std::exception& e) {
      log(log_warning, std::string("close: ") + e.what());
    }
  }
};

std::string unsupported_server(const nmos::server& s, const value& settings) {
  if (s.thread_functions.size() != 5)
    return "thread prune: nmos-cpp starts " + std::to_string(s.thread_functions.size()) +
           " behaviour threads, not 5";
  if (!s.api_routers.count({{}, nmos::fields::connection_port(settings)}))
    return "error detail: nmos-cpp has no API router on the Connection API port";
  if (s.http_listeners.size() != s.api_routers.size())
    return "request guard: nmos-cpp has " + std::to_string(s.http_listeners.size()) +
           " HTTP listeners for " + std::to_string(s.api_routers.size()) + " API routers";
  return {};
}

static value build_settings(const node_config& c, const nmos::id& seed) {
  value s;
  s[U("label")] = value::string(c.label);
  s[U("description")] = value::string(c.label);
  s[U("seed_id")] = value::string(seed);
  s[U("host_address")] = value::string(c.host_address);
  s[U("host_addresses")] = value_of({value::string(c.host_address)});
  /* listen on the management address only, not the wildcard (and not the media ports) */
  s[U("server_address")] = value::string(c.host_address);
  s[U("http_port")] = c.http_port;
  /* advertise only what is implemented: no IS-07/08/12/13/14, no settings API, and no
   * manifest API: the manifest_href of a sender is its /transportfile of the Connection
   * API */
  for (auto k :
       {U("events_port"), U("events_ws_port"), U("channelmapping_port"),
        U("control_protocol_ws_port"), U("annotation_port"), U("configuration_port"),
        U("settings_port"), U("logging_port"), U("manifest_port")})
    s[k] = -1;
  /* static registry: no DNS-SD browse and no mDNS node advert */
  const web::uri u(utility::s2us(c.registry_url));
  s[U("registry_address")] = value::string(u.host());
  s[U("registration_port")] = u.port() > 0 ? u.port() : 80;
  const auto path = u.path();
  const auto pos = path.find(U("/x-nmos/registration/"));
  if (pos != utility::string_t::npos)
    s[U("registry_version")] = value::string(path.substr(pos + 21, 4));
  s[U("highest_pri")] = nmos::service_priorities::no_priority;
  s[U("pri")] = nmos::service_priorities::no_priority;
  nmos::insert_node_default_settings(s);
  return s;
}

node::node(node_config cfg) : p_(std::make_unique<impl>(std::move(cfg))) {
  auto& p = *p_;
  p.seed = seed_uuid(p.cfg.seed);
  p.node_id = node_id(p.seed);
  p.device_id = device_id(p.seed);
  p.model.settings = build_settings(p.cfg, p.seed);
  for (auto& i : p.cfg.ndesc.ifaces) p.own_ips.push_back(i.ip);
  p.log_model.settings = p.model.settings;
  auto lock = p.model.write_lock();
  nmos::insert_resource(p.model.node_resources,
                        make_node(p.seed, p.cfg.ndesc, p.model.settings));
  nmos::insert_resource(p.model.node_resources, make_device(p.seed, p.model.settings));
}

node::~node() {
  stop();
}

void node::start() {
  auto& p = *p_;
  p.engine = std::thread([&p] { p.engine_main(); });
  std::unique_lock<std::mutex> l(p.mtx);
  /* engine_main sets one of them on every path: open() binds and returns, or throws */
  p.cv.wait(l, [&] { return p.started || p.failed; });
  if (p.failed) {
    l.unlock();
    p.engine.join();
    p.stopped = true;
    throw std::runtime_error("nmos server open failed: " + p.error);
  }
}

/* how long stop() waits for the registry to take the unregistration */
const auto k_unregister_wait = std::chrono::seconds(3);

void node::stop() {
  auto& p = *p_;
  if (p.stopped) return;
  p.stopped = true;
  if (!p.engine.joinable()) return;
  bool registered;
  {
    /* controlled unregistration (IS-04): children first, then device and node */
    auto lock = p.model.write_lock();
    for (auto& kv : p.records) p.erase_record(*kv.second);
    p.records.clear();
    nmos::erase_resource(p.model.node_resources, p.device_id);
    nmos::erase_resource(p.model.node_resources, p.node_id);
    p.model.notify();
  }
  {
    std::unique_lock<std::mutex> l(p.mtx);
    registered = !p.registry.empty();
    if (registered)
      p.cv.wait_for(l, k_unregister_wait, [&] { return p.registry.empty(); });
    if (!p.registry.empty())
      p.log(log_warning, "node still registered at shutdown (registry slow?)");
  }
  {
    /* the records are gone, so a commit still queued on the pool finds nothing to do */
    pplx::task<void> pending;
    {
      std::lock_guard<std::mutex> l(p.emtx);
      pending = p.commits;
    }
    pending.wait(); /* each commit is one short write under the model lock */
    std::lock_guard<std::mutex> l(p.mtx);
    p.stop_req = true;
    p.cv.notify_all();
  }
  p.engine.join();
}

std::string node::port_ip(const std::string& port_name) const {
  for (auto& i : p_->cfg.ndesc.ifaces)
    if (i.name == port_name) return i.ip;
  throw model_error("session port '" + port_name +
                    "' is not an MTL port of this instance");
}

int node::add(const std::shared_ptr<record>& rec) {
  auto& p = *p_;
  auto lock = p.model.write_lock();
  for (auto& kv : p.records)
    if (kv.second->desc.name == rec->desc.name) return -EEXIST;
  std::weak_ptr<record> weak = rec;
  rec->on_forced_off = [&p, weak] {
    if (auto r = weak.lock()) p.post_forced_off(r);
  };
  const auto& s = p.model.settings;
  rec->ids = make_res_ids(p.seed, rec->desc);
  auto& res = p.model.node_resources;
  /* start_disabled: mute or detach before the resources exist, so IS-05 matches the wire,
   * and after the resources are built, which throws on a description they cannot take:
   * an add that fails leaves the session as it was */
  if (is_tx(rec->desc.k)) {
    rec->id = rec->ids.sender;
    auto source = make_source(p.seed, rec->desc, s);
    auto flow = make_flow(p.seed, rec->desc, s);
    auto sender = make_sender(p.seed, rec->desc, s);
    auto conn = make_connection_sender(p.seed, rec->desc);
    const auto sender_data = sender.data;
    const int ret = apply_initial(*rec);
    if (ret < 0) return ret;
    /* parents before children: the registration order follows insertion order */
    if (!nmos::insert_resource(res, std::move(source)).second) return -EEXIST;
    if (!nmos::insert_resource(res, std::move(flow)).second) return -EEXIST;
    rec->sdp = p.build_sdp(
        *rec, sender_data,
        nmos::fields::transport_params(nmos::fields::endpoint_active(conn.data)));
    conn.data[nmos::fields::endpoint_transportfile] =
        nmos::make_connection_rtp_sender_transportfile(rec->sdp);
    if (!nmos::insert_resource(res, std::move(sender)).second) return -EEXIST;
    nmos::insert_resource(p.model.connection_resources, std::move(conn));
    p.device_list(rec->id, true, true);
  } else {
    rec->id = rec->ids.receiver;
    auto receiver = make_receiver(p.seed, rec->desc, s);
    auto conn = make_connection_receiver(p.seed, rec->desc);
    const int ret = apply_initial(*rec);
    if (ret < 0) return ret;
    if (!nmos::insert_resource(res, std::move(receiver)).second) return -EEXIST;
    nmos::insert_resource(p.model.connection_resources, std::move(conn));
    p.device_list(rec->id, false, true);
  }
  p.records[rec->id] = rec;
  p.model.notify();
  return 0;
}

int node::remove(const std::shared_ptr<record>& rec) {
  auto& p = *p_;
  auto lock = p.model.write_lock(); /* serialises with activations */
  auto it = p.records.find(rec->id);
  if (it == p.records.end()) return -ENOENT;
  p.erase_record(*rec);
  p.records.erase(it);
  p.model.notify();
  std::lock_guard<std::mutex> l(p.emtx);
  p.last_error.erase(rec->id);
  return 0;
}

size_t node::resource_count() {
  auto lock = p_->model.read_lock();
  return p_->records.size();
}

bool node::port_kernel_socket(const std::string& port_name) const {
  for (auto& i : p_->cfg.ndesc.ifaces)
    if (i.name == port_name) return i.kernel_socket;
  return false;
}

}  // namespace mtl_nmos
