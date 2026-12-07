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
#include "brpc/rdma/rdma_read_session.h"

#include <algorithm>
#include <climits>
#include <cstring>
#include <mutex>
#include <utility>
#include <gflags/gflags.h>
#include "brpc/rdma/memory_allocator.h"
#include "brpc/reloadable_flags.h"
#include "brpc/socket.h"
#include "bthread/id.h"
#include "bthread/unstable.h"
#include "butil/containers/stack_container.h"
#include "butil/sys_byteorder.h"
#include "butil/time.h"

namespace brpc {
DECLARE_uint64(max_body_size);
namespace rdma {
DEFINE_uint32(rdma_read_min_avg_segment, 64 * 1024,
              "Minimum average bytes per remote READ segment. Set before RDMA initialization");

DEFINE_uint32(rdma_read_max_receives, 128, "Maximum admitted READs awaiting a result per QP");
BRPC_VALIDATE_GFLAG(rdma_read_max_receives, brpc::PositiveInteger);

DEFINE_uint32(rdma_read_timeout_ms, 30000,
              "Maximum wait for a READ frame's target and inline data or the peer's READ result");
BRPC_VALIDATE_GFLAG(rdma_read_timeout_ms, brpc::PositiveInteger);

static constexpr uint64_t READ_BATCH_WR{UINT64_C(1) << 63};

RqConnection::ReadSession::ReadSession(RqConnection& rq, ReceiveAllocatorConfig config,
                                       uint32_t min_size, uint32_t max_size,
                                       uint32_t max_segments)
    : _rq(rq), _target_allocator(std::move(config.allocator)),
      _wake_read([weak = std::weak_ptr<RqConnection>(rq.shared_from_this())] {
          if (auto connection = weak.lock()) {
              connection->WakeReadProgress();
          }
      }),
      _local_read_max_size(config.max_bytes),
      _remote_read_min_size(min_size), _remote_read_max_size(MaxReadAttachmentSize(max_size)),
      _remote_max_read_segments(max_segments) {}

RqConnection::ReadSession::~ReadSession() {
    // An in-flight failure callback holds the ID until its last access to this session.
    if (_failure_id != INVALID_BTHREAD_ID && bthread_id_lock(_failure_id, nullptr) == 0) {
        bthread_id_unlock_and_destroy(_failure_id);
    }
}

int RqConnection::ReadSession::WatchSocketFailure() {
    int rc = bthread_id_create(&_failure_id, this, [](bthread_id_t id, void* arg, int error) {
        static_cast<ReadSession*>(arg)->Fail(error);
        bthread_id_unlock_and_destroy(id);
        return error;
    });
    if (rc != 0) {
        return rc;
    }
    // NotifyOnFailed may report an already-failed socket or a full wait list.
    // Unlock runs the queued callback and returns its error to the handshake.
    CHECK_EQ(0, bthread_id_trylock(_failure_id, nullptr));
    _rq._socket->NotifyOnFailed(_failure_id);
    return bthread_id_unlock(_failure_id);
}

int RqConnection::ReadSession::BeginReceiveWait() {
    if (_closed) {
        return EPIPE;
    }
    int64_t now = butil::gettimeofday_us();
    if (_receive_deadline_us != 0) {
        return now >= _receive_deadline_us ? ETIMEDOUT : 0;
    }
    int64_t due = now + int64_t(FLAGS_rdma_read_timeout_ms) * 1000;
    int rc = ArmTimer(due);
    if (rc == 0) {
        _receive_deadline_us = due;
    }
    return rc;
}

int64_t RqConnection::ReadSession::NextDeadline(int64_t now) {
    // A READ result may have retired the earliest publication since the timer was armed.
    if (_published_deadline_us <= now) {
        _published_deadline_us = INT64_MAX;
        for (auto& entry : _published) {
            _published_deadline_us = std::min(_published_deadline_us, entry.second.deadline_us);
        }
    }
    int64_t due = _published_deadline_us;
    for (auto& recv : _pending_allocations) {
        due = std::min(due, recv->deadline_us);
    }
    if (_receive_deadline_us != 0) {
        due = std::min(due, _receive_deadline_us);
    }
    return due;
}

int RqConnection::ReadSession::ArmTimer(int64_t deadline_us) {
    if (_timer_id != 0 && _timer_deadline_us <= deadline_us) {
        return 0;
    }
    bthread_timer_t timer;
    auto context = new TimerContext{_rq._sid, _rq.shared_from_this()};
    int rc = bthread_timer_add(&timer, butil::microseconds_to_timespec(deadline_us),
                               OnTimeout, context);
    if (rc != 0) {
        delete context;
        return rc;
    }
    CancelTimer();
    _timer_id = timer;
    _timer_deadline_us = deadline_us;
    _timer_context = context;
    return 0;
}

void RqConnection::ReadSession::CancelTimer() {
    if (_timer_id != 0 && bthread_timer_del(_timer_id) == 0) {
        delete _timer_context;
    }
    // If the callback has started it owns the context. It must see this
    // invalidation or the replacement timer before acting on the session.
    _timer_id = 0;
    _timer_context = nullptr;
}

void RqConnection::ReadSession::OnTimeout(void* arg) {
    // RPC deadlines share this timer thread. Offload the scan when possible.
    bthread_t tid;
    if (bthread_start_background(&tid, &BTHREAD_ATTR_NORMAL, RunTimeout, arg) != 0) {
        RunTimeout(arg);
    }
}

void* RqConnection::ReadSession::RunTimeout(void* arg) {
    std::unique_ptr<TimerContext> context(static_cast<TimerContext*>(arg));
    SocketUniquePtr socket;
    if (Socket::Address(context->socket_id, &socket) != 0) {
        return nullptr;
    }
    auto rq = context->rq.lock();
    if (rq == nullptr || rq->_closed.load(butil::memory_order_acquire)) {
        return nullptr;
    }
    auto session = rq->_read_session.get();
    int error = 0;
    {
        std::lock_guard<bthread::Mutex> lock(session->_mutex);
        if (session->_closed || session->_timer_context != context.get()) {
            return nullptr;
        }
        session->_timer_id = 0;
        session->_timer_context = nullptr;
        int64_t now = butil::gettimeofday_us();
        int64_t due = session->NextDeadline(now);
        if (due <= now) {
            error = ETIMEDOUT;
        } else if (due != INT64_MAX) {
            error = session->ArmTimer(due);
        }
    }
    if (error != 0) {
        socket->SetFailed(error, "Timed out waiting for RDMA READ progress");
    }
    return nullptr;
}

int RqConnection::ReadSession::SetupWrite(size_t attachment_size, butil::IOBuf* data) {
    ReadFrame frame;
    if (!SelectReadSuffix(*data, attachment_size, _remote_read_min_size,
                          _remote_read_max_size, FLAGS_rdma_read_min_avg_segment,
                          _remote_max_read_segments, &frame)) {
        return 0;
    }
    if (_next_id == UINT64_MAX) {
        std::lock_guard<bthread::Mutex> lock(_mutex);
        return _closed ? EPIPE : EOVERFLOW;
    }
    frame.transfer_id = _next_id + 1;
    butil::IOBuf wire;
    int rc = AppendReadFrameHeader(frame, &wire);
    if (rc != 0) {
        return rc;
    }
    data->cutn(&wire, frame.inline_size);
    {
        std::lock_guard<bthread::Mutex> lock(_mutex);
        int64_t due = butil::gettimeofday_us() + int64_t(FLAGS_rdma_read_timeout_ms) * 1000;
        rc = _closed ? EPIPE : ArmTimer(due);
        if (rc == 0) {
            _next_id = frame.transfer_id;
            Publication& entry = _published[_next_id];
            entry.source.swap(*data);
            entry.deadline_us = due;
            _published_deadline_us = std::min(_published_deadline_us, due);
            _rq._socket->_unwritten_bytes.fetch_add(
                    attachment_size, butil::memory_order_relaxed);
        }
    }
    if (rc != 0) {
        // Restore the original RPC prefix and attachment on a failed publication.
        wire.pop_front(frame.header_size);
        wire.append(data->movable());
    }
    data->swap(wire);
    return rc;
}

int RqConnection::ReadSession::HandleReadResults(uint32_t kind, const void* data, size_t bytes) {
    if (kind != READ_DONE_IMM && kind != READ_REJECTED_IMM) {
        errno = EPROTO;
        return -1;
    }
    size_t record_size = ReadResultSize(kind);
    if (bytes == 0 || bytes % record_size != 0) {
        errno = EPROTO;
        return -1;
    }
    auto record = static_cast<const char*>(data);
    for (size_t offset = 0; offset < bytes; offset += record_size) {
        uint64_t id;
        memcpy(&id, record + offset, sizeof(id));
        uint32_t error = 0;
        if (kind == READ_REJECTED_IMM) {
            memcpy(&error, record + offset + sizeof(id), sizeof(error));
            error = butil::NetToHost32(error);
            if (error == 0 || error > INT_MAX) {
                errno = EPROTO;
                return -1;
            }
        }
        if (ReleasePublication(butil::NetToHost64(id), static_cast<int>(error)) != 0) {
            return -1;
        }
    }
    return 0;
}

int RqConnection::ReadSession::ReleasePublication(uint64_t id, int peer_error) {
    // Destruction may call a user deleter. Keep the source alive outside _mutex.
    Publication released;
    {
        std::lock_guard<bthread::Mutex> lock(_mutex);
        auto entry = _closed ? nullptr : _published.seek(id);
        if (entry == nullptr) {
            errno = EPROTO;
            return -1;
        }
        // Leave expired sources pinned and charged for connection failure cleanup.
        if (butil::gettimeofday_us() >= entry->deadline_us) {
            errno = ETIMEDOUT;
            return -1;
        }
        _rq._socket->CancelUnwrittenBytes(entry->source.size());
        _published.erase(id, &released);
        if (_published.empty()) {
            _published_deadline_us = INT64_MAX;
        }
    }
    if (peer_error != 0) {
        LOG_EVERY_SECOND(WARNING) << "Peer rejected RDMA READ on " << *_rq._socket
                                  << ", transfer_id=" << id << ", errno=" << peer_error
                                  << " (" << berror(peer_error) << ')';
    }
    return 0;
}

int RqConnection::ReadSession::Admit(ReadFrame* frame) {
    if (frame->attachment_size > _local_read_max_size) {
        return EPROTO;
    }
    auto recv = std::make_shared<Receive>();
    recv->id = frame->transfer_id;
    recv->inline_size = frame->inline_size;
    recv->attachment_size = frame->attachment_size;
    recv->rpc_header = frame->rpc_header;
    bool full;
    bool fits;
    {
        std::lock_guard<bthread::Mutex> lock(_mutex);
        int rc = BeginReceiveWait();
        if (rc != 0) {
            return rc;
        }
        recv->deadline_us = _receive_deadline_us;
        full = _receives.size() + _pending_read_results.size() >= FLAGS_rdma_read_max_receives;
        // A detached waiter can retain its entire inline RPC while later frames
        // pass. Immediate allocations do not need this reservation.
        uint64_t budget = uint64_t(_rq._remote_window_capacity) * g_rdma_recv_block_size;
        fits = recv->inline_size <= budget && _pending_inline_bytes <= budget - recv->inline_size;
    }
    bool waiting = false;
    if (!full) {
        recv->allocation = _target_allocator->Allocate(frame->attachment_size, _rq._sid);
        if (!recv->allocation.valid()) {
            return EINVAL;
        }
        waiting = !recv->allocation.ReadyOrArm(_wake_read);
    }
    if (full || (waiting && !fits)) {
        // Drop an over-budget waiter before retaining the receive for its inline RPC.
        recv->allocation.Abandon();
        std::lock_guard<bthread::Mutex> lock(_mutex);
        if (_closed || butil::gettimeofday_us() >= recv->deadline_us) {
            return _closed ? EPIPE : ETIMEDOUT;
        }
        recv->attachment.allocation_error = ENOBUFS;
        _pending_read_results.push_back({recv->id, ENOBUFS});
        _current_receive = std::move(recv);
        return 0;
    }

    recv->remote = std::move(frame->segments);
    {
        std::lock_guard<bthread::Mutex> lock(_mutex);
        if (_closed || butil::gettimeofday_us() >= recv->deadline_us) {
            return _closed ? EPIPE : ETIMEDOUT;
        }
        // Fail must find every dispatched message, including one whose
        // allocation has not completed. Keep posted DMA here until fenced.
        _receives[recv->id] = recv;
        if (waiting) {
            _pending_allocations.push_back(recv);
            _pending_inline_bytes += recv->inline_size;
        }
    }
    _current_receive = recv;
    return waiting ? 0 : ResolveAllocation(recv.get());
}

int RqConnection::ReadSession::ResumeAllocations(size_t* new_bytes) {
    std::list<std::shared_ptr<Receive>> ready;
    {
        std::lock_guard<bthread::Mutex> lock(_mutex);
        if (_closed) {
            return EPIPE;
        }
        for (auto it = _pending_allocations.begin(); it != _pending_allocations.end();) {
            auto current = it++;
            if ((*current)->allocation.ready()) {
                _pending_inline_bytes -= (*current)->inline_size;
                ready.splice(ready.end(), _pending_allocations, current);
            }
        }
    }
    int rc = 0;
    for (auto& recv : ready) {
        if (rc != 0) {
            // Fail can cancel only allocations still on the session's list.
            recv->allocation.Abandon();
            continue;
        }
        rc = ResolveAllocation(recv.get());
        if (rc == 0 && new_bytes && recv->attachment.deliver_attachment &&
            !recv->attachment.allocation_error) {
            *new_bytes += recv->attachment_size;
        }
    }
    return rc;
}

int RqConnection::ReadSession::ResolveAllocation(Receive* recv) {
    auto remote = std::move(recv->remote);
    ReadTarget target;
    int rc = recv->allocation.Take(&target);
    if (rc < 0) {
        return -rc;
    }
    std::vector<ibv_sge> local;
    if (rc == 0) {
        if (target.size() != recv->attachment_size) {
            return EINVAL;
        }
        size_t blocks = target.backing_block_num();
        local.reserve(blocks);
        for (size_t i = 0; i < blocks; ++i) {
            auto seg = target.SegmentAt(i);
            if (!seg.data) {
                return EINVAL;
            }
            local.push_back({reinterpret_cast<uintptr_t>(seg.data), seg.length, seg.lkey});
        }
    }
    {
        std::lock_guard<bthread::Mutex> lock(_mutex);
        if (_closed || butil::gettimeofday_us() >= recv->deadline_us) {
            return _closed ? EPIPE : ETIMEDOUT;
        }
        if (rc != 0) {
            recv->attachment.allocation_error = rc;
            _pending_read_results.push_back({recv->id, rc});
            _receives.erase(recv->id);
        } else {
            recv->attachment.data.swap(target);
        }
    }
    if (rc != 0) {
        // The message may already be waiting on its attachment. A refusal
        // reaches its protocol handler even though no READ was posted.
        recv->attachment.Finish(0);
        return 0;
    }
    // A partial post can leave DMA in flight. The receive table already owns
    // the target and keeps it until completion or QP teardown.
    return SubmitRead(recv->id, std::move(remote), std::move(local)) == 0 ? 0 : errno;
}

int RqConnection::ReadSession::SubmitRead(uint64_t id, std::vector<RemoteReadSegment> remote,
                                          std::vector<ibv_sge> local) {
    if (id == 0 || remote.empty() || local.empty()) {
        errno = EINVAL;
        return -1;
    }
    uint64_t remote_bytes = 0;
    uint64_t local_bytes = 0;
    for (auto& segment : remote) {
        if (segment.length == 0 || segment.length - 1 > UINT64_MAX - segment.address) {
            errno = EPROTO;
            return -1;
        }
        remote_bytes += segment.length;
    }
    for (auto& segment : local) {
        if (segment.length == 0 || segment.length - 1 > UINT64_MAX - segment.addr) {
            errno = EINVAL;
            return -1;
        }
        local_bytes += segment.length;
    }
    if (remote_bytes != local_bytes) {
        errno = EPROTO;
        return -1;
    }
    _pending_reads.push_back({id, std::move(remote), std::move(local)});
    return PostPendingReads();
}

int RqConnection::ReadSession::PostPendingReads() {
    if (_pending_reads.empty() || _read_inflight >= _rq._read_depth) {
        return 0;
    }
    size_t available = _rq._read_depth - _read_inflight;
    uint32_t max_sge = _rq._resource->max_read_sge;
    butil::StackVector<ibv_send_wr, 8> wrs;
    butil::StackVector<ibv_sge, 256> sges;
    do {
        auto& transfer = _pending_reads.front();
        wrs->clear();
        sges->clear();
        while (wrs->size() < available && transfer.remote_index < transfer.remote.size()) {
            auto& remote = transfer.remote[transfer.remote_index];
            wrs->emplace_back();
            auto& wr = wrs->back();
            wr.wr_id = READ_BATCH_WR;
            wr.opcode = IBV_WR_RDMA_READ;
            wr.wr.rdma.remote_addr = remote.address;
            wr.wr.rdma.rkey = remote.rkey;
            uint32_t limit = std::min(remote.length, _rq._resource->max_read_message_size);
            uint32_t wr_bytes = 0;
            while (wr_bytes < limit && static_cast<uint32_t>(wr.num_sge) < max_sge) {
                auto& local = transfer.local[transfer.local_index];
                uint32_t n = std::min(limit - wr_bytes, local.length);
                sges->push_back({local.addr, n, local.lkey});
                ++wr.num_sge;
                wr_bytes += n;
                local.length -= n;
                if (local.length == 0) {
                    ++transfer.local_index;
                } else {
                    local.addr += n;
                }
            }
            remote.length -= wr_bytes;
            if (remote.length == 0) {
                ++transfer.remote_index;
            } else {
                remote.address += wr_bytes;
            }
        }
        // Link after both vectors have finished growing. Small batches can
        // stay on the stack even when the QP supports a much larger depth.
        auto sg = sges->data();
        for (auto& wr : wrs.container()) {
            wr.sg_list = sg;
            sg += wr.num_sge;
            wr.next = &wr + 1;
        }
        wrs->back().next = nullptr;
        wrs->back().send_flags = IBV_SEND_SIGNALED;
        ibv_send_wr* bad = nullptr;
        int rc = ibv_post_send(_rq._resource->qp, wrs->data(), &bad);
        if (rc != 0) {
            // A prefix can already be in flight. The session retains all
            // targets until the endpoint resets/destroys this QP.
            errno = rc;
            return -1;
        }
        uint64_t completed_id = transfer.remote_index == transfer.remote.size() ? transfer.id : 0;
        auto nwr = static_cast<uint32_t>(wrs->size());
        _posted_batches.push_back({completed_id, nwr});
        _read_inflight += nwr;
        available -= nwr;
        if (completed_id != 0) {
            _pending_reads.pop_front();
        }
    } while (available != 0 && !_pending_reads.empty());
    return 0;
}

int RqConnection::ReadSession::CompleteReadBatch(uint64_t wr_id) {
    if (wr_id != READ_BATCH_WR || _posted_batches.empty()) {
        errno = EPROTO;
        return -1;
    }
    auto batch = _posted_batches.front();
    _posted_batches.pop_front();
    _read_inflight -= batch.count;
    if (batch.completed_id != 0) {
        std::shared_ptr<Receive> recv;
        {
            std::lock_guard<bthread::Mutex> lock(_mutex);
            if (_closed || _receives.erase(batch.completed_id, &recv) == 0) {
                errno = EPROTO;
                return -1;
            }
        }
        recv->attachment.Finish(0);
        _pending_read_results.push_back({batch.completed_id, 0});
    }
    return PostPendingReads();
}

ssize_t RqConnection::ReadSession::SendReadResults(const ReadResult* results, size_t count) {
    if (count == 0 || _remote_control_credits == 0) {
        return 0;
    }
    size_t slot = 0;
    while (slot < MAX_CONTROL_SLOTS && _control_slots[slot].busy) {
        ++slot;
    }
    if (slot == MAX_CONTROL_SLOTS) {
        return 0;
    }
    bool rejected = results[0].error != 0;
    uint32_t kind = rejected ? READ_REJECTED_IMM : READ_DONE_IMM;
    size_t record_size = ReadResultSize(kind);
    size_t block_size = std::min(_rq._remote_recv_block_size, g_rdma_recv_block_size);
    size_t limit = std::min(count, block_size / record_size);
    if (limit == 0) {
        errno = EMSGSIZE;
        return -1;
    }
    // All records in a control WR have the layout selected by its immediate.
    size_t n = 1;
    while (n < limit && (results[n].error != 0) == rejected) {
        ++n;
    }
    uint32_t bytes = n * record_size;
    auto& payload = _control_slots[slot];
    if (payload.size() < bytes) {
        payload.clear();
        butil::IOBufAsZeroCopyOutputStream stream(&payload, bytes + IOBUF_BLOCK_HEADER_LEN);
        void* data = nullptr;
        int size = 0;
        if (!stream.Next(&data, &size)) {
            errno = ENOMEM;
            return -1;
        }
    }
    auto data = const_cast<char*>(payload.backing_block(0).data());
    for (size_t i = 0; i < n; ++i) {
        char* record = data + i * record_size;
        uint64_t id = butil::HostToNet64(results[i].id);
        memcpy(record, &id, sizeof(id));
        if (rejected) {
            uint32_t error = butil::HostToNet32(results[i].error);
            memcpy(record + sizeof(id), &error, sizeof(error));
        }
    }
    ibv_sge sge{};
    sge.addr = reinterpret_cast<uintptr_t>(data);
    sge.length = bytes;
    sge.lkey = payload.local_key();
    ibv_send_wr wr{};
    wr.sg_list = &sge;
    wr.num_sge = 1;
    wr.wr_id = READ_CONTROL_WR | slot;
    wr.opcode = IBV_WR_SEND_WITH_IMM;
    wr.imm_data = butil::HostToNet32(kind | _rq.TakeCredits());
    wr.send_flags = IBV_SEND_SOLICITED | IBV_SEND_SIGNALED;
    if (bytes <= _rq._resource->max_inline_data) {
        wr.send_flags |= IBV_SEND_INLINE;
    }
    ibv_send_wr* bad = nullptr;
    int rc = ibv_post_send(_rq._resource->qp, &wr, &bad);
    if (rc != 0) {
        errno = rc;
        return -1;
    }
    payload.busy = true;
    --_remote_control_credits;
    return n;
}

int RqConnection::ReadSession::CompleteReadControlSend(uint64_t wr_id) {
    auto slot = wr_id ^ READ_CONTROL_WR;
    if (slot >= MAX_CONTROL_SLOTS || !_control_slots[slot].busy) {
        errno = EPROTO;
        return -1;
    }
    _control_slots[slot].busy = false;
    return 0;
}

int RqConnection::ReadSession::FlushReadResults() {
    size_t sent = 0;
    ssize_t n = 0;
    while (sent < _pending_read_results.size()) {
        n = SendReadResults(_pending_read_results.data() + sent, _pending_read_results.size() - sent);
        if (n <= 0) {
            break;
        }
        sent += n;
    }
    _pending_read_results.erase(_pending_read_results.begin(), _pending_read_results.begin() + sent);
    return n < 0 ? -1 : 0;
}

int RqConnection::ReadSession::Progress(bool allocations_ready, ReadInputBatch* batch) {
    batch->parts.clear();
    batch->new_bytes = 0;
    batch->requires_message_boundary_at_end = false;
    // Posting results releases receive slots before the next frame tries admission.
    if (FlushReadResults() != 0) {
        return -1;
    }
    if (allocations_ready) {
        int rc = ResumeAllocations(&batch->new_bytes);
        if (rc != 0) {
            errno = rc;
            return -1;
        }
    }
    // A rejected READ can release its source as soon as admission finishes.
    if (DecodeFrames(&_rq._received, batch) != 0 ||
        (!_pending_read_results.empty() && FlushReadResults() != 0)) {
        return -1;
    }
    if (!_waiting_for_control && _held_data_credits != 0) {
        _rq._new_rq_wrs.fetch_add(_held_data_credits, butil::memory_order_relaxed);
        _held_data_credits = 0;
    }
    return _rq.SendAck(0);
}

int RqConnection::ReadSession::DecodeFrames(butil::IOBuf* wire, ReadInputBatch* batch) {
    for (;;) {
        if (_inline_left == 0) {
            if (_waiting_for_control && _pending_read_results.size() >= FLAGS_rdma_read_max_receives) {
                batch->requires_message_boundary_at_end = true;
                return 0;
            }
            _waiting_for_control = false;
            ReadFrame frame;
            int rc = ParseReadFrameHeader(*wire, RDMA_READ_MAX_SEGMENTS,
                                          FLAGS_max_body_size, &frame);
            if (rc == EAGAIN) {
                return 0;
            }
            if (rc != 0 || (frame.attachment_size != 0 && frame.transfer_id <= _last_remote_id)) {
                errno = rc != 0 ? rc : EPROTO;
                return -1;
            }
            if (frame.attachment_size != 0) {
                // Refusals also need a control record. Bound that backlog if
                // the peer has stopped receiving control messages. Leave the
                // next READ header on the wire until results can be posted.
                if (_pending_read_results.size() >= FLAGS_rdma_read_max_receives) {
                    if (FlushReadResults() != 0) {
                        return -1;
                    }
                    if (_pending_read_results.size() >= FLAGS_rdma_read_max_receives) {
                        std::lock_guard<bthread::Mutex> lock(_mutex);
                        rc = BeginReceiveWait();
                        if (rc != 0) {
                            errno = rc;
                            return -1;
                        }
                        _waiting_for_control = true;
                        batch->requires_message_boundary_at_end = true;
                        return 0;
                    }
                }
                rc = Admit(&frame);
                if (rc != 0) {
                    errno = rc;
                    return -1;
                }
                _last_remote_id = frame.transfer_id;
                wire->pop_front(frame.header_size);
            }
            _inline_left = frame.inline_size;
        }
        if (_current_receive == nullptr) {
            size_t n = std::min(_inline_left, wire->size());
            if (n != 0) {
                if (batch->parts.empty() || batch->parts.back().IsRead()) {
                    batch->parts.emplace_back();
                }
                wire->cutn(&batch->parts.back().data, n);
                batch->new_bytes += n;
                _inline_left -= n;
            }
            if (_inline_left != 0) {
                return 0;
            }
            continue;
        }

        // Deliver the inline prefix as a single RPC, including after rejection.
        size_t inline_size = _current_receive->inline_size;
        size_t received = std::min(inline_size, wire->size());
        if (received < inline_size) {
            size_t seen = inline_size - _inline_left;
            batch->new_bytes += received - seen;
            _inline_left = inline_size - received;
            batch->requires_message_boundary_at_end = true;
            return 0;
        }
        {
            std::lock_guard<bthread::Mutex> lock(_mutex);
            // The inline tail can arrive after expiry but before the timer runs.
            if (_closed || butil::gettimeofday_us() >= _receive_deadline_us) {
                errno = _closed ? EPIPE : ETIMEDOUT;
                return -1;
            }
            _receive_deadline_us = 0;
        }
        batch->parts.emplace_back();
        auto& part = batch->parts.back();
        wire->cutn(&part.data, inline_size);
        auto recv = std::move(_current_receive);
        part.attachment_size = recv->attachment_size;
        part.rpc_header = recv->rpc_header;
        auto& attachment = recv->attachment;
        part.allocation_error = attachment.allocation_error;
        if (!part.allocation_error) {
            if (attachment.data.empty()) {
                // Only the message worker will append the target to its payload.
                attachment.deliver_attachment = true;
            } else {
                part.data.append(attachment.data);
                batch->new_bytes += part.attachment_size;
            }
            // Alias the embedded attachment so the message shares ownership of the Receive.
            part.ready = {recv, &attachment};
        }
        batch->new_bytes += _inline_left;
        _inline_left = 0;
    }
}

void RqConnection::ReadSession::Fail(int error) {
    std::list<std::shared_ptr<Receive>> pending;
    {
        std::lock_guard<bthread::Mutex> lock(_mutex);
        if (_closed) {
            return;
        }
        _closed = true;
        pending.swap(_pending_allocations);
        _pending_inline_bytes = 0;
        CancelTimer();
    }
    for (auto& recv : pending) {
        recv->allocation.Abandon();
    }
    // Both tables are immutable after close and pin their buffers until QP teardown.
    for (auto& p : _published) {
        _rq._socket->CancelUnwrittenBytes(p.second.source.size());
    }
    for (auto& r : _receives) {
        r.second->attachment.Finish(error);
    }
}

void RqConnection::ReadSession::RetainDmaBuffers(butil::IOBuf* pinned) {
    // Called during QP teardown after Fail() has frozen both tables.
    DCHECK(_closed);
    // A posted non-inline READ result can still DMA from its control slot.
    for (auto& slot : _control_slots) {
        if (slot.busy) {
            pinned->append(slot);
        }
    }
    for (auto& publication : _published) {
        pinned->append(publication.second.source);
    }
    for (auto& receive : _receives) {
        pinned->append(receive.second->attachment.data);
    }
}

} // namespace rdma
} // namespace brpc
#endif
