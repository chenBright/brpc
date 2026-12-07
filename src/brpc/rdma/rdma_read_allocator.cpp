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

#if BRPC_WITH_RDMA

#include "brpc/rdma/rdma_read_allocator.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <utility>
#include <gflags/gflags.h>
#include "brpc/rdma/rdma_helper.h"
#include "bthread/condition_variable.h"
#include "butil/containers/optional.h"
#include "butil/errno.h"
#include "butil/logging.h"
#include "butil/memory/scope_guard.h"
#include "butil/synchronization/condition_variable.h"
#include "butil/thread_local.h"
#include "butil/threading/platform_thread.h"

namespace brpc {
DECLARE_uint64(max_body_size);
namespace rdma {

DEFINE_uint32(rdma_read_pool_initial_mb, 1024,
              "Initial size of the shared READ target pool in MiB, capped at rdma_read_pool_mb");
DEFINE_uint32(rdma_read_pool_mb, 4096, "Maximum size of the shared READ target pool in MiB");
DEFINE_uint32(rdma_read_source_pool_arena_mb, 0,
              "Size of each READ source arena in MiB (a power of two). "
              "Zero sizes arenas for max_body_size");
DEFINE_uint32(rdma_read_source_pool_initial_arenas, 4,
              "Number of READ source arenas registered together on first use");
DEFINE_uint32(rdma_read_source_pool_max_arenas, 16,
              "Maximum number of READ source arenas (zero disables the default READ source pool)");

uint32_t MaxReadAttachmentSize(uint64_t capacity) {
    // PRPC uses a signed attachment length. FRPC limits its entire body to INT32_MAX.
    return std::min<uint64_t>({FLAGS_max_body_size, INT32_MAX, capacity});
}

namespace {

bool IsPowerOfTwo(size_t n) { return n != 0 && (n & (n - 1)) == 0; }

unsigned FloorOrder(uint32_t pages) {
    return 31u - __builtin_clz(pages);
}
unsigned CeilOrder(uint32_t pages) {
    return pages == 1 ? 0 : FloorOrder(pages - 1) + 1;
}

// Buddy orders count pages. Only the backing storage is rounded up.
size_t DefaultArenaSize(size_t page_size) {
    uint32_t bytes = MaxReadAttachmentSize(UINT64_MAX);
    uint32_t pages = bytes == 0 ? 1 : (bytes - 1) / page_size + 1;
    return page_size << CeilOrder(pages);
}

}  // namespace

// Page metadata is separate from the registered memory. Only heads of free
// buddy blocks have an order. Their links permit O(1) removal on coalescing.
class BuddyArena {
public:
    BuddyArena(char* data, butil::IOBuf::MemoryRegistration::Rdma keys, uint32_t pages)
        : data(data), keys(keys), _pages(pages), _nodes(pages)
        , _heads(FloorOrder(pages) + 1, -1), _nonempty_orders(0) {
        Insert(0, FloorOrder(pages));
    }

    uint32_t nonempty_orders() const {
        return _nonempty_orders;
    }

    bool TakeContiguous(uint32_t pages, uint32_t* start) {
        uint32_t orders = _nonempty_orders & (~uint32_t{0} << CeilOrder(pages));
        return orders != 0 && TakeOrder(__builtin_ctz(orders), pages, start) != 0;
    }

    uint32_t TakeOrder(unsigned order, uint32_t remaining, uint32_t* start) {
        if (_heads[order] < 0) {
            return 0;
        }
        uint32_t capacity = uint32_t{1} << order;
        uint32_t pages = std::min(remaining, capacity);
        *start = _heads[order];
        Remove(*start, order);
        ReturnRange(*start + pages, capacity - pages);
        return pages;
    }

    void Release(uint32_t start, uint32_t pages) {
        ReturnRange(start, pages);
    }

    char* const data;
    const butil::IOBuf::MemoryRegistration::Rdma keys;

private:
    struct Node {
        int next;
        int prev;
        int order{-1};
    };

    void Insert(uint32_t start, unsigned order) {
        Node& n = _nodes[start];
        n.prev = -1;
        n.next = _heads[order];
        n.order = order;
        if (n.next >= 0) {
            _nodes[n.next].prev = start;
        } else {
            _nonempty_orders |= uint32_t{1} << order;
        }
        _heads[order] = start;
    }

    void Remove(uint32_t start, unsigned order) {
        Node& n = _nodes[start];
        if (n.next >= 0) {
            _nodes[n.next].prev = n.prev;
        }
        if (n.prev >= 0) {
            _nodes[n.prev].next = n.next;
        } else {
            _heads[order] = n.next;
            if (n.next < 0) {
                _nonempty_orders &= ~(uint32_t{1} << order);
            }
        }
        n.order = -1;
    }

