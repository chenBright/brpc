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

#include "brpc/rdma/memory_allocator.h"

#include <algorithm>
#include <cerrno>
#include <mutex>
#include <utility>
#include "bthread/future.h"
#include "bthread/mutex.h"
#include "butil/logging.h"
#if BRPC_WITH_RDMA
#include "brpc/rdma/rdma_helper.h"
#include "brpc/rdma/rdma_read_allocator.h"
#endif

namespace brpc {
namespace rdma {

int ReadTarget::Append(void* data, size_t length, MemoryRegistration::Rdma keys,
                       butil::UserDataDeleter deleter, RdmaAccess access) {
    if (!data || !length || length > MAX_USER_DATA_SIZE ||
        length - 1 > UINTPTR_MAX - reinterpret_cast<uintptr_t>(data)) {
        return EINVAL;
    }
    if (append_user_data_with_rdma_keys(data, length, std::move(deleter), keys, access) != 0) {
        return ENOMEM;
    }
    // A SEND of a source block or forwarded target returns it at batch completion.
    _back_ref().block->flags |= butil::IOBUF_BLOCK_FLAGS_RDMA_RESERVED;
    return 0;
}

ReadTarget::Segment ReadTarget::SegmentAt(size_t i) const {
    if (i >= backing_block_num()) {
        return {};
    }
    auto& ref = _ref_at(i);
    if (!(ref.block->flags & butil::IOBUF_BLOCK_FLAGS_LKEY) || !ref.block->data ||
        !ref.length || static_cast<uint64_t>(ref.offset) + ref.length - 1 >
            UINTPTR_MAX - reinterpret_cast<uintptr_t>(ref.block->data)) {
        return {};
    }
    return {ref.block->data + ref.offset, ref.length, ref.block->ext()->rdma.lkey};
}

struct ReadTargetFuture::State {
    struct Result {
        int error;
        ReadTarget target;
    };

    explicit State(std::function<void()> cancel) : on_cancel(std::move(cancel)) {}

