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

#ifndef BRPC_RDMA_MEMORY_ALLOCATOR_H
#define BRPC_RDMA_MEMORY_ALLOCATOR_H

#include <cerrno>
#include <functional>
#include <memory>
#include <utility>
#include "brpc/rdma/rdma_read_memory_backend.h"
#include "butil/iobuf.h"

namespace brpc {
namespace rdma {

// A contiguous allocation registered in the connection's protection domain.
// The local key can be zero. REMOTE_READ also grants use of the remote key.
struct MemoryBlock {
    void* data{nullptr};
    size_t size{0};
    butil::IOBuf::MemoryRegistration::Rdma keys{};
    butil::IOBuf::RdmaAccess access{butil::IOBuf::RdmaAccess::LOCAL_ONLY};
};

// Supplies one contiguous, registered block per synchronous allocation.
// Remotely readable blocks can back outgoing READ attachments. On receive,
// MakeSyncReadTargetAllocator wraps each block as a single-segment target.
// Allocate and Deallocate may be called concurrently.
class RegisteredBlockProvider {
public:
    virtual ~RegisteredBlockProvider() = default;
    // Return zero with at least size writable bytes. The registration must
    // cover the entire returned block. Return a positive errno on failure.
    virtual int Allocate(size_t size, MemoryBlock* out) = 0;
    // Called with the address and actual capacity returned by Allocate after
    // the last use. The final block reference may call this directly on a CQ thread.
    virtual void Deallocate(void* data, size_t size) = 0;
};

// A writable Host READ target. Append one exclusive extent per segment using
// keys from the connection's protection domain. On success the last IOBuf
// reference calls deleter on the releasing thread, which may be a CQ thread.
// On failure the caller still owns the extent.
class ReadTarget : public butil::IOBuf {
public:
    ReadTarget() = default;
    ReadTarget(const ReadTarget&) = default;
    ReadTarget& operator=(const ReadTarget&) = default;
    ReadTarget(ReadTarget&& other) noexcept { swap(other); }
    ReadTarget& operator=(ReadTarget&& other) noexcept {
        ReadTarget incoming(std::move(other));
        swap(incoming);
        return *this;
    }

    int Append(void* data, size_t length, MemoryRegistration::Rdma keys,
               butil::UserDataDeleter deleter, RdmaAccess access);
    int Append(void* data, size_t length, MemoryRegistration::Rdma keys,
               butil::UserDataDeleter deleter) {
        return Append(data, length, keys, std::move(deleter), RdmaAccess::LOCAL_ONLY);
    }

    struct Segment {
        void* data;
        uint32_t length;
        uint32_t lkey;
    };
    // Returns an empty segment for an invalid index or a block without an lkey.
    Segment SegmentAt(size_t i) const;
};

class RqConnection;

// Single-consumer result. Immediate success and refusal store their result inline.
// Abandonment calls on_cancel inline if cancellation wins, or drops an
// unclaimed ready target inline. Release any locks these callbacks may acquire.
// A default-constructed, moved-from or consumed future is empty.
class ReadTargetFuture {
public:
    ReadTargetFuture() = default;
    ReadTargetFuture(ReadTargetFuture&& other) noexcept;
    ReadTargetFuture& operator=(ReadTargetFuture&& other) noexcept;
    ~ReadTargetFuture();

    static ReadTargetFuture Ready(ReadTarget* target);  // Takes *target.
    static ReadTargetFuture Rejected(int error);       // Positive errno.
    bool ready() const;
    // Consume a ready result into an empty out. Return 0 on success or a
    // positive errno on refusal. Return -EAGAIN while pending, or -EINVAL
    // for an empty future, null out or nonempty out. These leave the result intact.
    int Take(ReadTarget* out);

private:
friend class ReadTargetPromise;
friend class RqConnection;

    void Abandon() { *this = {}; }
    // If pending, the completing thread calls wake to signal the original CQ.
    bool ReadyOrArm(const std::function<void()>& wake);
    bool valid() const { return _error >= 0 || _state != nullptr; }

    struct State;
    int _error{-EINVAL};
    ReadTarget _target;
    std::shared_ptr<State> _state;
};

// Move-only, single-producer handle. The allocator grants one producer ownership
// to call SetTarget or Reject once. SetTarget takes *target even after cancellation.
// An unfinished promise rejects with ECANCELED on destruction. Before completing
// or destroying it, release locks its callbacks or target deleter may acquire.
class ReadTargetPromise {
public:
    ReadTargetPromise() : ReadTargetPromise(nullptr) {}
    explicit ReadTargetPromise(std::function<void()> on_cancel);
    ReadTargetPromise(ReadTargetPromise&&) noexcept = default;
    ReadTargetPromise& operator=(ReadTargetPromise&& other) noexcept;
    ~ReadTargetPromise();

