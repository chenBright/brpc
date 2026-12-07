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

#ifndef BRPC_RDMA_RDMA_READ_ALLOCATOR_H
#define BRPC_RDMA_RDMA_READ_ALLOCATOR_H

#if BRPC_WITH_RDMA

#include <list>
#include <memory>
#include <mutex>
#include <vector>
#include "brpc/rdma/memory_allocator.h"
#include "butil/iobuf.h"
#include "butil/synchronization/lock.h"

namespace brpc {
namespace rdma {

class BuddyArena;
struct RegisteredRegion;

// Limit an attachment to the RPC body limit, the wire representation and
// the capacity available for one allocation.
uint32_t MaxReadAttachmentSize(uint64_t capacity);

class BuddyReadTargetAllocator final
    : public ReadTargetAllocator
    , public std::enable_shared_from_this<BuddyReadTargetAllocator> {
public:
    // Register the initial pool using options.memory_backend (host by default).
    // With the default registration hooks, initialize RDMA before calling Create.
    static int Create(const ReadTargetPoolOptions& options,
                      std::shared_ptr<BuddyReadTargetAllocator>* out);
    ~BuddyReadTargetAllocator() override;

    uint64_t MaxReadSize() const override { return _max_read_size; }
    ReadTargetFuture Allocate(size_t bytes, uint64_t affinity) override;

private:
    struct Span;
    struct Request;
    class GrowthWakeup;

    explicit BuddyReadTargetAllocator(ReadTargetPoolOptions options);

    int AddRegion(size_t count);
    int StartGrowth();
    void Grow();
    void GrowthFailed(int error);
    int BuildTarget(size_t bytes, uint64_t affinity, uint32_t pages,
                    std::unique_lock<butil::Mutex>* lock, ReadTarget* out);
    size_t TakePages(uint32_t pages, uint64_t affinity, size_t capacity, Span* spans);
    void Release(Span span);
    // A successful caller runs Serve() on its own thread after releasing _mutex.
    bool TryClaimServeLocked();
    void Serve();
    void Remove(Request* request);

    const ReadTargetPoolOptions _options;
    const uint32_t _max_read_size;
    // Protects the arenas, free lists, unreserved pages and wait queue.
    butil::Mutex _mutex;
    std::vector<std::shared_ptr<RegisteredRegion>> _regions;
    std::vector<std::unique_ptr<BuddyArena>> _arenas;
    std::list<std::shared_ptr<Request>> _queue;
    uint64_t _queued_pages{0};
    size_t _available{0};
    bool _serving{false};  // Set from the claim until Serve() stops, under _mutex.
    bool _growing{false};
    std::shared_ptr<GrowthWakeup> _growth_wakeup;
};

// The process-wide READ source pool registers its initial arenas on first use and
// grows in the background when no arena has a large enough contiguous block.
std::shared_ptr<RegisteredBlockProvider> GetDefaultReadSourceBlockProvider();

namespace detail {
std::shared_ptr<RegisteredBlockProvider> CreateFixedBlockPool(
        const ReadTargetPoolOptions& options);
}  // namespace detail

struct ReceiveAllocatorConfig {
    std::shared_ptr<ReadTargetAllocator> allocator;
    uint32_t max_bytes{0};
};

// The first successful call selects the process-wide receive allocator.
// Initialize outside the CQ poller. Pass nullptr to prepare it at startup.
int GetReceiveAllocator(ReceiveAllocatorConfig* out);

}  // namespace rdma
}  // namespace brpc

#endif  // BRPC_WITH_RDMA
#endif  // BRPC_RDMA_RDMA_READ_ALLOCATOR_H