    void ReturnRange(uint32_t start, uint32_t pages) {
        while (pages != 0) {
            unsigned order = FloorOrder(pages);
            if (start != 0) {
                order = std::min(order, static_cast<unsigned>(__builtin_ctz(start)));
            }
            uint32_t base = start;
            uint32_t count = uint32_t{1} << order;
            start += count;
            pages -= count;
            while (count < _pages && _nodes[base ^ count].order == static_cast<int>(order)) {
                Remove(base ^ count, order);
                base = std::min(base, base ^ count);
                count <<= 1;
                ++order;
            }
            Insert(base, order);
        }
    }

    uint32_t _pages;
    std::vector<Node> _nodes;
    std::vector<int> _heads;
    // Bit i is set exactly when order i has a free block.
    uint32_t _nonempty_orders;
};

struct BuddyReadTargetAllocator::Span {
    BuddyArena* arena;
    uint32_t start;
    uint32_t pages;
};

struct BuddyReadTargetAllocator::Request {
    size_t bytes;
    uint64_t affinity;
    uint32_t pages;
    std::list<std::shared_ptr<Request>>::iterator position;
    // Constructed once the cancellation callback can take a weak reference to this request.
    butil::optional<ReadTargetPromise> promise;
};

// The pool owns one registration pthread. Keep an early signal until it
// waits, without allocating a wait-queue node on each return to idle.
class BuddyReadTargetAllocator::GrowthWakeup {
public:
    void Signal() {
        std::lock_guard<butil::Mutex> lock(_mutex);
        _signaled = true;
        _cv.Signal();
    }

    void Wait() {
        std::lock_guard<butil::Mutex> lock(_mutex);
        while (!_signaled) {
            _cv.Wait();
        }
        _signaled = false;
    }

private:
    butil::Mutex _mutex;
    butil::ConditionVariable _cv{&_mutex};
    bool _signaled{false};
};

BuddyReadTargetAllocator::BuddyReadTargetAllocator(ReadTargetPoolOptions options)
    : _options(std::move(options))
    , _max_read_size(MaxReadAttachmentSize(_options.max_arena_count * _options.arena_size)) {}

BuddyReadTargetAllocator::~BuddyReadTargetAllocator() {
    if (_growth_wakeup != nullptr) {
        _growth_wakeup->Signal();
    }
}

ReadTargetFuture BuddyReadTargetAllocator::Allocate(size_t bytes, uint64_t affinity) {
    if (bytes == 0) {
        return ReadTargetFuture::Rejected(EINVAL);
    }
    if (bytes > _max_read_size) {
        return ReadTargetFuture::Rejected(EMSGSIZE);
    }
    uint32_t pages = (bytes - 1) / _options.page_size + 1;
    std::unique_lock<butil::Mutex> lock(_mutex);
    if (_queue.empty() && _available >= pages) {
        _available -= pages;
        ReadTarget target;
        int rc = BuildTarget(bytes, affinity, pages, &lock, &target);
        return rc != 0 ? ReadTargetFuture::Rejected(rc) : ReadTargetFuture::Ready(&target);
    }

    auto request = std::make_shared<Request>();
    request->bytes = bytes;
    request->affinity = affinity;
    request->pages = pages;
    std::weak_ptr<BuddyReadTargetAllocator> weak_pool = shared_from_this();
    std::weak_ptr<Request> weak_request = request;
    request->promise.emplace([weak_pool, weak_request] {
        auto pool = weak_pool.lock();
        if (pool == nullptr) {
            return;
        }
        {
            std::lock_guard<butil::Mutex> lock(pool->_mutex);
            auto request = weak_request.lock();
            if (!request || request->position == pool->_queue.end()) {
                return;
            }
            pool->Remove(request.get());
            if (!pool->TryClaimServeLocked()) {
                return;
            }
        }
        pool->Serve();
    });
    request->position = _queue.insert(_queue.end(), request);
    _queued_pages += pages;
    auto future = request->promise->GetFuture();
    bool growing = !_growing && _queued_pages > _available &&
                   _arenas.size() < _options.max_arena_count;
    _growing = _growing || growing;
    bool should_serve = TryClaimServeLocked();
    lock.unlock();
    if (growing) {
        int rc = StartGrowth();
        if (rc != 0) {
            GrowthFailed(rc);
        }
    }
    if (should_serve) {
        Serve();
    }
    return future;
}

int BuddyReadTargetAllocator::BuildTarget(size_t bytes, uint64_t affinity, uint32_t pages,
                                          std::unique_lock<butil::Mutex>* lock, ReadTarget* out) {
    Span inline_spans[8];
    Span* spans = inline_spans;
    size_t span_count = TakePages(pages, affinity, arraysize(inline_spans), spans);
    std::unique_ptr<Span[]> heap_spans;
    if (span_count == 0) {
        // The page budget stays reserved while we make room for one span per page.
        // TakePages has not removed any free blocks yet.
        heap_spans = std::make_unique<Span[]>(pages);
        spans = heap_spans.get();
        span_count = TakePages(pages, affinity, pages, spans);
    }
    lock->unlock();

    // A block can outlive the allocator handle and all other spans of
    // its attachment. It independently holds the pool and returns pages.
    ReadTarget target;
    auto pool = shared_from_this();
    for (size_t i = 0; i < span_count; ++i) {
        Span span = spans[i];
        char* start = span.arena->data + span.start * _options.page_size;
        uint32_t length = std::min(bytes, span.pages * _options.page_size);
        int rc = target.Append(start, length, span.arena->keys,
                               [pool, span](void*) { pool->Release(span); },
                               butil::IOBuf::RdmaAccess::REMOTE_READ);
        if (rc != 0) {
            // The target owns the earlier spans. Return the rest to the pool.
            for (size_t j = i; j < span_count; ++j) {
                Release(spans[j]);
            }
            return rc;
        }
        bytes -= length;
    }
    out->swap(target);
    return 0;
}

struct RegisteredRegion {
    explicit RegisteredRegion(bool in_background) : release_in_background(in_background) {}
    ~RegisteredRegion() {
        if (deregister) {
            detail::ReleaseRegisteredRegion(
                data, std::move(deregister),
                std::move(allocation), release_in_background);
        }
    }

