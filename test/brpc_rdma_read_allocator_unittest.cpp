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
#include <cstdlib>
#include <cstring>
#include <future>
#include <thread>
#include <vector>
#include <gflags/gflags.h>
#include <gtest/gtest.h>
#include "brpc/protocol.h"
#include "brpc/rdma/memory_allocator.h"
#include "brpc/rdma/rdma_read_allocator.h"
#include "bthread/bthread.h"
#include "bthread/countdown_event.h"
#include "butil/time.h"

namespace brpc {
namespace rdma {
namespace {

TEST(ReadTargetFutureTest, take_distinguishes_pending_from_refusal) {
    ReadTargetPromise promise;
    auto future = promise.GetFuture();
    ReadTarget target;
    EXPECT_EQ(-EAGAIN, future.Take(&target));
    promise.Reject(EAGAIN);
    EXPECT_TRUE(future.ReadyOrArm([] { ADD_FAILURE() << "Already completed"; }));
    EXPECT_EQ(-EINVAL, future.Take(nullptr));
    EXPECT_EQ(EAGAIN, future.Take(&target));
    EXPECT_EQ(-EINVAL, future.Take(&target));
}

TEST(ReadTargetFutureTest, unfinished_promise_rejects_the_request) {
    ReadTargetFuture first, second;
    {
        ReadTargetPromise promise;
        first = promise.GetFuture();
        promise = ReadTargetPromise();
        second = promise.GetFuture();
    }
    ReadTarget target;
    EXPECT_EQ(ECANCELED, first.Take(&target));
    EXPECT_EQ(ECANCELED, second.Take(&target));
}

TEST(ReadTargetFutureTest, abandoned_targets_release_once_on_the_calling_thread) {
    enum Order { CANCEL_FIRST, COMPLETE_FIRST, RACE };
    for (auto order : {CANCEL_FIRST, COMPLETE_FIRST, RACE}) {
        SCOPED_TRACE(order);
        struct State {
            std::atomic<int> cancels{0};
            std::atomic<int> releases{0};
        };
        auto state = std::make_shared<State>();
        static thread_local bool in_call = false;
        ReadTargetPromise promise([state] {
            EXPECT_TRUE(in_call);
            ++state->cancels;
        });
        auto future = promise.GetFuture();
        ReadTarget target;
        auto release = [state](void*) {
            EXPECT_TRUE(in_call);
            ++state->releases;
        };
        char storage[3];
        int blocks = order == COMPLETE_FIRST ? 3 : 1;
        for (int i = 0; i < blocks; ++i) {
            ASSERT_EQ(0, target.Append(storage + i, 1, {}, release));
        }
        bthread::CountdownEvent start;
        std::thread consumer;
        if (order == RACE) {
            consumer = std::thread([&] {
                start.wait();
                in_call = true;
                future = {};
                in_call = false;
            });
        }
        in_call = true;
        if (order == CANCEL_FIRST) {
            future = {};
            EXPECT_TRUE(promise.cancelled());
        }
        start.signal();
        promise.SetTarget(&target);
        if (order == COMPLETE_FIRST) {
            EXPECT_TRUE(future.ready());
            future = {};
        }
        in_call = false;
        if (consumer.joinable()) {
            consumer.join();
        }
        EXPECT_TRUE(target.empty());
        EXPECT_EQ(blocks, state->releases.load());
        EXPECT_EQ(promise.cancelled() ? 1 : 0, state->cancels.load());
    }
}

#if BRPC_WITH_RDMA

constexpr size_t PAGE = 64 * 1024;
using RdmaKeys = butil::IOBuf::MemoryRegistration::Rdma;

ReadTargetPoolOptions Options(size_t arena_pages) {
    ReadTargetPoolOptions cfg;
    cfg.page_size = PAGE;
    cfg.arena_count = 1;
    cfg.arena_size = arena_pages * PAGE;
    cfg.register_memory = [](void*, size_t, RdmaKeys* keys) {
        *keys = {0, 0}; // Both explicit keys may be zero.
        return 0;
    };
    cfg.deregister_memory = [](void*) { return 0; };
    return cfg;
}

template <typename Predicate>
bool WaitUntil(Predicate condition) {
    int64_t deadline = butil::monotonic_time_ms() + 5000;
    while (!condition()) {
        if (butil::monotonic_time_ms() >= deadline) {
            return false;
        }
        bthread_usleep(100);
    }
    return true;
}

int AwaitTarget(ReadTargetFuture future, ReadTarget* target) {
    return WaitUntil([&] { return future.ready(); }) ? future.Take(target) : ETIMEDOUT;
}

TEST(ReadTargetAllocatorTest, both_pools_honor_the_exact_body_limit) {
    GFLAGS_NAMESPACE::FlagSaver flags;
    FLAGS_max_body_size = UINT64_MAX;
    EXPECT_EQ(static_cast<uint32_t>(INT32_MAX), MaxReadAttachmentSize(UINT64_MAX));
    for (size_t limit : {size_t{0}, 2 * PAGE + 1}) {
        SCOPED_TRACE(limit);
        FLAGS_max_body_size = limit;
        auto cfg = Options(1);
        cfg.arena_size = 0;
        if (limit == 0) {
            cfg.memory_backend.allocate = [](size_t) -> void* {
                ADD_FAILURE() << "A disabled pool allocated memory";
                return nullptr;
            };
            cfg.memory_backend.free = free;
        }
        std::shared_ptr<BuddyReadTargetAllocator> buddy;
        ASSERT_EQ(0, BuddyReadTargetAllocator::Create(cfg, &buddy));
        std::shared_ptr<ReadTargetAllocator> pools[] = {buddy, NewContiguousReadTargetAllocator(cfg)};
        for (auto& pool : pools) {
            ASSERT_TRUE(pool);
            EXPECT_EQ(limit, pool->MaxReadSize());
            ReadTarget target;
            EXPECT_EQ(EMSGSIZE, pool->Allocate(limit + 1, 0).Take(&target));
            if (limit != 0) {
                ASSERT_EQ(0, pool->Allocate(limit, 0).Take(&target));
                EXPECT_EQ(limit, target.size());
            }
        }
    }
}

TEST(ReadTargetAllocatorTest, contiguous_pool_reuses_registered_pages_without_growing) {
    auto cfg = Options(4);
    unsigned registrations = 0;
    cfg.register_memory = [&](void*, size_t size, RdmaKeys* keys) {
        EXPECT_EQ(4 * PAGE, size);
        ++registrations;
        *keys = {17, 0};
        return 0;
    };
    auto pool = NewContiguousReadTargetAllocator(cfg);
    ASSERT_TRUE(pool);
    EXPECT_EQ(4 * PAGE, pool->MaxReadSize());
    ReadTarget pages[4];
    for (auto& page : pages) {
        ASSERT_EQ(0, pool->Allocate(PAGE - 1, 0).Take(&page));
        ASSERT_EQ(1u, page.backing_block_num());
        EXPECT_EQ(PAGE - 1, page.size());
        EXPECT_EQ(17u, page.SegmentAt(0).lkey);
        butil::StringPiece block;
        uint32_t rkey;
        ASSERT_TRUE(page.backing_block_with_rkey(0, &block, &rkey));
        EXPECT_EQ(0u, rkey);
    }
    ReadTarget out;
    EXPECT_EQ(EAGAIN, pool->Allocate(1, 0).Take(&out));
    pages[0].clear();
    pages[2].clear();
    EXPECT_EQ(EAGAIN, pool->Allocate(2 * PAGE, 0).Take(&out));
    pages[1].clear();
    pages[3].clear();
    ASSERT_EQ(0, pool->Allocate(4 * PAGE, 0).Take(&out));
    ASSERT_EQ(1u, out.backing_block_num());
    ReadTarget oversized;
    EXPECT_EQ(EMSGSIZE, pool->Allocate(4 * PAGE + 1, 0).Take(&oversized));
    EXPECT_TRUE(oversized.empty());
    EXPECT_EQ(1u, registrations);
}

TEST(ReadTargetAllocatorTest, concurrent_contiguous_allocations_and_returns) {
    auto cfg = Options(16);
    cfg.arena_count = 2;
    auto pool = detail::CreateFixedBlockPool(cfg);
    ASSERT_TRUE(pool);
    // Leave half the pool free so lock contention alone cannot fail Allocate.
    MemoryBlock pages[16];
    for (auto& page : pages) {
        ASSERT_EQ(0, pool->Allocate(PAGE, &page));
    }
    std::promise<void> start;
    auto ready = start.get_future().share();
    std::thread threads[4];
    for (size_t i = 0; i < arraysize(threads); ++i) {
        threads[i] = std::thread([&, i] {
            ready.wait();
            for (size_t j = i; j < arraysize(pages); j += arraysize(threads)) {
                pool->Deallocate(pages[j].data, pages[j].size);
            }
            for (int j = 0; j < 64; ++j) {
                MemoryBlock page;
                ASSERT_EQ(0, pool->Allocate(PAGE, &page));
                pool->Deallocate(page.data, page.size);
            }
        });
    }
    start.set_value();
    for (auto& t : threads) {
        t.join();
    }
    MemoryBlock arenas[2];
    for (auto& arena : arenas) {
        ASSERT_EQ(0, pool->Allocate(cfg.arena_size, &arena));
    }
    EXPECT_NE(arenas[0].data, arenas[1].data);
    for (auto& arena : arenas) {
        pool->Deallocate(arena.data, arena.size);
    }
}

TEST(ReadTargetAllocatorTest, fragmented_pages_return_independently_and_outlive_the_pool) {
    auto cfg = Options(8);
    int deregistrations = 0;
    cfg.deregister_memory = [&](void*) { ++deregistrations; return 0; };
    std::shared_ptr<BuddyReadTargetAllocator> pool;
    ASSERT_EQ(0, BuddyReadTargetAllocator::Create(cfg, &pool));
    ReadTarget pages[8];
    for (auto& page : pages) {
        ASSERT_EQ(0, pool->Allocate(PAGE, 0).Take(&page));
    }
    for (size_t i = 0; i < arraysize(pages); i += 2) {
        pages[i].clear();
    }
    ReadTarget fragmented;
    ASSERT_EQ(0, pool->Allocate(4 * PAGE, 0).Take(&fragmented));
    ASSERT_EQ(4u, fragmented.backing_block_num());
    for (size_t i = 0; i < fragmented.backing_block_num(); ++i) {
        auto block = fragmented.backing_block(i);
        EXPECT_EQ(0u, reinterpret_cast<uintptr_t>(block.data()) % PAGE);
        EXPECT_EQ(PAGE, block.size());
    }

    // Reuse the first span while the rest still belong to the attachment.
    const void* first = fragmented.fetch1();
    fragmented.pop_front(PAGE);
    ReadTarget reused;
    ASSERT_EQ(0, pool->Allocate(PAGE, 0).Take(&reused));
    EXPECT_EQ(first, reused.fetch1());
    for (auto& page : pages) {
        page.clear();
    }
    reused.clear();
    pool.reset();
    EXPECT_EQ(0, deregistrations);
    fragmented.clear();
    EXPECT_EQ(1, deregistrations);
}

TEST(ReadTargetAllocatorTest, cancelled_waiters_handoff_free_pages_to_successors) {
    std::shared_ptr<BuddyReadTargetAllocator> pool;
    ASSERT_EQ(0, BuddyReadTargetAllocator::Create(Options(4), &pool));
    ReadTarget held, out;
    ASSERT_EQ(0, pool->Allocate(2 * PAGE, 0).Take(&held));
    auto head = pool->Allocate(4 * PAGE, 0);
    auto middle = pool->Allocate(2 * PAGE, 0);
    auto tail = pool->Allocate(PAGE, 0);
    ASSERT_FALSE(middle.ready());
    head = {};
    ASSERT_TRUE(WaitUntil([&] { return middle.ready(); }));
    EXPECT_FALSE(tail.ready());
    middle = {};  // Abandon the grant and let the next waiter use its pages.
    ASSERT_EQ(0, AwaitTarget(std::move(tail), &out));
    EXPECT_EQ(PAGE, out.size());
}

TEST(ReadTargetAllocatorTest, growth_serves_queue_after_cancellation_and_stops_at_limit) {
    auto cfg = Options(2);
    cfg.max_arena_count = 2;
    struct Gate {
        std::atomic<bool> pause{false};
        bthread::CountdownEvent entered, resume;
    };
    auto gate = std::make_shared<Gate>();
    cfg.register_memory = [gate](void*, size_t, RdmaKeys* keys) {
        *keys = {7, 8};
        if (gate->pause.exchange(false)) {
            gate->entered.signal();
            return gate->resume.timed_wait(butil::seconds_from_now(5));
        }
        return 0;
    };
    std::shared_ptr<BuddyReadTargetAllocator> pool;
    ASSERT_EQ(0, BuddyReadTargetAllocator::Create(cfg, &pool));
    ReadTarget initial, grown, reused;
    ASSERT_EQ(0, pool->Allocate(2 * PAGE, 0).Take(&initial));
    gate->pause = true;
    auto cancelled = pool->Allocate(PAGE, 0);
    ASSERT_EQ(0, gate->entered.timed_wait(butil::seconds_from_now(5)));
    auto next = pool->Allocate(2 * PAGE, 0);
    cancelled = {};
    gate->resume.signal();
    ASSERT_EQ(0, AwaitTarget(std::move(next), &grown));
    EXPECT_EQ(2 * PAGE, grown.size());

    auto pending = pool->Allocate(PAGE, 0);
    EXPECT_FALSE(pending.ready());
    initial.clear();
    ASSERT_EQ(0, AwaitTarget(std::move(pending), &reused));
}

TEST(ReadTargetAllocatorTest, failed_growth_serves_resident_waiters_and_allows_retry) {
    auto cfg = Options(1);
    cfg.max_arena_count = 2;
    struct Registrations {
        unsigned attempts{0};
        bthread::CountdownEvent first_failure;
        std::atomic<bool> allow_growth{false};
    };
    auto reg = std::make_shared<Registrations>();
    cfg.register_memory = [reg](void* base, size_t, RdmaKeys* keys) {
        uint32_t key = ++reg->attempts;
        if (key > 1 && !reg->allow_growth) {
            if (key == 2) {
                reg->first_failure.signal();
            }
            return ENOMEM;
        }
        *keys = {key, key + 100};
        std::memcpy(base, &key, sizeof(key));
        return 0;
    };
    std::shared_ptr<BuddyReadTargetAllocator> pool;
    ASSERT_EQ(0, BuddyReadTargetAllocator::Create(cfg, &pool));
    ReadTarget target;
    ASSERT_EQ(0, pool->Allocate(PAGE, 0).Take(&target));
    auto pending = pool->Allocate(PAGE, 0);
    ASSERT_EQ(0, reg->first_failure.timed_wait(butil::seconds_from_now(5)));
    target.clear();
    ASSERT_EQ(0, AwaitTarget(std::move(pending), &target));
    target.clear();

    // A single resident page cannot satisfy this request even after a return.
    EXPECT_EQ(2 * PAGE, pool->MaxReadSize());
    EXPECT_EQ(EMSGSIZE, pool->Allocate(2 * PAGE + 1, 0).Take(&target));
    EXPECT_EQ(ENOMEM, AwaitTarget(pool->Allocate(2 * PAGE, 0), &target));
    reg->allow_growth = true;
    ASSERT_EQ(0, AwaitTarget(pool->Allocate(2 * PAGE, 0), &target));
    EXPECT_EQ(2 * PAGE, target.size());
    for (size_t i = 0; i < target.backing_block_num(); ++i) {
        auto segment = target.SegmentAt(i);
        ASSERT_NE(nullptr, segment.data);
        uint32_t key;
        std::memcpy(&key, segment.data, sizeof(key));
        EXPECT_EQ(key, segment.lkey);
        butil::StringPiece bytes;
        uint32_t rkey;
        ASSERT_TRUE(target.backing_block_with_rkey(i, &bytes, &rkey));
        EXPECT_EQ(key + 100, rkey);
    }
}

TEST(ReadTargetAllocatorTest, failed_resident_deregistration_retries_after_pool_destruction) {
    struct State {
        void* base{nullptr};
        std::atomic<unsigned> attempts{0};
        std::atomic<bool> unregistered{false};
        bthread::CountdownEvent retry_entered;
        bthread::CountdownEvent allow_retry;
        bthread::CountdownEvent completed;
    };
    auto state = std::make_shared<State>();
    auto cfg = Options(2);
    cfg.page_size = 3 * 4096;
    cfg.arena_size = 2 * cfg.page_size;
    auto buffer = std::make_shared<std::vector<char>>();
    std::weak_ptr<std::vector<char>> backend_storage = buffer;
    cfg.memory_backend.allocate = [buffer](size_t bytes) {
        buffer->resize(bytes + 1);
        return buffer->data() + 1;
    };
    cfg.memory_backend.free = [state, buffer](void* base) {
        EXPECT_EQ(buffer->data() + 1, base);
        EXPECT_TRUE(state->unregistered.load());
        state->completed.signal();
    };
    cfg.register_memory = [state](void* base, size_t, RdmaKeys* keys) {
        state->base = base;
        *keys = {17, 18};
        return 0;
    };
    cfg.deregister_memory = [state](void* base) {
        EXPECT_EQ(state->base, base);
        if (++state->attempts == 1) {
            return EBUSY;
        }
        state->retry_entered.signal();
        EXPECT_EQ(0, state->allow_retry.timed_wait(butil::seconds_from_now(5)));
        EXPECT_EQ('p', *static_cast<char*>(base));
        state->unregistered = true;
        return 0;
    };
    std::shared_ptr<BuddyReadTargetAllocator> allocator;
    ASSERT_EQ(0, BuddyReadTargetAllocator::Create(cfg, &allocator));
    auto aligned = static_cast<char*>(state->base);
    EXPECT_EQ(0u, reinterpret_cast<uintptr_t>(aligned) % cfg.page_size);
    EXPECT_GT(aligned, buffer->data() + 1);
    EXPECT_LE(aligned + cfg.arena_size, buffer->data() + buffer->size());
    cfg.memory_backend = {};
    buffer.reset();
    ReadTarget held;
    ASSERT_EQ(0, allocator->Allocate(cfg.page_size, 0).Take(&held));
    ASSERT_EQ(state->base, held.fetch1());
    *static_cast<char*>(state->base) = 'p';
    allocator.reset();
    EXPECT_EQ(0u, state->attempts.load());
    held.clear();
    ASSERT_EQ(0, state->retry_entered.timed_wait(butil::seconds_from_now(5)));
    EXPECT_FALSE(backend_storage.expired());
    state->allow_retry.signal();
    ASSERT_EQ(0, state->completed.timed_wait(butil::seconds_from_now(5)));
    EXPECT_EQ(2u, state->attempts.load());
}

TEST(ReadTargetAllocatorTest, failed_initial_registration_releases_backend_storage_once) {
    auto cfg = Options(1);
    std::vector<char> buffer;
    cfg.memory_backend.allocate = [&](size_t bytes) -> void* {
        buffer.resize(bytes + 1);
        return buffer.data() + 1;
    };
    unsigned frees = 0;
    cfg.memory_backend.free = [&](void* base) {
        EXPECT_EQ(buffer.data() + 1, base);
        ++frees;
    };
    cfg.register_memory = [](void*, size_t, RdmaKeys*) { return ENOMEM; };
    cfg.deregister_memory = [](void*) {
        ADD_FAILURE() << "Registration failed";
        return EINVAL;
    };
    std::shared_ptr<BuddyReadTargetAllocator> out;
    EXPECT_EQ(ENOMEM, BuddyReadTargetAllocator::Create(cfg, &out));
    EXPECT_EQ(nullptr, out);
    EXPECT_EQ(1u, frees);
}

TEST(ReadTargetAllocatorTest, rejects_invalid_options) {
    auto cfg = Options(8);
    cfg.arena_size -= 1;
    std::shared_ptr<BuddyReadTargetAllocator> out;
    EXPECT_EQ(EINVAL, BuddyReadTargetAllocator::Create(cfg, &out));
    cfg = Options(8);
    cfg.register_memory = nullptr;
    EXPECT_EQ(EINVAL, BuddyReadTargetAllocator::Create(cfg, &out));
    cfg = Options(8);
    cfg.memory_backend.allocate = std::malloc;
    EXPECT_EQ(EINVAL, BuddyReadTargetAllocator::Create(cfg, &out));
    cfg.memory_backend.allocate = nullptr;
    cfg.memory_backend.free = std::free;
    EXPECT_EQ(EINVAL, BuddyReadTargetAllocator::Create(cfg, &out));
    cfg = Options(8);
    cfg.arena_count = 3;
    cfg.max_arena_count = 2;
    EXPECT_EQ(EINVAL, BuddyReadTargetAllocator::Create(cfg, &out));
    cfg.arena_count = 1;
    cfg.max_arena_count = SIZE_MAX;
    EXPECT_EQ(EINVAL, BuddyReadTargetAllocator::Create(cfg, &out));
}

#endif  // BRPC_WITH_RDMA

}  // namespace
}  // namespace rdma
}  // namespace brpc
