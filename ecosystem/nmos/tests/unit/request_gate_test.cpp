/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright(c) 2026 Intel Corporation
 *
 * engine/request_gate: requests wait for the model lock in a queue, not on a thread.
 */
#include "engine/request_gate.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <future>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace mtl_nmos;

namespace {

struct fixture {
  std::atomic<bool> free{true};
  std::atomic<int> lock_checks{0};
  std::vector<std::string> ran, refused;
  std::vector<std::shared_ptr<void>> kept;
  request_gate gate;

  explicit fixture(size_t max_queued = 8, size_t max_writers = 2, size_t max_readers = 8)
      : gate(
            [this] {
              lock_checks++;
              return free.load();
            },
            max_queued, max_writers, max_readers) {
  }

  /* a request that keeps its slot (as a request does until its answer is set) */
  void submit(const std::string& name, bool writer = false, bool keep = false) {
    gate.submit(writer, [this, name, keep](std::shared_ptr<void> slot) {
      if (!slot) return refused.push_back(name);
      ran.push_back(name);
      if (keep) kept.push_back(slot);
    });
  }
};

using names = std::vector<std::string>;

/* how long a stop() that does not wait would take to return */
const auto k_stop_returns = std::chrono::milliseconds(50);

/* a job that runs until go is set */
struct held_job {
  std::promise<void> entered, go;
  std::shared_future<void> released = go.get_future().share();
  std::atomic<bool> done{false};

  request_gate::job job() {
    return [this](std::shared_ptr<void>) {
      entered.set_value();
      released.wait();
      done = true;
    };
  }
};

/* stop() on another thread, while held runs: it must return only after the job. The
 * time a stop() that does not wait gets to return counts from the first refused
 * request, when stop() has begun. */
void expect_stop_waits_for(request_gate& gate, held_job& held) {
  held.entered.get_future().wait();
  std::atomic<bool> stopped{false};
  std::thread stopper([&] {
    gate.stop();
    stopped = true;
  });
  std::atomic<bool> refused{false};
  while (!refused) {
    gate.submit(false, [&](std::shared_ptr<void> slot) { refused = !slot; });
    std::this_thread::yield();
  }
  std::this_thread::sleep_for(k_stop_returns);
  EXPECT_FALSE(stopped) << "stop() returned while a job runs";
  held.go.set_value();
  stopper.join();
  EXPECT_TRUE(held.done);
}

}  // namespace

TEST(request_gate, goes_at_once_when_the_lock_is_free) {
  fixture f;
  f.submit("a");
  EXPECT_EQ(names{"a"}, f.ran);
  EXPECT_EQ(0u, f.gate.queued());
}

TEST(request_gate, waits_while_the_lock_is_taken) {
  fixture f;
  f.free = false;
  f.submit("a");
  f.submit("b");
  f.gate.pump();
  EXPECT_TRUE(f.ran.empty());
  EXPECT_EQ(2u, f.gate.queued());
  f.free = true;
  f.gate.pump();
  EXPECT_EQ((names{"a", "b"}), f.ran);
  EXPECT_EQ(0u, f.gate.queued());
}

TEST(request_gate, a_new_request_does_not_pass_the_queue) {
  fixture f;
  f.free = false;
  f.submit("a");
  f.free = true;
  f.submit("b");
  EXPECT_EQ((names{"a", "b"}), f.ran);
}

TEST(request_gate, writers_are_limited_and_readers_pass_them) {
  fixture f(8, 2);
  f.submit("w1", true, true);
  f.submit("w2", true, true);
  f.submit("w3", true, true);
  f.submit("r");
  EXPECT_EQ((names{"w1", "w2", "r"}), f.ran);
  EXPECT_EQ(2u, f.gate.writers());
  EXPECT_EQ(1u, f.gate.queued());
  auto w1 = std::move(f.kept.front());
  f.kept.erase(f.kept.begin());
  w1.reset(); /* the answer of w1 is set */
  EXPECT_EQ((names{"w1", "w2", "r", "w3"}), f.ran);
  EXPECT_EQ(2u, f.gate.writers());
  f.kept.clear();
  EXPECT_EQ(0u, f.gate.writers());
}

TEST(request_gate, a_writer_slot_is_free_when_no_one_keeps_it) {
  fixture f(8, 1);
  f.submit("w1", true);
  f.submit("w2", true);
  EXPECT_EQ((names{"w1", "w2"}), f.ran);
  EXPECT_EQ(0u, f.gate.writers());
}

TEST(request_gate, refuses_beyond_the_queue_limit) {
  fixture f(2);
  f.free = false;
  f.submit("a");
  f.submit("b");
  f.submit("c");
  EXPECT_EQ(names{"c"}, f.refused);
  EXPECT_EQ(2u, f.gate.queued());
}

TEST(request_gate, a_reader_goes_while_the_lock_is_free_and_the_queue_is_full) {
  fixture f(1, 1);
  f.submit("w1", true, true);
  f.submit("w2", true, true); /* waits for the writer slot of w1: the queue is full */
  f.submit("r");
  EXPECT_EQ((names{"w1", "r"}), f.ran);
  EXPECT_TRUE(f.refused.empty());
  f.free = false;
  f.submit("r2");
  EXPECT_EQ(names{"r2"}, f.refused);
}