    int Init(const ReadTargetPoolOptions& options, size_t bytes);

    char* data{nullptr};
    butil::IOBuf::MemoryRegistration::Rdma keys{};

private:
    bool release_in_background;
    std::unique_ptr<void, std::function<void(void*)>> allocation;
    // Set only after a successful registration.
    std::function<int(void*)> deregister;
};

int RegisteredRegion::Init(const ReadTargetPoolOptions& options, size_t bytes) {
    bool host = options.memory_backend.allocate == nullptr;
    // POSIX alignment must be a power of two. Other supported page sizes
    // are multiples of 4 KiB. A custom backend can return any address.
    size_t alignment = IsPowerOfTwo(options.page_size) ? options.page_size : 4096;
    size_t padding = options.page_size - (host ? alignment : 1);
    if (bytes > SIZE_MAX - padding) {
        return EOVERFLOW;
    }
    void* base = nullptr;
    if (host) {
        allocation.get_deleter() = std::free;
        int rc = posix_memalign(&base, alignment, bytes + padding);
        if (rc != 0) {
            return rc;
        }
    } else {
        allocation.get_deleter() = options.memory_backend.free;
        base = options.memory_backend.allocate(bytes + padding);
        if (base == nullptr) {
            return ENOMEM;
        }
    }
    allocation.reset(base);
    data = static_cast<char*>(base);
    size_t remainder = reinterpret_cast<uintptr_t>(data) % options.page_size;
    if (remainder != 0) {
        data += options.page_size - remainder;
    }
    auto deregister_memory = options.deregister_memory;
    int rc = options.register_memory(data, bytes, &keys);
    if (rc == 0) {
        deregister = std::move(deregister_memory);
    }
    return rc;
}

template <typename Arena>
static int InitArenas(const ReadTargetPoolOptions& options, size_t count, RegisteredRegion* region,
                      std::vector<std::unique_ptr<Arena>>* arenas) {
    arenas->reserve(count);
    int rc = region->Init(options, count * options.arena_size);
    if (rc != 0) {
        return rc;
    }
    uint32_t pages = options.arena_size / options.page_size;
    for (size_t i = 0; i < count; ++i) {
        arenas->emplace_back(new Arena(region->data + i * options.arena_size, region->keys, pages));
    }
    return 0;
}

int BuddyReadTargetAllocator::AddRegion(size_t count) {
    auto region = std::make_shared<RegisteredRegion>(/*in_background=*/false);
    std::vector<std::unique_ptr<BuddyArena>> added;
    int rc = InitArenas(_options, count, region.get(), &added);
    if (rc != 0) {
        return rc;
    }
    {
        std::lock_guard<butil::Mutex> lock(_mutex);
        _regions.emplace_back(std::move(region));
        _arenas.insert(_arenas.end(), std::make_move_iterator(added.begin()),
                       std::make_move_iterator(added.end()));
        _available += count * _options.arena_size / _options.page_size;
        if (!TryClaimServeLocked()) {
            return 0;
        }
    }
    Serve();
    return 0;
}

bool BuddyReadTargetAllocator::TryClaimServeLocked() {
    if (_serving || _queue.empty() || _available < _queue.front()->pages) {
        return false;
    }
    _serving = true;
    return true;
}

void BuddyReadTargetAllocator::Remove(Request* request) {
    _queued_pages -= request->pages;
    auto position = request->position;
    request->position = _queue.end();
    _queue.erase(position);
}

void BuddyReadTargetAllocator::Serve() {
    std::unique_lock<butil::Mutex> lock(_mutex);
    while (!_queue.empty()) {
        if (_queue.front()->promise->cancelled()) {
            Remove(_queue.front().get());
            continue;
        }
        if (_available < _queue.front()->pages) {
            break;
        }
        auto request = _queue.front();
        Remove(request.get());
        _available -= request->pages;
        // BuildTarget extracts the spans under the lock, then wraps them
        // outside it. Cancelling a detached request can only discard its result.
        ReadTarget target;
        int rc = BuildTarget(request->bytes, request->affinity, request->pages, &lock, &target);
        if (rc != 0) {
            request->promise->Reject(rc);
        } else {
            request->promise->SetTarget(&target);
        }
        lock.lock();
    }
    // The stop decision and this store share the lock with page returns:
    // a later return can claim the queue as soon as we unlock.
    _serving = false;
}

void BuddyReadTargetAllocator::Release(Span span) {
    {
        std::lock_guard<butil::Mutex> lock(_mutex);
        span.arena->Release(span.start, span.pages);
        _available += span.pages;
        if (!TryClaimServeLocked()) {
            return;
        }
    }
    Serve();
}

int BuddyReadTargetAllocator::StartGrowth() {
    if (_growth_wakeup) {
        _growth_wakeup->Signal();
        return 0;
    }
    using PoolRef = std::weak_ptr<BuddyReadTargetAllocator>;
    auto owner = std::make_unique<PoolRef>(shared_from_this());
    _growth_wakeup = std::make_shared<GrowthWakeup>();
    pthread_t tid;
    int rc = pthread_create(&tid, nullptr, [](void* arg) -> void* {
        std::unique_ptr<PoolRef> owner(static_cast<PoolRef*>(arg));
        auto pool = owner->lock();
        if (!pool) {
            return nullptr;
        }
        butil::PlatformThread::SetNameSimple("brpc_rdma_reg");
        auto wakeup = pool->_growth_wakeup;
        do {
            pool->Grow();
            // The last owner may release the pool here. Keep only its
            // wakeup alive while parked; destruction signals it to exit.
            pool.reset();
            wakeup->Wait();
        } while ((pool = owner->lock()));
        return nullptr;
    }, owner.get());

    if (rc != 0) {
        _growth_wakeup.reset();
        return rc;
    }
    owner.release();
    pthread_detach(tid);
    return 0;
}

void BuddyReadTargetAllocator::Grow() {
    std::unique_lock<butil::Mutex> lock(_mutex);
    while (_queued_pages > _available && _arenas.size() < _options.max_arena_count) {
        size_t count = std::min(_options.arena_count, _options.max_arena_count - _arenas.size());
        lock.unlock();
        int rc = AddRegion(count);
        if (rc != 0) {
            GrowthFailed(rc);
            return;
        }
        lock.lock();
    }
    _growing = false;
}

void BuddyReadTargetAllocator::GrowthFailed(int error) {
    LOG_EVERY_SECOND(ERROR) << "Failed to grow RDMA target pool: " << berror(error);
    std::unique_lock<butil::Mutex> lock(_mutex);
    _growing = false;
    size_t registered_pages = _arenas.size() * (_options.arena_size / _options.page_size);
    // Returning every registered page still cannot satisfy these requests.
    // Smaller waiters can proceed as before, and new demand can retry growth.
    std::vector<std::shared_ptr<Request>> failed;
    for (auto it = _queue.begin(); it != _queue.end();) {
        auto& request = *it++;
        if (request->pages > registered_pages) {
            failed.push_back(request);
            Remove(request.get());
        }
    }
    bool serve = TryClaimServeLocked();
    lock.unlock();
    for (auto& request : failed) {
        request->promise->Reject(error);
    }
    if (serve) {
        Serve();
    }
}

// Called under the pool lock after reserving pages. Prefer one contiguous
// extent, then take larger free blocks first across all arenas. Return zero
// without taking pages if the caller may need more space for fragmented spans.
size_t BuddyReadTargetAllocator::TakePages(uint32_t pages, uint64_t affinity,
                                           size_t capacity, Span* spans) {
    size_t first = affinity % _arenas.size();
    uint32_t free_orders = 0;
    for (size_t i = 0; i < _arenas.size(); ++i) {
        auto arena = _arenas[(first + i) % _arenas.size()].get();
        uint32_t start;
        if (arena->TakeContiguous(pages, &start)) {
            spans[0] = {arena, start, pages};
            return 1;
        }
        free_orders |= arena->nonempty_orders();
    }
    CHECK_NE(0u, free_orders);
    // Only the final span can split a block. Until then every span takes at
    // least a full smallest-order block and no new free order can appear.
    unsigned smallest_order = __builtin_ctz(free_orders);
    size_t max_spans = ((pages - 1) >> smallest_order) + 1;
    if (max_spans > capacity) {
        return 0;
    }

    size_t span_count = 0;
    while (free_orders != 0 && pages != 0) {
        unsigned order = FloorOrder(free_orders);
        free_orders &= ~(uint32_t{1} << order);
        for (size_t i = 0; i < _arenas.size() && pages != 0; ++i) {
            auto arena = _arenas[(first + i) % _arenas.size()].get();
            while (pages != 0) {
                uint32_t start;
                uint32_t n = arena->TakeOrder(order, pages, &start);
                if (n == 0) {
                    break;
                }
                spans[span_count++] = {arena, start, n};
                pages -= n;
            }
        }
    }
    CHECK_EQ(0u, pages);
    return span_count;
}

static int ConfigurePool(ReadTargetPoolOptions* options) {
    if (options->page_size == 0 || options->page_size % 4096 != 0 ||
        options->page_size > butil::IOBuf::MAX_USER_DATA_SIZE) {
        return EINVAL;
    }
    if (options->arena_size == 0) {
        options->arena_size = DefaultArenaSize(options->page_size);
    }
    size_t maximum = options->max_arena_count == 0 ? options->arena_count : options->max_arena_count;
    if (options->arena_size > butil::IOBuf::MAX_USER_DATA_SIZE ||
        options->arena_size % options->page_size != 0 ||
        !IsPowerOfTwo(options->arena_size / options->page_size) ||
        options->arena_count == 0 || maximum < options->arena_count ||
        maximum > SIZE_MAX / options->arena_size ||
        (options->memory_backend.allocate == nullptr) != (options->memory_backend.free == nullptr) ||
        (options->register_memory == nullptr) != (options->deregister_memory == nullptr)) {
        return EINVAL;
    }
    options->max_arena_count = maximum;
    if (options->register_memory == nullptr) {
        options->register_memory = [](void* base, size_t size,
                                    butil::IOBuf::MemoryRegistration::Rdma* keys) {
            int error;
            *keys = RegisterMemoryForRdma(base, size, &error);
            return error;
        };
        options->deregister_memory = TryDeregisterMemoryForRdma;
    }
    return 0;
}

int BuddyReadTargetAllocator::Create(const ReadTargetPoolOptions& options,
                                     std::shared_ptr<BuddyReadTargetAllocator>* out) {
    if (!out) {
        return EINVAL;
    }
    ReadTargetPoolOptions config = options;
    int rc = ConfigurePool(&config);
    if (rc != 0) {
        return rc;
    }
    std::shared_ptr<BuddyReadTargetAllocator> pool(new BuddyReadTargetAllocator(std::move(config)));
    if (pool->MaxReadSize() != 0) {
        rc = pool->AddRegion(options.arena_count);
        if (rc != 0) {
            return rc;
        }
    }
    *out = std::move(pool);
    return 0;
}

namespace {
BUTIL_THREAD_LOCAL(const size_t, ContiguousPoolThreadId, butil::PlatformThread::CurrentId());

class ContiguousMemoryPool final : public RegisteredBlockProvider {
public:
    ContiguousMemoryPool(ReadTargetPoolOptions options, bool release_in_background)
        : _options(std::move(options))
        , _max_block_size(MaxReadAttachmentSize(_options.arena_size))
        , _release_in_background(release_in_background)
        , _arenas(new Arena*[_options.max_arena_count])
        , _requested_arenas(_options.arena_count)
        , _growth_cv(&_growth_mutex) {}

