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

#ifndef BRPC_TEST_RDMA_READ_VERBS_TEST_H
#define BRPC_TEST_RDMA_READ_VERBS_TEST_H

#include <initializer_list>
#include <gflags/gflags.h>
#include "bthread/unstable.h"
#include "butil/memory/scope_guard.h"
#include "butil/sys_byteorder.h"
#include "brpc/rdma/rdma_handshake.h"
#include "brpc/rdma/rdma_helper.h"
#include "brpc/rdma/rdma_read_session.h"
#include "rdma_read_test_helper.h"
#include "rdma_test_helper.h"

namespace brpc {
DECLARE_bool(rdma_test_enable);
namespace rdma {
extern int (*IbvModifyQp)(ibv_qp*, ibv_qp_attr*, ibv_qp_attr_mask);
extern int (*IbvDestroyQp)(ibv_qp*);
extern uint32_t g_rdma_recv_block_size;
}  // namespace rdma
namespace rdma_test {

class RdmaReadVerbsTest : public ::testing::Test {
protected:
    using ReadResult = rdma::RqConnection::ReadSession::ReadResult;
    struct Posted {
        uint64_t id;
        ibv_wr_opcode opcode;
        uint32_t flags;
        uint32_t imm;
        uint64_t remote_address;
        uint32_t rkey;
        std::vector<ibv_sge> destination;
    };

    static void ExpectReadResults(const Posted& wr, std::initializer_list<ReadResult> results) {
        ASSERT_NE(0u, results.size());
        EXPECT_EQ(IBV_WR_SEND_WITH_IMM, wr.opcode);
        EXPECT_EQ(results.begin()->error ? 0x90000000u : 0x80000000u, wr.imm & 0xf0000000u);
        std::vector<uint32_t> payload;
        for (auto result : results) {
            payload.push_back(butil::HostToNet32(result.id >> 32));
            payload.push_back(butil::HostToNet32(static_cast<uint32_t>(result.id)));
            if (result.error) {
                payload.push_back(butil::HostToNet32(result.error));
            }
        }
        ASSERT_EQ(1u, wr.destination.size());
        ASSERT_EQ(payload.size() * sizeof(uint32_t), wr.destination[0].length);
        EXPECT_EQ(0, memcmp(payload.data(), reinterpret_cast<void*>(wr.destination[0].addr),
                            wr.destination[0].length));
    }

    static int PostSend(ibv_qp* qp, ibv_send_wr* first, ibv_send_wr** bad) {
        auto self = static_cast<RdmaReadVerbsTest*>(qp->qp_context);
        for (ibv_send_wr* wr = first; wr != nullptr; wr = wr->next) {
            if (static_cast<int>(self->posted.size()) == self->fail_at) {
                *bad = wr;
                return self->post_error;
            }
            Posted posted{wr->wr_id, wr->opcode, wr->send_flags, butil::NetToHost32(wr->imm_data),
                          wr->wr.rdma.remote_addr, wr->wr.rdma.rkey, {}};
            if (wr->num_sge != 0) {
                posted.destination.assign(wr->sg_list, wr->sg_list + wr->num_sge);
            }
            self->posted.push_back(posted);
        }
        return 0;
    }

    static int PostRecv(ibv_qp*, ibv_recv_wr*, ibv_recv_wr**) { return 0; }

    int HoldPage() {
        auto next = allocator->Allocate(1, 0);
        return WaitUntil([&] { return next.ready(); }) ? next.Take(&held_page) : ETIMEDOUT;
    }

    void ReleaseAwaitedPage(rdma::ReadTarget* held) {
        rq->_read_wakeup.store(false, butil::memory_order_relaxed);
        held->clear();
        ASSERT_TRUE(WaitUntil([&] { return rq->_read_wakeup.load(butil::memory_order_acquire); }));
    }

    void Receive(const butil::IOBuf& wire) {
        ASSERT_LE(wire.size(), sizeof(recv_buffer));
        ASSERT_EQ(wire.size(), wire.copy_to(recv_buffer, wire.size()));
        ibv_wc completion{};
        completion.opcode = IBV_WC_RECV;
        completion.byte_len = wire.size();
        ASSERT_EQ(static_cast<ssize_t>(wire.size()), rq->HandleCompletion(completion));
    }

