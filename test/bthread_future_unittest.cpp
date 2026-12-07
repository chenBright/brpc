// Licensed to the Apache Software Foundation (ASF) under one
// or more contributor license agreements.  See the NOTICE file
// distributed with this work for additional information
// regarding copyright ownership.  The ASF licenses this file
// to you under the Apache License, Version 2.0 (the
// "License"); you may not use this file except in compliance
// with the License.  You may obtain a copy of the License at
//
//   http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing,
// software distributed under the License is distributed on an
// "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
// KIND, either express or implied.  See the License for the
// specific language governing permissions and limitations
// under the License.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <thread>
#include <vector>
#include <gtest/gtest.h>
#include "bthread/bthread.h"
#include "bthread/countdown_event.h"
#include "bthread/future.h"
#include "butil/time.h"

namespace {

using namespace std::chrono;

TEST(BthreadFutureTest, copies_share_the_published_value) {
    bthread::Future<std::unique_ptr<int>> empty;
    EXPECT_FALSE(empty.valid());
    EXPECT_FALSE(empty.ready());

    bthread::Promise<std::unique_ptr<int>> promise;
    auto first = promise.get_future();
    const auto copy = first;
    auto second = promise.get_future();
    EXPECT_FALSE(promise.ready());
    promise.set_value(std::make_unique<int>(42));
    EXPECT_TRUE(copy.ready());
    EXPECT_EQ(&first.get(), &copy.get());
    EXPECT_EQ(&copy.get(), &second.get());
    EXPECT_EQ(&second.get(), &promise.get_future().get());
    ASSERT_NE(nullptr, copy.get());
    EXPECT_EQ(42, *copy.get());
}

TEST(BthreadFutureTest, wakes_bthread_and_pthread_readers) {
    bthread::Promise<int> promise;
    struct Readers {
        bthread::Future<int> future;
        bthread::CountdownEvent started{2};
    } readers{promise.get_future()};

    bthread_t tid;
    ASSERT_EQ(0, bthread_start_background(&tid, nullptr, [](void* arg) -> void* {
        auto* readers = static_cast<Readers*>(arg);
        readers->started.signal();
        EXPECT_EQ(17, readers->future.get());
        return nullptr;
    }, &readers));
    std::thread thread([&] {
        readers.started.signal();
        const timespec deadline = butil::seconds_from_now(5);
        if (readers.future.wait_for(&deadline)) {
            EXPECT_EQ(17, readers.future.get());
        } else {
            ADD_FAILURE() << "pthread timed out waiting for the result";
        }
    });
    EXPECT_EQ(0, readers.started.wait());
    promise.set_value(17);
    thread.join();
    EXPECT_EQ(0, bthread_join(tid, nullptr));
    const timespec expired = {};
    EXPECT_TRUE(readers.future.wait_for(&expired));
}

TEST(BthreadFutureTest, interrupted_wait_keeps_its_deadline) {
    bthread::Promise<void> promise;
    struct Waiter {
        bthread::Future<void> future;
        bthread::CountdownEvent started;
        bthread::CountdownEvent finished;
    } waiter{promise.get_future(), {}, {}};

    const timespec expired = {};
    EXPECT_FALSE(waiter.future.wait_for(&expired));

    bthread_t tid;
    ASSERT_EQ(0, bthread_start_background(&tid, nullptr, [](void* arg) -> void* {
        auto* waiter = static_cast<Waiter*>(arg);
        waiter->started.signal();
        auto start = steady_clock::now();
        const timespec deadline = butil::milliseconds_from_now(30);
        EXPECT_FALSE(waiter->future.wait_for(&deadline));
        EXPECT_GE(steady_clock::now() - start, milliseconds(20));
        waiter->finished.signal();
        EXPECT_TRUE(waiter->future.wait_for(nullptr));
        return nullptr;
    }, &waiter));
    EXPECT_EQ(0, waiter.started.wait());
    const auto deadline = steady_clock::now() + seconds(2);
    while (waiter.finished.timed_wait(butil::milliseconds_from_now(1)) == ETIMEDOUT &&
           steady_clock::now() < deadline) {
        bthread_interrupt(tid);
    }
    // Release the reader even if an implementation restarts the entire timeout.
    promise.set_value();
    EXPECT_EQ(0, bthread_join(tid, nullptr));
    EXPECT_TRUE(waiter.future.wait_for(&expired));
}

TEST(BthreadFutureTest, callbacks_registered_during_publication_run_once) {
    bthread::Promise<int> promise;
    auto future = promise.get_future();
    constexpr int count = 64;
    std::atomic<int> calls[count];
    for (auto& call : calls) {
        call.store(0);
    }
    const auto publisher = std::this_thread::get_id();
    bthread::CountdownEvent registered;
    bthread::CountdownEvent start;
    std::thread registrar([&] {
        future.on_finish([&] {
            EXPECT_TRUE(future.ready());
            EXPECT_EQ(publisher, std::this_thread::get_id());
        });
        registered.signal();
        start.wait();
        for (int i = 0; i < count; ++i) {
            future.on_finish([&, i](const int& value) {
                EXPECT_EQ(42, value);
                ++calls[i];
            });
        }
    });
    EXPECT_EQ(0, registered.wait());
    start.signal();
    promise.set_value(42);
    registrar.join();
    for (const auto& call : calls) {
        EXPECT_EQ(1, call.load());
    }
}

TEST(BthreadFutureTest, chains_values_and_void_before_and_after_completion) {
    for (bool already_ready : {false, true}) {
        bthread::Promise<int> promise;
        auto source = promise.get_future();
        if (already_ready) {
            promise.set_value(17);
        }
        auto sum = source.then([add = std::make_unique<int>(25)](int value) {
            return value + *add;
        });
        int seen = 0;
        auto done = sum.then([&](int value) { seen = value; });
        // Dropping this downstream handle still leaves the callback registered.
        done.then([&] { ++seen; });
        EXPECT_EQ(already_ready, done.ready());
        if (!already_ready) {
            promise.set_value(17);
        }
        done.get();
        EXPECT_EQ(17, source.get());
        EXPECT_EQ(42, sum.get());
        EXPECT_EQ(43, seen);
    }
}

TEST(BthreadFutureTest, publishes_lvalue_references) {
    bthread::Promise<int&> promise;
    auto future = promise.get_future();
    int value = 3;
    auto address = future.then([](auto& stored) { return &stored; });
    promise.set_value(value);
    EXPECT_EQ(&value, &future.get());
    EXPECT_EQ(&value, address.get());
    future.on_finish([&](auto& stored) { EXPECT_EQ(&value, &stored); });
    future.get() = 42;
    EXPECT_EQ(42, value);
}

TEST(BthreadFutureTest, ready_callback_can_release_the_last_handle) {
    bthread::Future<std::shared_ptr<int>> last;
    std::weak_ptr<int> value;
    {
        bthread::Promise<std::shared_ptr<int>> promise;
        last = promise.get_future();
        promise.set_value(std::make_shared<int>(42));
        value = last.get();
    }
    last.on_finish([&](const std::shared_ptr<int>&) {
        last = {};
        EXPECT_FALSE(value.expired());
    });
    EXPECT_TRUE(value.expired());
}

TEST(BthreadFutureTest, clear_reuses_state_and_releases_old_value_and_callbacks) {
    bthread::Promise<std::shared_ptr<int>> promise;
    auto future = promise.get_future();
    promise.on_finish([] { ADD_FAILURE() << "cleared callback"; });
    promise.clear();
    auto first = std::make_shared<int>(1);
    std::weak_ptr<int> old = first;
    promise.set_value(std::move(first));
    ASSERT_NE(nullptr, future.get());
    EXPECT_EQ(1, *future.get());

    promise.clear();
    EXPECT_TRUE(old.expired());
    EXPECT_FALSE(future.ready());
    promise.set_value(std::make_shared<int>(2));
    ASSERT_NE(nullptr, future.get());
    EXPECT_EQ(2, *future.get());
}

TEST(BthreadFutureTest, stores_overaligned_values) {
    struct alignas(64) Value { int n; };
    std::vector<bthread::Promise<Value>> promises(16);
    for (auto& promise : promises) {
        promise.set_value(Value{42});
        auto future = promise.get_future();
        const auto& value = future.get();
        volatile uintptr_t address = reinterpret_cast<uintptr_t>(&value);
        EXPECT_EQ(0u, address % alignof(Value));
        EXPECT_EQ(42, value.n);
    }
}

TEST(BthreadFutureTest, latch_completes_on_zero_and_follows_moves) {
    bthread::CountDownLatch<> zero(0);
    ASSERT_TRUE(zero.get_future().ready());
    EXPECT_EQ(0u, zero.get_future().get());

    bthread::CountDownLatch<> original(4);
    auto future = original.get_future();
    original.count_down(2);
    bthread::CountDownLatch<> moved(std::move(original));
    zero = std::move(moved);
    EXPECT_FALSE(future.ready());
    std::thread counter([&] { zero.count_down(); });
    zero.count_down();
    counter.join();
    ASSERT_TRUE(future.ready());
    EXPECT_EQ(0u, future.get());
}

}  // namespace