    ~ContiguousMemoryPool() override {
        if (_growth_started) {
            {
                std::lock_guard<butil::Mutex> lock(_growth_mutex);
                _stopping = true;
                _growth_cv.Signal();
            }
            pthread_join(_growth_thread, nullptr);
        }
    }

    int Init() { return _max_block_size == 0 ? 0 : AddArenas(_options.arena_count); }

    uint32_t MaxBlockSize() const { return _max_block_size; }

    int Allocate(size_t size, MemoryBlock* out) override {
        if (size == 0 || out == nullptr) {
            return EINVAL;
        }
        if (size > _max_block_size) {
            return EMSGSIZE;
        }
        uint32_t pages = (size - 1) / _options.page_size + 1;
        // Start each worker at its preferred arena. A miss releases that
        // arena's lock before looking for a contiguous block in the next one.
        size_t count = _arena_count.load(std::memory_order_acquire);
        size_t first = count == 1 ? 0 : ContiguousPoolThreadId();
        for (size_t i = 0; i < count; ++i) {
            Arena* arena = _arenas[(first + i) % count];
            uint32_t start;
            {
                std::lock_guard<butil::Mutex> lock(arena->mutex);
                if (!arena->TakeContiguous(pages, &start)) {
                    continue;
                }
            }
            out->data = arena->data + start * _options.page_size;
            out->size = pages * _options.page_size;
            out->keys = arena->keys;
            out->access = butil::IOBuf::RdmaAccess::REMOTE_READ;
            return 0;
        }
        if (count < _options.max_arena_count) {
            RequestGrowth(count);
        }
        return EAGAIN;
    }