    void SetUp() override {
        if (FLAGS_rdma_test_enable) {
            rdma::GlobalRdmaInitializeOrDie();
        }
        allocator = CreateReadTargetPool(1);
        ASSERT_NE(nullptr, allocator);
        ASSERT_EQ(0, HoldPage());
        rdma::FLAGS_rdma_read_min_size = 64 * 1024;
        SocketOptions options;
        options.socket_mode = SOCKET_MODE_RDMA;
        SocketId socket_id;
        ASSERT_EQ(0, Socket::Create(options, &socket_id));
        ASSERT_EQ(0, Socket::Address(socket_id, &socket));
        ep = RdmaTransportOf(socket)->GetRdmaEp();
        qp.qp_context = this;
        qp.context = &context;
        context.ops.post_send = PostSend;
        context.ops.post_recv = PostRecv;
        resource.qp = &qp;
        resource.max_read_sge = 2;
        resource.max_read_message_size = 10;
        remote.rq_size = 16;
        remote.sq_size = 16;
        remote.block_size = 1024;
        remote.read_depth = 3;
        remote.max_read_segments = 7;
        remote.read_min_size = 128 * 1024;
        remote.read_max_size = 1024 * 1024;
        resource.read_wr_capacity = 2;
        saved_recv_block_size = rdma::g_rdma_recv_block_size;
        rdma::g_rdma_recv_block_size = sizeof(recv_buffer);
        ASSERT_EQ(0, AttachRq(2));
    }

    int AttachRq(uint16_t local_read_depth) {
        if (rq != nullptr) {
            rq->_resource = nullptr;
            ep->Reset();
        }
        rq = std::make_shared<rdma::RqConnection>(socket.get());
        ep->_connection = rq;
        rq->_receiving_enabled = true;
        rq->_resource = &resource;
        rq->_sq_size = remote.sq_size;
        rq->_rq_size = remote.rq_size;
        rq->_read_depth = local_read_depth;
        rq->_rbuf.resize(rq->_rq_size);
        rq->_rbuf_data.resize(rq->_rq_size, recv_buffer);
        uint32_t local_max = rdma::MaxReadAttachmentSize(allocator->MaxReadSize());
        return rq->ApplyRemoteHello(remote, {allocator, local_max});
    }

    void TearDown() override {
        rdma::g_rdma_recv_block_size = saved_recv_block_size;
        if (rq != nullptr) {
            rq->_resource = nullptr;
            ep->Reset();
        }
        resource.qp = nullptr;
        if (socket != nullptr) {
            socket->SetFailed();
        }
    }

    static int DestroyWithOutstandingTarget(ibv_qp* qp) {
        auto self = static_cast<RdmaReadVerbsTest*>(qp->qp_context);
        EXPECT_FALSE(self->allocator->Allocate(1, 0).ready());
        self->qp_destroyed = true;
        return 0;
    }

    void CheckDmaBuffersAlive() {
        EXPECT_FALSE(source_lifetime.expired());
        if (rq->one_sided_enabled()) {
            EXPECT_FALSE(target_lifetime.expired());
            EXPECT_FALSE(control_lifetime.expired());
        }
    }

    static int FailFirstDestroy(ibv_qp* qp) {
        auto self = static_cast<RdmaReadVerbsTest*>(qp->qp_context);
        self->CheckDmaBuffersAlive();
        return (++self->destroy_attempts == 1) ? EBUSY : 0;
    }

    static int TryReset(ibv_qp* qp, ibv_qp_attr* attr, ibv_qp_attr_mask mask) {
        auto self = static_cast<RdmaReadVerbsTest*>(qp->qp_context);
        EXPECT_EQ(IBV_QPS_RESET, attr->qp_state);
        EXPECT_EQ(IBV_QP_STATE, mask);
        self->CheckDmaBuffersAlive();
        return self->reset_error;
    }