    // Call once. on_cancel runs once if the consumer goes away before completion.
    // It may run after cancelled() first returns true.
    ReadTargetFuture GetFuture();
    void SetTarget(ReadTarget* target);
    void Reject(int error);
    bool cancelled() const;

private:
    void Complete(int error, ReadTarget target);
    void BreakIfPending();

    std::shared_ptr<ReadTargetFuture::State> _state;
};

// Supplies the full destination for one incoming READ. It may contain multiple
// segments and can be delivered immediately or when memory becomes available.
class ReadTargetAllocator {
public:
    virtual ~ReadTargetAllocator() = default;
    // Defaults to the largest attachment allowed by --max_body_size and the
    // RPC format. Override to advertise a smaller physical allocation limit.
    virtual uint64_t MaxReadSize() const;
    // Called once per admitted frame on its CQ. Return promptly. Deliver
    // exactly bytes of writable, registered memory or reject with a positive
    // errno. For queued requests retain a promise and return its future.
    virtual ReadTargetFuture Allocate(size_t bytes, uint64_t affinity) = 0;
};

struct ReadTargetPoolOptions {
    size_t page_size{64 * 1024};
    // Zero sizes the arena for --max_body_size, rounded up to a buddy order.
    // An explicit size must contain a power-of-two number of pages.
    size_t arena_size{0};
    size_t arena_count{4};

    ReadTargetMemoryBackend memory_backend;

    // Optional paired registration hooks. Both keys must belong to the
    // connection's protection domain. Return zero on success or an errno value.
    std::function<int(void*, size_t, butil::IOBuf::MemoryRegistration::Rdma*)> register_memory;
    // Deregistration can be retried asynchronously after the pool is destroyed.
    std::function<int(void*)> deregister_memory;

    // Upper bound for growable pools. Zero keeps the initial capacity.
    // NewContiguousReadTargetAllocator always uses a fixed arena_count.
    size_t max_arena_count{0};
};

// Install the process-wide Host READ target allocator before starting an RDMA
// server or private-RQ channel. The handshake caps MaxReadSize() at the RPC limit.
int SetReadTargetAllocator(std::shared_ptr<ReadTargetAllocator> allocator);

// Adapt a registered block provider for SetReadTargetAllocator. The CQ calls
// Allocate directly. A positive errno rejects that READ with the same error.
// A negative return code or an invalid block rejects it with EINVAL.
std::shared_ptr<ReadTargetAllocator> MakeSyncReadTargetAllocator(
        std::shared_ptr<RegisteredBlockProvider> provider);

// Pre-register a fixed-capacity pool that supplies one contiguous block per
// incoming READ. Its advertised limit fits both --max_body_size and one arena.
// Allocate rejects with EAGAIN when no block fits and EMSGSIZE above the
// advertised limit. Returns nullptr with errno set if pool creation fails.
std::shared_ptr<ReadTargetAllocator> NewContiguousReadTargetAllocator(
        const ReadTargetPoolOptions& options);

// Synchronously register the default READ source pool's initial arenas. Call after
// RDMA initialization and before serving traffic to move this cost out of the
// first allocation. Repeated calls return the same initialization result.
// Returns 0 on success or when the pool is disabled, ENODEV before RDMA
// initialization, ENOTSUP in a build without RDMA, or the pool creation error.
int WarmUpDefaultReadSourcePool();

// Write outgoing attachments in contiguous blocks from the provider or the
// default READ source pool. The first write allocates a block. Overflow starts
// a new one. A pool miss switches this appender to ordinary IOBuf blocks.
butil::IOBufAppender MakeReadSourceAppender(
        size_t block_size, std::shared_ptr<RegisteredBlockProvider> provider);
inline butil::IOBufAppender MakeReadSourceAppender(size_t block_size) {
    return MakeReadSourceAppender(block_size, nullptr);
}
inline butil::IOBufAppender MakeReadSourceAppender() {
    return MakeReadSourceAppender(1024 * 1024);
}

}  // namespace rdma
}  // namespace brpc

#endif  // BRPC_RDMA_MEMORY_ALLOCATOR_H
