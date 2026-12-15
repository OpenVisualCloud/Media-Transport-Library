/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 */
#include "request_gate.h"

#include <pthread.h>

#include <condition_variable>
#include <deque>
#include <mutex>
#include <utility>
#include <vector>

namespace mtl_nmos {

namespace {
using go_list = std::vector<std::pair<request_gate::job, std::shared_ptr<void>>>;
}

struct request_gate::state : std::enable_shared_from_this<state> {
  struct entry {
    bool writer;
    job run;
  };
  struct held_slot {
    held_slot(std::shared_ptr<state> st, bool w) : s(std::move(st)), writer(w) {
    }
    held_slot(const held_slot&) = delete;
    held_slot& operator=(const held_slot&) = delete;
    ~held_slot() {
      s->release(writer);
    }
    std::shared_ptr<state> s;
    bool writer;
  };

  std::function<bool()> lock_free;
  size_t max_queued, max_writers, max_readers;
  std::chrono::milliseconds retry;
  mutable std::mutex m;
  std::condition_variable cv;
  std::deque<entry> q;
  size_t writers = 0, readers = 0;
  /* the jobs that were taken and have not returned yet: stop() waits for none */
  size_t running = 0;
  std::condition_variable idle;
  bool stopped = false;

  /* with m held: a slot for a writer or a reader, nullptr if all of its kind are taken */
  std::shared_ptr<void> take_slot(bool writer) {
    size_t& held = writer ? writers : readers;
    if (held >= (writer ? max_writers : max_readers)) return nullptr;
    auto slot = std::make_shared<held_slot>(shared_from_this(), writer);
    held++;
    return slot;
  }

  /* with m held: moves the jobs that may go now to go, in order; a writer beyond
   * max_writers or a reader beyond max_readers keeps its place, the others behind it go.
   * go has room for all of q first: a slot that a failed emplace_back dropped here
   * would lock m again. */
  void take(go_list& go) {
    if (stopped || q.empty() || !lock_free()) return;
    go.reserve(go.size() + q.size());
    for (auto it = q.begin(); it != q.end();) {
      auto slot = take_slot(it->writer);
      if (!slot) {
        ++it;
        continue;
      }
      go.emplace_back(std::move(it->run), std::move(slot));
      it = q.erase(it);
    }
  }

  void release(bool writer) {
    go_list go;
    {
      std::lock_guard<std::mutex> l(m);
      (writer ? writers : readers)--;
      take(go);
      running += go.size();
    }
    run_caught(go);
  }

  /* runs the jobs that the caller counted in running, with m held, when it took them. A
   * job answers its own request, also when it throws; one that throws anyway must not
   * end the jobs after it, the gate thread or a destructor. */
  void run_caught(go_list& go) {
    for (auto& j : go) try {
        j.first(std::move(j.second));
      } catch (...) {
      }
    const size_t n = go.size();
    go.clear(); /* without m: the last copy of a writer slot locks it */
    std::lock_guard<std::mutex> l(m);
    running -= n;
    if (!running) idle.notify_all();
  }
};

request_gate::request_gate(std::function<bool()> lock_free, size_t max_queued,
                           size_t max_writers, size_t max_readers,
                           std::chrono::milliseconds retry)
    : s_(std::make_shared<state>()) {
  s_->lock_free = std::move(lock_free);
  s_->max_queued = max_queued;
  s_->max_writers = max_writers;
  s_->max_readers = max_readers;
  s_->retry = retry;
}

request_gate::~request_gate() {
  stop();
}

void request_gate::submit(bool writer, job run) {
  go_list go;
  {
    std::lock_guard<std::mutex> l(s_->m);
    std::shared_ptr<void> slot;
    if (!s_->stopped && !writer && s_->lock_free()) {
      s_->take(go);              /* the queue goes first */
      go.reserve(go.size() + 1); /* as in take(): no slot dropped with m held */
      slot = s_->take_slot(false);
    }
    if (slot) {
      go.emplace_back(std::move(run), std::move(slot));
    } else if (!s_->stopped && s_->q.size() < s_->max_queued) {
      s_->q.push_back({writer, std::move(run)});
      s_->take(go);
      if (!s_->q.empty()) s_->cv.notify_one();
    } else {
      go.emplace_back(std::move(run), nullptr);
    }
    s_->running += go.size();
  }
  s_->run_caught(go);
}

void request_gate::pump() {
  go_list go;
  {
    std::lock_guard<std::mutex> l(s_->m);
    s_->take(go);
    s_->running += go.size();
  }
  s_->run_caught(go);
}

void request_gate::start() {
  if (thread_.joinable()) return;
  thread_ = std::thread([s = s_] {
    pthread_setname_np(pthread_self(), "mtl_nmos_gate");
    std::unique_lock<std::mutex> l(s->m);
    while (!s->stopped) {
      if (s->q.empty()) {
        s->cv.wait(l);
        continue;
      }
      s->cv.wait_for(l, s->retry);
      go_list go;
      s->take(go);
      if (go.empty()) continue;
      s->running += go.size();
      l.unlock();
      s->run_caught(go);
      l.lock();
    }
  });
}

void request_gate::stop() {
  std::deque<state::entry> left;
  {
    std::lock_guard<std::mutex> l(s_->m);
    s_->stopped = true;
    left.swap(s_->q);
  }
  s_->cv.notify_all();
  if (thread_.joinable()) thread_.join();
  for (auto& e : left) try {
      e.run(nullptr);
    } catch (...) {
    }
  /* a job taken before the stop can still run on a thread of cpprest: in a submit, or
   * in the release of a writer slot. The owner frees what the jobs use after this. */
  std::unique_lock<std::mutex> l(s_->m);
  s_->idle.wait(l, [this] { return s_->running == 0; });
}

size_t request_gate::queued() const {
  std::lock_guard<std::mutex> l(s_->m);
  return s_->q.size();
}

size_t request_gate::writers() const {
  std::lock_guard<std::mutex> l(s_->m);
  return s_->writers;
}

size_t request_gate::readers() const {
  std::lock_guard<std::mutex> l(s_->m);
  return s_->readers;
}

}  // namespace mtl_nmos