    void VerifyDestroyFailure(int reset_status) {
        // Use a heap QP for the deliberately retained double-fault case.
        auto test_qp = new ibv_qp{};
        test_qp->qp_context = this;
        test_qp->context = &context;
        rq->_resource = new rdma::RdmaResource;
        rq->_resource->qp = test_qp;
        rq->_resource->max_inline_data = 0;
        // Leave a non-inline READ_DONE outstanding, with an observable payload lifetime.
        auto payload = std::make_shared<uint64_t>(0);
        control_lifetime = payload;
        auto& slot = rq->_read_session->_control_slots[0];
        ASSERT_EQ(0, slot.append_user_data_with_rdma_keys(
                payload.get(), sizeof(*payload), [payload](void*) {}, {17, 0},
                butil::IOBuf::RdmaAccess::LOCAL_ONLY));
        ReadResult result{1, 0};
        ASSERT_EQ(1, rq->_read_session->SendReadResults(&result, 1));
        ASSERT_EQ(1u, posted.size());
        EXPECT_EQ(0u, posted.front().flags & IBV_SEND_INLINE);
        ASSERT_EQ(1u, posted.front().destination.size());
        EXPECT_EQ(reinterpret_cast<uintptr_t>(payload.get()),
                  posted.front().destination[0].addr);
        payload.reset();

        auto storage = std::make_shared<std::vector<char>>(30);
        target_lifetime = storage;
        auto receive = std::make_shared<rdma::RqConnection::ReadSession::Receive>();
        ASSERT_EQ(0, receive->attachment.data.append_user_data(
            storage->data(), 30, [storage](void*) {}));
        rq->_read_session->_receives[2] = receive;
        storage.reset();
        auto source = std::make_shared<char>('s');
        source_lifetime = source;
        ASSERT_EQ(0, rq->_read_session->_published[1].source.append_user_data(
                source.get(), 1, [source](void*) {}));
        socket->_unwritten_bytes.fetch_add(1);
        source.reset();

        // Socket failure settles the charge once. The QP can still DMA until
        // destroy or reset succeeds, including from the outstanding control slot.
        auto last_write = socket->_last_writetime_us.load();
        ASSERT_EQ(0, socket->SetFailed(ECONNRESET, "test disconnect"));
        rq->_read_session->Fail(EPIPE);
        EXPECT_EQ(ECONNRESET, receive->attachment.Wait());
        receive.reset();
        EXPECT_EQ(-1, rq->_read_session->ReleasePublication(1, 0));
        EXPECT_EQ(EPROTO, errno);
        EXPECT_EQ(0, socket->_unwritten_bytes.load());
        EXPECT_EQ(last_write, socket->_last_writetime_us.load());
        reset_error = reset_status;
        auto destroy = rdma::IbvDestroyQp;
        auto modify = rdma::IbvModifyQp;
        auto restore = butil::MakeScopeGuard([destroy, modify] {
            rdma::IbvDestroyQp = destroy;
            rdma::IbvModifyQp = modify;
        });
        rdma::IbvDestroyQp = FailFirstDestroy;
        rdma::IbvModifyQp = TryReset;
        ep->Reset();
        EXPECT_EQ(0, socket->_unwritten_bytes.load());
        EXPECT_EQ(nullptr, ep->_connection);
        EXPECT_EQ(nullptr, rq->_read_session);
        if (reset_error == 0) {
            EXPECT_EQ(2, destroy_attempts);
            EXPECT_TRUE(target_lifetime.expired());
            EXPECT_TRUE(control_lifetime.expired());
            EXPECT_TRUE(source_lifetime.expired());
            delete test_qp;
        } else {
            EXPECT_EQ(1, destroy_attempts);
            EXPECT_FALSE(target_lifetime.expired());
            EXPECT_FALSE(control_lifetime.expired());
            EXPECT_FALSE(source_lifetime.expired());
            test_qp->qp_context = nullptr;
            test_qp->context = nullptr;
        }
    }

    enum class InlineTail { ON_TIME, MISSING, LATE };
    void CheckReadDoneBeforeInlineTail(InlineTail tail);
    void RunDelayedReadTimer() {
        auto session = rq->_read_session.get();
        // The test moved the transfer deadline into the past. Dispatch the
        // original timer now, after the completion that raced with it.
        ASSERT_EQ(0, bthread_timer_del(session->_timer_id));
        session->RunTimeout(session->_timer_context);
        EXPECT_TRUE(socket->Failed());
        EXPECT_EQ(ETIMEDOUT, socket->non_zero_error_code());
    }

    int ReceiveControl(uint32_t imm, uint32_t bytes) {
        ibv_wc wc{};
        wc.opcode = IBV_WC_RECV;
        wc.wc_flags = IBV_WC_WITH_IMM;
        wc.imm_data = butil::HostToNet32(imm);
        wc.byte_len = bytes;
        return rq->HandleCompletion(wc);
    }

    int ReceiveReadResult(uint64_t id, uint16_t data_credits, int error) {
        uint64_t wire_id = butil::HostToNet64(id);
        memcpy(recv_buffer, &wire_id, sizeof(wire_id));
        if (error) {
            uint32_t reason = butil::HostToNet32(error);
            memcpy(recv_buffer + sizeof(wire_id), &reason, sizeof(reason));
            return ReceiveControl(0x90000000u | data_credits, sizeof(wire_id) + sizeof(reason));
        }
        return ReceiveControl(0x80000000u | data_credits, sizeof(wire_id));
    }

    int ReturnControlCredits(uint16_t n) {
        return ReceiveControl(static_cast<uint32_t>(n) << 16, 0);
    }

    GFLAGS_NAMESPACE::FlagSaver restore_flags;
    SocketUniquePtr socket;
    rdma::RdmaEndpoint* ep{nullptr};
    std::shared_ptr<rdma::RqConnection> rq;
    std::shared_ptr<rdma::BuddyReadTargetAllocator> allocator;
    rdma::ReadTarget held_page;
    rdma::RdmaResource resource;
    rdma::ParsedHello remote{};
    ibv_context context{};
    ibv_qp qp{};
    uint32_t saved_recv_block_size{0};
    char recv_buffer[1024]{};
    int fail_at{-1};
    int post_error{ENOMEM};
    bool qp_destroyed{false};
    int destroy_attempts{0};
    int reset_error{0};
    std::weak_ptr<void> target_lifetime;
    std::weak_ptr<void> source_lifetime;
    std::weak_ptr<void> control_lifetime;
    std::vector<Posted> posted;
};

}  // namespace rdma_test
}  // namespace brpc

#endif  // BRPC_TEST_RDMA_READ_VERBS_TEST_H