    void Deallocate(void* data, size_t size) override {
        uintptr_t address = reinterpret_cast<uintptr_t>(data);
        size_t count = _arena_count.load(std::memory_order_acquire);
        for (size_t i = 0; i < count; ++i) {
            auto arena = _arenas[i];
            uintptr_t base = reinterpret_cast<uintptr_t>(arena->data);
            if (address < base || address - base >= _options.arena_size) {
                continue;
            }
            size_t offset = address - base;
            CHECK_GT(size, 0u);
            CHECK_LE(size, _options.arena_size - offset);
            CHECK_EQ(offset % _options.page_size, 0u);
            CHECK_EQ(size % _options.page_size, 0u);
            std::lock_guard<butil::Mutex> lock(arena->mutex);
            arena->Release(offset / _options.page_size, size / _options.page_size);
            return;
        }
        LOG(FATAL) << "Address outside READ memory pool: " << data;
    }

private:
    struct Arena : BuddyArena {
        using BuddyArena::BuddyArena;
        butil::Mutex mutex;
    };

    struct Region {
        std::unique_ptr<RegisteredRegion> mr;
        std::vector<std::unique_ptr<Arena>> arenas;
    };

    // Only initialization and the single registration worker publish arenas.
    // Readers can keep using the published prefix while registration blocks.
    int AddArenas(size_t count) {
        Region region{std::make_unique<RegisteredRegion>(_release_in_background), {}};
        int rc = InitArenas(_options, count, region.mr.get(), &region.arenas);
        if (rc != 0) {
            return rc;
        }
        size_t next = _arena_count.load(std::memory_order_relaxed);
        for (const auto& arena : region.arenas) {
            _arenas[next++] = arena.get();
        }
        _regions.push_back(std::move(region));
        _arena_count.store(next, std::memory_order_release);
        return 0;
    }

