/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * Holds API requests back while the model lock is taken, so that a waiting request holds
 * no thread of the cpprest pool, which the heartbeats of the node need.
 */
#ifndef MTL_NMOS_REQUEST_GATE_H
#define MTL_NMOS_REQUEST_GATE_H

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <thread>

namespace mtl_nmos {

class request_gate {
 public:
  /* slot: nullptr when the request is refused (queue full or gate stopped). The slot of
   * a writer or a reader stays taken until the last copy of slot is gone. */
  using job = std::function<void(std::shared_ptr<void> slot)>;

  /* lock_free: true when the model lock could be taken now (it must not block).
   * max_readers bounds the readers that a lock taken after their check can still hold
   * on a thread: nmos-cpp takes the lock in a continuation of the request, later. */
  request_gate(std::function<bool()> lock_free, size_t max_queued, size_t max_writers,
               size_t max_readers,
               std::chrono::milliseconds retry = std::chrono::milliseconds(10));
  ~request_gate();
  request_gate(const request_gate&) = delete;
  request_gate& operator=(const request_gate&) = delete;

  /* runs run on the calling thread if it may go now, a reader whenever the lock is free
   * and a reader slot is free; else queues it (in order), or refuses it beyond
   * max_queued */
  void submit(bool writer, job run);
  /* runs the queued jobs that may go now (the thread of the gate calls it) */
  void pump();
  /* the thread that retries the queue; created from the calling thread */
  void start();
  /* refuses what is queued and all that comes later; lock_free is not called again.
   * Returns once no job runs: not from a job. */
  void stop();
  size_t queued() const;
  size_t writers() const;
  size_t readers() const;

 private:
  struct state;
  std::shared_ptr<state> s_;
  std::thread thread_;
};

}  // namespace mtl_nmos

#endif