    // Only the two RDMA handles can access the result. Completing it under the
    // lock lets the CQ take the target without entering a butex wait. The CQ
    // callback and page deleters run after the lock is released.
    bthread::Mutex mutex;
    bthread::Promise<Result> result;
    std::function<void()> on_cancel;
    std::function<void()> wake;
    bool cancelled{false};
    bool future_issued{false};
};

ReadTargetFuture::ReadTargetFuture(ReadTargetFuture&& other) noexcept
    : _error(std::exchange(other._error, -EINVAL)), _target(std::move(other._target)),
      _state(std::move(other._state)) {}

ReadTargetFuture& ReadTargetFuture::operator=(ReadTargetFuture&& other) noexcept {
    if (this != &other) {
        ReadTargetFuture old(std::move(*this));
        _error = std::exchange(other._error, -EINVAL);
        _target = std::move(other._target);
        _state = std::move(other._state);
    }
    return *this;
}

ReadTargetFuture::~ReadTargetFuture() {
    auto state = std::move(_state);
    if (!state) {
        return;
    }
    std::function<void()> cancel, discarded_wake;
    ReadTarget discarded_target;
    {
        std::lock_guard<bthread::Mutex> lock(state->mutex);
        if (state->result.ready()) {
            discarded_target.swap(state->result.get_future().get().target);
        } else {
            state->cancelled = true;
            state->result.set_value(State::Result{ECANCELED, {}});
            cancel.swap(state->on_cancel);
            discarded_wake.swap(state->wake);
        }
    }
    if (cancel) {
        cancel();
    }
}

ReadTargetFuture ReadTargetFuture::Ready(ReadTarget* target) {
    ReadTargetFuture future;
    future._error = 0;
    future._target.swap(*target);
    return future;
}

ReadTargetFuture ReadTargetFuture::Rejected(int error) {
    CHECK_GT(error, 0);
    ReadTargetFuture future;
    future._error = error;
    return future;
}

bool ReadTargetFuture::ready() const {
    return _error >= 0 || (_state && _state->result.ready());
}

bool ReadTargetFuture::ReadyOrArm(const std::function<void()>& wake) {
    if (!_state) {
        return _error >= 0;
    }
    std::lock_guard<bthread::Mutex> lock(_state->mutex);
    if (_state->result.ready()) {
        return true;
    }
    if (!_state->wake) {
        _state->wake = wake;
    }
    return false;
}

int ReadTargetFuture::Take(ReadTarget* out) {
    if (!out || !out->empty()) {
        return -EINVAL;
    }
    if (_state) {
        if (!_state->result.ready()) {
            return -EAGAIN;
        }
        auto state = std::move(_state);
        std::lock_guard<bthread::Mutex> lock(state->mutex);
        auto& result = state->result.get_future().get();
        out->swap(result.target);
        return result.error;
    }
    int rc = std::exchange(_error, -EINVAL);
    if (rc == 0) {
        out->swap(_target);
    }
    return rc;
}

ReadTargetPromise::ReadTargetPromise(std::function<void()> on_cancel)
    : _state(std::make_shared<ReadTargetFuture::State>(std::move(on_cancel))) {}

ReadTargetPromise& ReadTargetPromise::operator=(ReadTargetPromise&& other) noexcept {
    if (this != &other) {
        BreakIfPending();
        _state = std::move(other._state);
    }
    return *this;
}

ReadTargetPromise::~ReadTargetPromise() {
    BreakIfPending();
}

void ReadTargetPromise::BreakIfPending() {
    if (_state && !_state->result.ready()) {
        Reject(ECANCELED);
    }
}

ReadTargetFuture ReadTargetPromise::GetFuture() {
    ReadTargetFuture result;
    if (_state && !std::exchange(_state->future_issued, true)) {
        result._state = _state;
    }
    return result;
}

void ReadTargetPromise::SetTarget(ReadTarget* target) {
    // Take the caller's blocks even if the consumer has already cancelled.
    Complete(0, std::move(*target));
}

void ReadTargetPromise::Reject(int error) {
    CHECK_GT(error, 0);
    Complete(error, {});
}

void ReadTargetPromise::Complete(int error, ReadTarget target) {
    auto state = _state;
    if (!state) {
        return;
    }
    std::function<void()> wake, discarded_cancel;
    {
        std::lock_guard<bthread::Mutex> lock(state->mutex);
        if (state->result.ready()) {
            DCHECK(state->cancelled) << "RDMA target promise already fulfilled";
            return;
        }
        state->result.set_value(ReadTargetFuture::State::Result{error, std::move(target)});
        wake.swap(state->wake);
        discarded_cancel.swap(state->on_cancel);
    }
    if (wake) {
        wake();
    }
}

bool ReadTargetPromise::cancelled() const {
    // Called under the buddy pool's native mutex. ready() acquires the result,
    // which publishes the final value of cancelled.
    return _state && _state->result.ready() && _state->cancelled;
}

#if BRPC_WITH_RDMA
static void* AllocateSourceBlock(const std::shared_ptr<RegisteredBlockProvider>& provider,
                                 size_t size, butil::IOBuf* block) {
    if (!IsRdmaAvailable()) {
        return nullptr;
    }
    auto pool = provider ? provider : GetDefaultReadSourceBlockProvider();
    MemoryBlock mem;
    if (!pool || pool->Allocate(size, &mem) != 0) {
        return nullptr;
    }
    if (mem.data && mem.size >= size &&
        mem.size - 1 <= UINTPTR_MAX - reinterpret_cast<uintptr_t>(mem.data)) {
        auto release = [pool, capacity = mem.size](void* data) {
            pool->Deallocate(data, capacity);
        };
        // ReadTarget::Append also requests prompt retirement for a small SEND
        // that would otherwise hold an entire source block on an idle QP.
        ReadTarget registered_block;
        if (registered_block.Append(mem.data, size, mem.keys, std::move(release), mem.access) == 0) {
            block->swap(registered_block);
            return mem.data;
        }
    }
    pool->Deallocate(mem.data, mem.size);
    return nullptr;
}

butil::IOBufAppender MakeReadSourceAppender(
        size_t block_size, std::shared_ptr<RegisteredBlockProvider> provider) {
    uint32_t limit = MaxReadAttachmentSize(UINT64_MAX);
    if (limit == 0) {
        return butil::IOBufAppender();
    }
    if (block_size == 0) {
        block_size = butil::GetDefaultBlockSize() - sizeof(butil::IOBuf::Block);
    }
    auto allocate = [provider = std::move(provider)](size_t size, butil::IOBuf* block) {
        return AllocateSourceBlock(provider, size, block);
    };
    return butil::IOBufAppender({std::min<size_t>(block_size, limit), std::move(allocate)});
}
#else

butil::IOBufAppender MakeReadSourceAppender(size_t, std::shared_ptr<RegisteredBlockProvider>) {
    return butil::IOBufAppender();
}

int WarmUpDefaultReadSourcePool() {
    return ENOTSUP;
}

uint64_t ReadTargetAllocator::MaxReadSize() const {
    return 0;
}

std::shared_ptr<ReadTargetAllocator> MakeSyncReadTargetAllocator(
        std::shared_ptr<RegisteredBlockProvider>) {
    errno = ENOTSUP;
    return nullptr;
}

int SetReadTargetAllocator(std::shared_ptr<ReadTargetAllocator>) {
    return ENOTSUP;
}

std::shared_ptr<ReadTargetAllocator> NewContiguousReadTargetAllocator(const ReadTargetPoolOptions&) {
    errno = ENOTSUP;
    return nullptr;
}
#endif

}  // namespace rdma
}  // namespace brpc