TEST(request_gate, a_job_that_throws_stops_no_other_job) {
  fixture f(8, 1);
  f.free = false;
  f.gate.submit(true, [](std::shared_ptr<void>) { throw std::runtime_error("job"); });
  f.submit("b");
  f.submit("w", true, true);
  f.free = true;
  EXPECT_NO_THROW(f.submit("c"));
  std::sort(f.ran.begin(), f.ran.end()); /* w goes when the slot of the thrower is free */
  EXPECT_EQ((names{"b", "c", "w"}), f.ran);
  EXPECT_EQ(1u, f.gate.writers());
}

TEST(request_gate, stop_refuses_the_queue_and_later_requests) {
  fixture f;
  f.free = false;
  f.submit("a");
  f.submit("b");
  f.gate.stop();
  EXPECT_EQ((names{"a", "b"}), f.refused);
  const int checks = f.lock_checks;
  f.free = true;
  f.submit("c");
  f.gate.pump();
  EXPECT_EQ((names{"a", "b", "c"}), f.refused);
  EXPECT_TRUE(f.ran.empty());
  EXPECT_EQ(checks, f.lock_checks);
}

TEST(request_gate, a_slot_released_after_stop_is_harmless) {
  fixture f;
  f.submit("w", true, true);
  f.gate.stop();
  const int checks = f.lock_checks;
  f.kept.clear();
  EXPECT_EQ(0u, f.gate.writers());
  EXPECT_EQ(checks, f.lock_checks);
}

TEST(request_gate, stop_waits_for_a_running_job) {
  fixture f;
  held_job held;
  std::thread caller([&] { f.gate.submit(false, held.job()); });
  expect_stop_waits_for(f.gate, held);
  caller.join();
}

TEST(request_gate, stop_waits_for_a_job_that_the_release_of_a_writer_runs) {
  fixture f(8, 1);
  held_job held;
  f.submit("w", true, true);
  f.gate.submit(true, held.job());
  EXPECT_EQ(1u, f.gate.queued());
  std::thread releaser([&] { f.kept.clear(); });
  expect_stop_waits_for(f.gate, held);
  releaser.join();
}

TEST(request_gate, its_thread_retries_the_queue) {
  std::mutex m;
  std::condition_variable cv;
  bool ran = false;
  std::atomic<bool> free{false};
  request_gate gate([&] { return free.load(); }, 8, 2, 8, std::chrono::milliseconds(1));
  gate.start();
  gate.submit(false, [&](std::shared_ptr<void> slot) {
    std::lock_guard<std::mutex> l(m);
    ran = slot != nullptr;
    cv.notify_all();
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  {
    std::lock_guard<std::mutex> l(m);
    EXPECT_FALSE(ran);
  }
  free = true;
  std::unique_lock<std::mutex> l(m);
  EXPECT_TRUE(cv.wait_for(l, std::chrono::seconds(5), [&] { return ran; }));
}

/* a writer beyond the limit keeps its place in the queue, and the readers queued behind
 * it go when the lock is free */
TEST(request_gate, a_queued_reader_passes_a_writer_beyond_the_limit) {
  fixture f(8, 1);
  f.submit("w1", true, true); /* runs and keeps the only writer slot */
  f.free = false;
  f.submit("w2", true, true);
  f.submit("r");
  EXPECT_EQ(names{"w1"}, f.ran);
  f.free = true;
  f.gate.pump();
  EXPECT_EQ((names{"w1", "r"}), f.ran);
  EXPECT_EQ(1u, f.gate.queued());
  auto w1 = std::move(f.kept.front());
  f.kept.erase(f.kept.begin());
  w1.reset(); /* the answer of w1 is set: w2 goes */
  EXPECT_EQ((names{"w1", "r", "w2"}), f.ran);
  EXPECT_EQ(0u, f.gate.queued());
}

/* nmos-cpp takes the model lock after the gate let a reader go: the readers that hold
 * their slot are bounded, the next one waits in the queue, in order, for a free slot */
TEST(request_gate, readers_are_limited_too) {
  fixture f(8, 2, 2);
  f.submit("r1", false, true);
  f.submit("r2", false, true);
  f.submit("r3", false, true);
  f.submit("w", true, true);
  EXPECT_EQ((names{"r1", "r2", "w"}), f.ran);
  EXPECT_EQ(2u, f.gate.readers());
  EXPECT_EQ(1u, f.gate.queued());
  auto r1 = std::move(f.kept.front());
  f.kept.erase(f.kept.begin());
  r1.reset(); /* the answer of r1 is sent */
  EXPECT_EQ((names{"r1", "r2", "w", "r3"}), f.ran);
  EXPECT_EQ(0u, f.gate.queued());
  f.kept.clear();
  EXPECT_EQ(0u, f.gate.readers());
  EXPECT_EQ(0u, f.gate.writers());
}