    void RequestGrowth(size_t scanned) {
        std::lock_guard<butil::Mutex> lock(_growth_mutex);
        // Only the first miss against the latest arena set requests the next
        // one. Older scans and misses during registration see a larger count.
        if (_requested_arenas != scanned) {
            return;
        }
        if (!_growth_started) {
            int rc = pthread_create(&_growth_thread, nullptr, [](void* arg) -> void* {
                butil::PlatformThread::SetNameSimple("brpc_rdma_reg");
                static_cast<ContiguousMemoryPool*>(arg)->Grow();
                return nullptr;
            }, this);
            if (rc != 0) {
                LOG_EVERY_SECOND(ERROR) << "Failed to start READ source pool growth: " << berror(rc);
                return;
            }
            _growth_started = true;
        }
        ++_requested_arenas;
        _growth_cv.Signal();
    }

    void Grow() {
        std::unique_lock<butil::Mutex> lock(_growth_mutex);
        for (;;) {
            while (!_stopping &&
                   _requested_arenas <= _arena_count.load(std::memory_order_relaxed)) {
                _growth_cv.Wait();
            }
            if (_stopping) {
                return;
            }
            lock.unlock();
            int rc = AddArenas(1);
            lock.lock();
            if (rc != 0) {
                --_requested_arenas;  // A later miss can retry the registration.
                LOG_EVERY_SECOND(ERROR) << "Failed to grow READ source pool: " << berror(rc);
            }
        }
    }

    const ReadTargetPoolOptions _options;
    const uint32_t _max_block_size;
    const bool _release_in_background;
    std::vector<Region> _regions;
    // The index stays at a fixed address. Only initialize slots as their arenas
    // are registered, then publish that prefix to concurrent Allocate calls.
    const std::unique_ptr<Arena*[]> _arenas;
    std::atomic<size_t> _arena_count{0};
    butil::Mutex _growth_mutex;
    size_t _requested_arenas;  // Includes one registration in flight, if any.
    butil::ConditionVariable _growth_cv;
    pthread_t _growth_thread{};
    bool _growth_started{false};
    bool _stopping{false};
};

std::shared_ptr<RegisteredBlockProvider> MakeContiguousPool(
        ReadTargetPoolOptions options, bool release_in_background) {
    int rc = ConfigurePool(&options);
    if (rc != 0) {
        errno = rc;
        return nullptr;
    }
    auto pool = std::make_shared<ContiguousMemoryPool>(std::move(options), release_in_background);
    rc = pool->Init();
    if (rc != 0) {
        pool.reset();
        errno = rc;
        return nullptr;
    }
    return pool;
}
}  // namespace

uint64_t ReadTargetAllocator::MaxReadSize() const {
    return MaxReadAttachmentSize(UINT64_MAX);
}

class SyncReadTargetAllocator final : public ReadTargetAllocator {
public:
    explicit SyncReadTargetAllocator(std::shared_ptr<RegisteredBlockProvider> provider)
        : _provider(std::move(provider)) {}

