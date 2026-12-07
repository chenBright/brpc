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

#ifndef BRPC_RDMA_RDMA_READ_SESSION_H
#define BRPC_RDMA_RDMA_READ_SESSION_H

#if BRPC_WITH_RDMA
#include <deque>
#include <functional>
#include <list>
#include <memory>
#include <vector>
#include "brpc/rdma/rdma_read_allocator.h"
#include "brpc/rdma/rdma_read_frame.h"
#include "brpc/rdma/rq_connection.h"
#include "bthread/mutex.h"
#include "bthread/types.h"
#include "butil/containers/flat_map.h"

namespace brpc {
namespace rdma {

class RqConnection::ReadSession {
public:
    ReadSession(RqConnection& rq, ReceiveAllocatorConfig config,
                uint32_t min_size, uint32_t max_size, uint32_t max_segments);
    ~ReadSession();

    int WatchSocketFailure();
    int SetupWrite(size_t attachment_size, butil::IOBuf* data);
    int Progress(bool allocations_ready, ReadInputBatch* batch);
    int CompleteReadBatch(uint64_t wr_id);
    int CompleteReadControlSend(uint64_t wr_id);
    int HandleReadResults(uint32_t kind, const void* data, size_t bytes);
    int ReleasePublication(uint64_t id, int peer_error);
    void Fail(int error);
    void RetainDmaBuffers(butil::IOBuf* pinned);

private:
    friend class RqConnection;

    static constexpr uint16_t MAX_CONTROL_SLOTS{4};
    // Control type in bits 31..28, followed by returned control and data credits.
    static constexpr uint32_t READ_DONE_IMM{0x80000000u};
    static constexpr uint32_t READ_REJECTED_IMM{0x90000000u};
    static constexpr uint32_t READ_KIND_MASK{0xf0000000u};
    static constexpr uint32_t READ_CONTROL_CREDIT_MASK{0x0fff0000u};
    static constexpr uint64_t READ_CONTROL_WR{UINT64_C(1) << 62};

    struct ReadResult {
        uint64_t id;
        int error;  // Zero on READ completion, positive errno on refusal.
    };
    static constexpr size_t ReadResultSize(uint32_t kind) {
        return sizeof(uint64_t) + (kind == READ_REJECTED_IMM ? sizeof(uint32_t) : 0);
    }

    struct Transfer {
        uint64_t id;
        std::vector<RemoteReadSegment> remote;
        std::vector<ibv_sge> local;
        size_t remote_index{0};
        size_t local_index{0};
    };
    struct Batch {
        uint64_t completed_id;  // Zero until the final batch of a transfer.
        uint32_t count;
    };
    struct ControlSlot : public butil::IOBuf {
        bool busy{false};
        // The control payload is one host block allocated from the RDMA pool.
        uint32_t local_key() const {
            auto block = _front_ref().block;
            return (block->flags & butil::IOBUF_BLOCK_FLAGS_LKEY) != 0
                ? block->ext()->rdma.lkey : 0;
        }
    };

    struct Publication {
        Publication() = default;
        // FlatMap moves values during erase and rehash. Transfer the IOBuf's block refs.
        Publication(Publication&& other) noexcept
            : source(other.source.movable()), deadline_us(other.deadline_us) {}
        Publication& operator=(Publication&& other) noexcept {
            source.swap(other.source);
            deadline_us = other.deadline_us;
            return *this;
        }

        butil::IOBuf source;
        int64_t deadline_us{0};
    };
    struct Receive {
        ReadAttachmentReady attachment;
        uint64_t id{0};
        int64_t deadline_us{0};
        size_t inline_size{0};
        uint32_t attachment_size{0};
        policy::RpcHeader rpc_header;
        std::vector<RemoteReadSegment> remote;
        ReadTargetFuture allocation;
    };
    struct TimerContext {
        SocketId socket_id;
        std::weak_ptr<RqConnection> rq;
    };
    int DecodeFrames(butil::IOBuf* wire, ReadInputBatch* batch);
    int Admit(ReadFrame* frame);
    int ResumeAllocations(size_t* new_bytes);
    int ResolveAllocation(Receive* recv);
    int SubmitRead(uint64_t id, std::vector<RemoteReadSegment> remote,
                   std::vector<ibv_sge> local);
    int PostPendingReads();
    int FlushReadResults();
    ssize_t SendReadResults(const ReadResult* results, size_t count);
    // Called with _mutex held. The first wait fixes the deadline for all retries.
    int BeginReceiveWait();
    int64_t NextDeadline(int64_t now);
    int ArmTimer(int64_t deadline_us);
    void CancelTimer();
    static void OnTimeout(void* arg);
    static void* RunTimeout(void* arg);

    // Connection and negotiated limits, set before the CQ starts.
    RqConnection& _rq;
    std::shared_ptr<ReadTargetAllocator> _target_allocator;
    std::function<void()> _wake_read;
    const uint32_t _local_read_max_size;
    uint32_t _remote_read_min_size;
    uint32_t _remote_read_max_size;
    uint32_t _remote_max_read_segments;

    // Connection failure, QP teardown and the timer shared by both directions.
    bthread::Mutex _mutex;
    bthread_id_t _failure_id{INVALID_BTHREAD_ID};
    bool _closed{false};
    bthread_timer_t _timer_id{0};
    int64_t _timer_deadline_us{0};
    TimerContext* _timer_context{nullptr};

    // Outbound publication. Only the serialized writer assigns transfer IDs.
    // The CQ retires publications and the timer inspects deadlines under _mutex.
    uint64_t _next_id{0};
    butil::FlatMap<uint64_t, Publication> _published;
    int64_t _published_deadline_us{INT64_MAX};  // May be stale after retirement.

    // Receive admission under _mutex. The table pins DMA targets. Only receives
    // still waiting for target memory are in the list and charge inline bytes.
    butil::FlatMap<uint64_t, std::shared_ptr<Receive>> _receives;
    std::list<std::shared_ptr<Receive>> _pending_allocations;
    uint64_t _pending_inline_bytes{0};
    int64_t _receive_deadline_us{0};  // Current READ header through its inline tail.

    // Wire cursor, owned by the CQ. Keep the receive until the last inline byte
    // even if its READ result has already been posted.
    uint64_t _last_remote_id{0};
    size_t _inline_left{0};
    std::shared_ptr<Receive> _current_receive;

    // DMA submission and completion, in QP order.
    std::deque<Transfer> _pending_reads;
    std::deque<Batch> _posted_batches;
    uint16_t _read_inflight{0};

    // READ result sends and flow control. The CQ withholds data credits while
    // the result backlog is full. The writer can also piggyback control credits.
    std::vector<ReadResult> _pending_read_results;
    ControlSlot _control_slots[MAX_CONTROL_SLOTS];
    uint16_t _remote_control_credits{MAX_CONTROL_SLOTS};
    butil::atomic<uint16_t> _control_credits_to_return{0};
    bool _waiting_for_control{false};
    uint16_t _held_data_credits{0};
};
} // namespace rdma
} // namespace brpc
#endif
#endif
