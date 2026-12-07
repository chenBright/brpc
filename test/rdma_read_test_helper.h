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

#ifndef BRPC_TEST_RDMA_READ_TEST_HELPER_H
#define BRPC_TEST_RDMA_READ_TEST_HELPER_H

#include <cstring>
#include <vector>
#include <gflags/gflags.h>
#include <gtest/gtest.h>
#if BRPC_WITH_RDMA
#include <atomic>
#include <cstddef>
#include <mutex>
#include <infiniband/verbs.h>
#include "brpc/rdma/rdma_read_allocator.h"
#include "bthread/countdown_event.h"
#include "butil/containers/optional.h"
#endif

namespace brpc {
namespace rdma_test {

inline void InitRdmaTest(int argc, char** argv) {
    // Abseil-backed GoogleTest may discard unknown --name=value options.
    // Give gflags its own argv, including brpc options following an explicit --.
    std::vector<char*> brpc_args{argv[0]};
    for (int i = 1; i < argc; ++i) {
        if (strncmp(argv[i], "--gtest_", 8) != 0 && strcmp(argv[i], "--") != 0) {
            brpc_args.push_back(argv[i]);
        }
    }
    int brpc_argc = static_cast<int>(brpc_args.size());
    brpc_args.push_back(nullptr);
    char** brpc_argv = brpc_args.data();
    GFLAGS_NAMESPACE::ParseCommandLineFlags(&brpc_argc, &brpc_argv, true);
    testing::InitGoogleTest(&argc, argv);
}

#if BRPC_WITH_RDMA
inline std::shared_ptr<rdma::BuddyReadTargetAllocator> CreateReadTargetPool(size_t pages) {
    rdma::ReadTargetPoolOptions options;
    options.page_size = options.arena_size = 4096;
    options.arena_count = pages;
    options.register_memory = [](void*, size_t, butil::IOBuf::MemoryRegistration::Rdma* keys) {
        *keys = {9, 10};
        return 0;
    };
    options.deregister_memory = [](void*) { return 0; };
    std::shared_ptr<rdma::BuddyReadTargetAllocator> pool;
    EXPECT_EQ(0, rdma::BuddyReadTargetAllocator::Create(options, &pool));
    return pool;
}

// This test allocator serves one connection. The test supplies registered
// memory to Grant after the RPC has reached the receiver.
class DeferredReadAllocator : public rdma::ReadTargetAllocator,
                              public std::enable_shared_from_this<DeferredReadAllocator> {
public:
    rdma::ReadTargetFuture Allocate(size_t bytes, uint64_t) override {
        std::unique_lock<std::mutex> lock(_mutex);
        EXPECT_FALSE(_promise.has_value());
        _size = bytes;
        std::weak_ptr<DeferredReadAllocator> pool = shared_from_this();
        _promise.emplace([pool] {
            if (auto self = pool.lock()) {
                self->cancelled.signal();
            }
        });
        auto future = _promise->GetFuture();
        lock.unlock();
        queued.signal();
        return future;
    }

    void Grant(rdma::ReadTarget* target) {
        std::unique_lock<std::mutex> lock(_mutex);
        ASSERT_TRUE(_promise.has_value());
        ASSERT_EQ(_size, target->size());
        auto promise = std::move(*_promise);
        _promise.reset();
        lock.unlock();
        promise.SetTarget(target);
    }

    bthread::CountdownEvent queued, cancelled;

private:
    std::mutex _mutex;
    size_t _size{0};
    butil::optional<rdma::ReadTargetPromise> _promise;
};

class RejectingBlockProvider : public rdma::RegisteredBlockProvider {
public:
    int Allocate(size_t, rdma::MemoryBlock*) override {
        ++attempts;
        return EAGAIN;
    }
    void Deallocate(void*, size_t) override { ADD_FAILURE(); }
    std::atomic<int> attempts{0};
};

inline std::atomic<size_t>& RequestedReadBytes() {
    static std::atomic<size_t> bytes{0};
    return bytes;
}

// Install once before the first RPC. Count at submission so the request handler
// can sample its direction before a response posts any READ work requests.
inline void ObserveReadWorkRequests(ibv_context* context) {
    static auto post_send = context->ops.post_send;
    context->ops.post_send = [](ibv_qp* qp, ibv_send_wr* wr, ibv_send_wr** bad) {
        size_t bytes = 0;
        for (auto current = wr; current != nullptr; current = current->next) {
            if (current->opcode == IBV_WR_RDMA_READ) {
                for (int i = 0; i < current->num_sge; ++i) {
                    bytes += current->sg_list[i].length;
                }
            }
        }
        if (bytes != 0) {
            RequestedReadBytes().fetch_add(bytes, std::memory_order_relaxed);
        }
        return post_send(qp, wr, bad);
    };
}
#endif  // BRPC_WITH_RDMA

}  // namespace rdma_test
}  // namespace brpc

#endif  // BRPC_TEST_RDMA_READ_TEST_HELPER_H