    uint64_t MaxReadSize() const override {
        auto pool = dynamic_cast<ContiguousMemoryPool*>(_provider.get());
        return pool ? pool->MaxBlockSize() : ReadTargetAllocator::MaxReadSize();
    }

    ReadTargetFuture Allocate(size_t bytes, uint64_t) override {
        if (bytes == 0) {
            return ReadTargetFuture::Rejected(EINVAL);
        }
        if (bytes > MaxReadAttachmentSize(UINT64_MAX)) {
            return ReadTargetFuture::Rejected(EMSGSIZE);
        }
        MemoryBlock mem;
        int rc = _provider->Allocate(bytes, &mem);
        if (rc != 0) {
            if (rc < 0) {
                LOG_EVERY_SECOND(ERROR) << "Registered block provider returned invalid error " << rc;
                rc = EINVAL;
            }
            return ReadTargetFuture::Rejected(rc);
        }

        auto return_memory = butil::MakeScopeGuard([&] {
            _provider->Deallocate(mem.data, mem.size);
        });
        if (!mem.data || mem.size < bytes ||
            mem.size - 1 > UINTPTR_MAX - reinterpret_cast<uintptr_t>(mem.data)) {
            LOG_EVERY_SECOND(ERROR) << "Invalid block for " << bytes << "-byte READ target: data="
                                    << mem.data << " size=" << mem.size;
            return ReadTargetFuture::Rejected(EINVAL);
        }

        ReadTarget target;
        rc = target.Append(mem.data, bytes, mem.keys,
                           [provider = _provider, capacity = mem.size](void* data) {
                               provider->Deallocate(data, capacity);
                           }, mem.access);
        if (rc != 0) {
            return ReadTargetFuture::Rejected(rc);
        }
        return_memory.dismiss();
        return ReadTargetFuture::Ready(&target);
    }

private:
    std::shared_ptr<RegisteredBlockProvider> _provider;
};

std::shared_ptr<ReadTargetAllocator> MakeSyncReadTargetAllocator(
        std::shared_ptr<RegisteredBlockProvider> provider) {
    return provider ? std::make_shared<SyncReadTargetAllocator>(std::move(provider)) : nullptr;
}

std::shared_ptr<RegisteredBlockProvider> detail::CreateFixedBlockPool(
        const ReadTargetPoolOptions& options) {
    auto config = options;
    config.max_arena_count = config.arena_count;
    return MakeContiguousPool(std::move(config), /*release_in_background=*/true);
}

std::shared_ptr<ReadTargetAllocator> NewContiguousReadTargetAllocator(
        const ReadTargetPoolOptions& options) {
    return MakeSyncReadTargetAllocator(detail::CreateFixedBlockPool(options));
}

namespace {
struct DefaultReadSourcePool {
    std::shared_ptr<RegisteredBlockProvider> provider;
    int error;
};

DefaultReadSourcePool GetDefaultReadSourcePool() {
    if (FLAGS_rdma_read_source_pool_max_arenas == 0 || MaxReadAttachmentSize(UINT64_MAX) == 0) {
        return {nullptr, 0};
    }
    if (!IsRdmaAvailable()) {
        return {nullptr, ENODEV};
    }
    static const DefaultReadSourcePool pool = []() -> DefaultReadSourcePool {
        uint32_t mb = FLAGS_rdma_read_source_pool_arena_mb;
        if (mb != 0 && (!IsPowerOfTwo(mb) || mb > (butil::IOBuf::MAX_USER_DATA_SIZE >> 20))) {
            LOG(WARNING) << "Invalid rdma_read_source_pool_arena_mb=" << mb;
            return {nullptr, EINVAL};
        }
        ReadTargetPoolOptions options;
        options.arena_size = mb == 0 ? DefaultArenaSize(options.page_size) : size_t{mb} << 20;
        options.arena_count = FLAGS_rdma_read_source_pool_initial_arenas;
        options.max_arena_count = FLAGS_rdma_read_source_pool_max_arenas;
        auto provider = MakeContiguousPool(options, /*release_in_background=*/false);
        int error = provider ? 0 : errno;
        PLOG_IF(WARNING, !provider) << "Cannot initialize the default READ source pool: "
                                    << options.arena_size << " bytes per arena, initial="
                                    << options.arena_count << ", maximum=" << options.max_arena_count;
        return {std::move(provider), error};
    }();
    return pool;
}
}  // namespace

std::shared_ptr<RegisteredBlockProvider> GetDefaultReadSourceBlockProvider() {
    return GetDefaultReadSourcePool().provider;
}

int WarmUpDefaultReadSourcePool() {
    return GetDefaultReadSourcePool().error;
}

namespace {
struct ReadTargetAllocatorConfig {
    enum State { CONFIGURABLE, INITIALIZING, READY };

    int Initialize(ReceiveAllocatorConfig* selected);

    bthread::Mutex mutex;
    bthread::ConditionVariable changed;
    std::shared_ptr<ReadTargetAllocator> allocator;
    std::atomic<State> state{CONFIGURABLE};
};

ReadTargetAllocatorConfig& GetAllocatorConfig() {
    static ReadTargetAllocatorConfig config;
    return config;
}
}  // namespace

int SetReadTargetAllocator(std::shared_ptr<ReadTargetAllocator> allocator) {
    if (!allocator) {
        return EINVAL;
    }
    auto& config = GetAllocatorConfig();
    std::lock_guard<bthread::Mutex> lock(config.mutex);
    if (config.state.load(std::memory_order_relaxed) != ReadTargetAllocatorConfig::CONFIGURABLE) {
        return EBUSY;
    }
    config.allocator.swap(allocator);
    return 0;
}

static int CreateDefaultReceivePool(std::shared_ptr<ReadTargetAllocator>* out) {
    if (FLAGS_rdma_read_pool_initial_mb == 0 || FLAGS_rdma_read_pool_mb == 0) {
        LOG(ERROR) << "rdma_read_pool_initial_mb and rdma_read_pool_mb must be positive";
        return EINVAL;
    }
    ReadTargetPoolOptions options;
    uint32_t initial_mb = std::min(FLAGS_rdma_read_pool_initial_mb, FLAGS_rdma_read_pool_mb);
    if (FLAGS_rdma_read_pool_mb > (SIZE_MAX >> 20)) {
        LOG(ERROR) << "rdma_read_pool_mb exceeds the addressable pool size";
        return EOVERFLOW;
    }
    size_t limit_bytes = size_t{FLAGS_rdma_read_pool_mb} << 20;
    size_t initial_bytes = size_t{initial_mb} << 20;
    // Prefer a single extent for a maximum-size attachment. For uneven MiB
    // budgets use smaller arenas and assemble the target across them.
    options.arena_size = DefaultArenaSize(options.page_size);
    while (initial_bytes % options.arena_size != 0 || limit_bytes % options.arena_size != 0) {
        options.arena_size /= 2;
    }
    options.arena_count = initial_bytes / options.arena_size;
    options.max_arena_count = limit_bytes / options.arena_size;
    std::shared_ptr<BuddyReadTargetAllocator> pool;
    int rc = BuddyReadTargetAllocator::Create(options, &pool);
    if (rc == 0) {
        *out = std::move(pool);
    }
    return rc;
}

int ReadTargetAllocatorConfig::Initialize(ReceiveAllocatorConfig* selected) {
    std::unique_lock<bthread::Mutex> lock(mutex);
    while (state.load(std::memory_order_relaxed) == INITIALIZING) {
        changed.wait(lock);
    }
    if (state.load(std::memory_order_relaxed) == READY) {
        return 0;
    }
    state.store(INITIALIZING, std::memory_order_relaxed);
    auto candidate = std::move(allocator);
    lock.unlock();

    // Registration and the allocator's virtual method can run user code.
    int rc = candidate ? 0 : CreateDefaultReceivePool(&candidate);
    if (rc == 0) {
        selected->max_bytes = MaxReadAttachmentSize(candidate->MaxReadSize());
        selected->allocator = std::move(candidate);
    } else {
        LOG(ERROR) << "Failed to create RDMA READ target pool: " << berror(rc);
    }
    lock.lock();
    // READY publishes both fields to all subsequent readers. A failed build
    // reopens configuration and lets a waiting caller try again.
    state.store(rc == 0 ? READY : CONFIGURABLE, std::memory_order_release);
    lock.unlock();
    changed.notify_all();
    return rc;
}

int GetReceiveAllocator(ReceiveAllocatorConfig* out) {
    if (!IsRdmaAvailable()) {
        return ENODEV;
    }
    auto& config = GetAllocatorConfig();
    // Initialized after RDMA startup and destroyed before verbs teardown.
    static ReceiveAllocatorConfig selected;
    if (config.state.load(std::memory_order_acquire) != ReadTargetAllocatorConfig::READY) {
        int rc = config.Initialize(&selected);
        if (rc != 0) {
            return rc;
        }
    }
    if (out != nullptr) {
        *out = selected;
    }
    return 0;
}

}  // namespace rdma
}  // namespace brpc

#endif  // BRPC_WITH_RDMA
