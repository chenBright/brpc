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
#include <chrono>
#include <future>
#include <mutex>
#include <thread>
#include <gflags/gflags.h>
#include "brpc/policy/baidu_rpc_meta.pb.h"
#include "brpc/policy/baidu_rpc_protocol.h"
#include "brpc/policy/rpc_message_with_attachment.h"
#include "brpc/rdma/rdma_endpoint.h"
#include "brpc/rdma/rdma_handshake.h"
#include "brpc/rdma/rdma_read_session.h"
#include "brpc/rdma_transport.h"
#include "brpc/server.h"
#include "bthread/unstable.h"
#include "butil/memory/scope_guard.h"
#include "butil/raw_pack.h"
#include "rdma_read_test_helper.h"

namespace brpc {
namespace rdma {
DECLARE_uint32(rdma_read_timeout_ms);
DECLARE_uint32(rdma_read_max_receives);
namespace {

TEST(RdmaReadSessionTest, baidu_message_pool_clears_fields_on_reuse) {
    auto first = policy::RpcMessageWithAttachment::Get();
    ASSERT_NE(nullptr, first);
    first->meta.append("meta");
    first->payload.append("payload");
    first->rdma_read_attachment_size = 16;
    first->rdma_read_allocation_error = EAGAIN;
    first->attachment_ready = std::make_shared<ReadAttachmentReady>();
    std::weak_ptr<ReadAttachmentReady> ready = first->attachment_ready;
    first->Destroy();
    EXPECT_TRUE(ready.expired());

    DestroyingPtr<policy::RpcMessageWithAttachment> reused(policy::RpcMessageWithAttachment::Get());
    EXPECT_TRUE(reused->meta.empty());
    EXPECT_TRUE(reused->payload.empty());
    EXPECT_EQ(0u, reused->rdma_read_attachment_size);
    EXPECT_EQ(0, reused->rdma_read_allocation_error);
    EXPECT_EQ(nullptr, reused->attachment_ready);
}

TEST(RdmaReadSessionTest, unrepresentable_attachment_size_clears_write_hint) {
    Socket::WriteOptions options;
    EXPECT_EQ(0u, options.attachment_size);
    options.set_attachment_size(INT32_MAX);
    EXPECT_EQ(static_cast<uint32_t>(INT32_MAX), options.attachment_size);
    options.set_attachment_size(size_t{INT32_MAX} + 1);
    EXPECT_EQ(0u, options.attachment_size);
    options.set_attachment_size(SIZE_MAX);
    EXPECT_EQ(0u, options.attachment_size);
}

TEST(RdmaReadSessionTest, invalid_meta_applies_caller_socket_policy) {
    Server server;
    policy::RpcMeta wrong_size;
    wrong_size.set_attachment_size(15);
    auto verify = +[](InputMessageBase* input) {
        DestroyingPtr<InputMessageBase> msg(input);
        EXPECT_FALSE(policy::VerifyRpcRequest(msg.get()));
    };
    for (auto process : {verify, policy::ProcessRpcRequest, policy::ProcessRpcResponse}) {
        struct {
            uint32_t read_size;
            std::string encoded;
            int expected_error;
        } cases[] = {
            {16, wrong_size.SerializeAsString(), EPROTO},
            {16, "\xff", EPROTO},
            {0, "\xff", process == policy::ProcessRpcRequest ? EREQUEST : 0},
        };
        for (auto& test : cases) {
            SocketId sid;
            ASSERT_EQ(0, Socket::Create(SocketOptions(), &sid));
            SocketUniquePtr socket;
            ASSERT_EQ(0, Socket::Address(sid, &socket));
            BRPC_SCOPE_EXIT { socket->SetFailed(); };
            DestroyingPtr<policy::RpcMessageWithAttachment> msg(policy::RpcMessageWithAttachment::Get());
            ASSERT_EQ(0, msg->meta.append(test.encoded));
            msg->rdma_read_attachment_size = test.read_size;
            msg->_arg = &server;
            socket->ReAddress(&msg->_socket);
            socket->PostponeEOF();
            if (test.read_size != 0) {
                msg->attachment_ready = std::make_shared<ReadAttachmentReady>();
                msg->attachment_ready->Finish(EIO);
            }
            process(msg.release());
            EXPECT_EQ(test.expected_error, socket->Failed() ? socket->non_zero_error_code() : 0);
        }
    }
}

// Negotiate the private-RQ session without creating a hardware QP. These
// tests drive publication and admission only, stopping before the first WR.
void NegotiateRead(RqConnection* rq) {
    auto allocator = rdma_test::CreateReadTargetPool(1);
    RdmaResource resource;
    resource.read_wr_capacity = 1;
    rq->_resource = &resource;
    BRPC_SCOPE_EXIT { rq->_resource = nullptr; };
    rq->_read_depth = 1;
    ParsedHello remote{};
    remote.rq_size = 16;
    remote.sq_size = 16;
    remote.block_size = 1024;
    remote.read_depth = 1;
    remote.max_read_segments = 1;
    remote.read_min_size = 1;
    remote.read_max_size = allocator->MaxReadSize();
    ASSERT_EQ(0, rq->ApplyRemoteHello(remote, {std::move(allocator), remote.read_max_size}));
    ASSERT_NE(nullptr, rq->_read_session);
}

TEST(RdmaReadSessionTest, rejected_publication_preserves_rpc_and_attachment) {
    GFLAGS_NAMESPACE::FlagSaver flags;
    FLAGS_rdma_read_min_size = 1;
    SocketId sid;
    ASSERT_EQ(0, Socket::Create(SocketOptions(), &sid));
    SocketUniquePtr socket;
    ASSERT_EQ(0, Socket::Address(sid, &socket));
    BRPC_SCOPE_EXIT { socket->SetFailed(); };
    auto rq = std::make_shared<RqConnection>(socket.get());
    ASSERT_NO_FATAL_FAILURE(NegotiateRead(rq.get()));
    auto session = rq->_read_session.get();

    char header[12]{'P', 'R', 'P', 'C'};
    butil::RawPacker(header + 4).pack32(5).pack32(0);
    char attachment[] = "abc";
    butil::IOBuf rpc;
    ASSERT_EQ(0, rpc.append(header, sizeof(header)));
    ASSERT_EQ(0, rpc.append("pb", 2));
    ASSERT_EQ(0, rpc.append_user_data_with_rdma_keys(attachment, 3, [](void*) {}, {1, 7}));
    std::string original = rpc.to_string();

    session->_next_id = UINT64_MAX;
    EXPECT_EQ(EOVERFLOW, rq->SetupWrite(3, &rpc));
    ASSERT_EQ(original, rpc.to_string());
    session->_next_id = 0;
    session->Fail(ECONNRESET);
    EXPECT_EQ(EPIPE, rq->SetupWrite(3, &rpc));
    ASSERT_EQ(original, rpc.to_string());
    butil::StringPiece bytes;
    uint32_t rkey{};
    ASSERT_TRUE(rpc.backing_block_with_rkey(rpc.backing_block_num() - 1, &bytes, &rkey));
    EXPECT_EQ(&attachment[0], bytes.data());
    EXPECT_EQ(7u, rkey);
    EXPECT_TRUE(session->_published.empty());
    EXPECT_EQ(0, socket->_unwritten_bytes.load(butil::memory_order_relaxed));
}

TEST(RdmaReadSessionTest, contended_session_does_not_block_other_timers) {
    GFLAGS_NAMESPACE::FlagSaver flags;
    SocketId sid;
    ASSERT_EQ(0, Socket::Create(SocketOptions(), &sid));
    SocketUniquePtr socket;
    ASSERT_EQ(0, Socket::Address(sid, &socket));
    BRPC_SCOPE_EXIT { socket->SetFailed(); };
    auto rq = std::make_shared<RqConnection>(socket.get());
    ASSERT_NO_FATAL_FAILURE(NegotiateRead(rq.get()));
    auto session = rq->_read_session.get();

    auto signal = std::make_unique<std::promise<void>>();
    auto fired = signal->get_future();
    {
        std::lock_guard<bthread::Mutex> lock(session->_mutex);
        int64_t due = butil::gettimeofday_us();
        session->_receive_deadline_us = due;
        ASSERT_EQ(0, session->ArmTimer(due));
        // Both callbacks use the global timer thread. The later timer must
        // fire while processing the READ deadline still needs the held lock.
        bthread_timer_t timer;
        ASSERT_EQ(0, bthread_timer_add(&timer, butil::microseconds_to_timespec(due + 1000),
            [](void* arg) {
                std::unique_ptr<std::promise<void>> done(static_cast<std::promise<void>*>(arg));
                done->set_value();
            }, signal.get()));
        signal.release();
        EXPECT_EQ(std::future_status::ready, fired.wait_for(std::chrono::seconds(2)));
        EXPECT_FALSE(socket->Failed());
    }
    auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!socket->Failed() && std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_TRUE(socket->Failed());
}

TEST(RdmaReadSessionTest, earlier_publication_or_admission_rearms_running_timer) {
    GFLAGS_NAMESPACE::FlagSaver flags;
    FLAGS_rdma_read_min_size = 1;
    FLAGS_rdma_read_max_receives = 1;
    // All scenarios stop before posting any work request.
    enum Scenario { OLD_PUBLISHED, OLD_COMPLETED, ADMISSION_WAIT };
    for (auto scenario : {OLD_PUBLISHED, OLD_COMPLETED, ADMISSION_WAIT}) {
        SCOPED_TRACE(scenario);
        SocketOptions options;
        options.socket_mode = SOCKET_MODE_RDMA;
        SocketId sid;
        ASSERT_EQ(0, Socket::Create(options, &sid));
        SocketUniquePtr socket;
        ASSERT_EQ(0, Socket::Address(sid, &socket));
        BRPC_SCOPE_EXIT { socket->SetFailed(); };
        auto ep = static_cast<RdmaTransport*>(socket->_transport.get())->GetRdmaEp();
        auto rq = std::make_shared<RqConnection>(socket.get());
        ep->_connection = rq;
        ASSERT_NO_FATAL_FAILURE(NegotiateRead(rq.get()));
        auto session = rq->_read_session.get();
        auto publish = [&rq]() {
            policy::RpcMeta meta;
            meta.set_attachment_size(1);
            std::string encoded = meta.SerializeAsString();
            char header[12] = {'P', 'R', 'P', 'C'};
            butil::RawPacker(header + 4).pack32(encoded.size() + 1).pack32(encoded.size());
            static char payload = 'x';
            butil::IOBuf rpc;
            ASSERT_EQ(0, rpc.append(header, sizeof(header)));
            ASSERT_EQ(0, rpc.append(encoded));
            ASSERT_EQ(0, rpc.append_user_data_with_rdma_keys(&payload, 1, [](void*) {}, {1, 1}));
            ASSERT_EQ(0, rq->SetupWrite(1, &rpc));
        };
        FLAGS_rdma_read_timeout_ms = 30000;
        ASSERT_NO_FATAL_FAILURE(publish());
        ASSERT_EQ(1u, session->_published.size());
        // Take over the scheduled callback and deliver it after its replacement.
        std::unique_ptr<RqConnection::ReadSession::TimerContext> stale;
        bthread_timer_t replacement;
        {
            std::lock_guard<bthread::Mutex> lock(session->_mutex);
            ASSERT_EQ(0, bthread_timer_del(session->_timer_id));
            stale.reset(session->_timer_context);
            ASSERT_EQ(0, session->ArmTimer(butil::gettimeofday_us() + 10000000));
            replacement = session->_timer_id;
        }
        RqConnection::ReadSession::RunTimeout(stale.release());
        {
            std::lock_guard<bthread::Mutex> lock(session->_mutex);
            ASSERT_EQ(replacement, session->_timer_id);
        }
        if (scenario == OLD_COMPLETED) {
            ASSERT_EQ(0, session->ReleasePublication(1, 0));
            EXPECT_EQ(-1, session->ReleasePublication(1, 0));
            EXPECT_EQ(EPROTO, errno);
            EXPECT_EQ(0, socket->_unwritten_bytes.load(butil::memory_order_relaxed));
        }
        FLAGS_rdma_read_timeout_ms = 100;
        std::shared_ptr<rdma_test::DeferredReadAllocator> waiter;
        if (scenario == ADMISSION_WAIT) {
            waiter = std::make_shared<rdma_test::DeferredReadAllocator>();
            session->_target_allocator = waiter;
            ReadFrame frame;
            frame.transfer_id = 2;
            frame.attachment_size = 1;
            ASSERT_EQ(0, session->Admit(&frame));
        } else {
            ASSERT_NO_FATAL_FAILURE(publish());
        }

        auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!socket->Failed() && std::chrono::steady_clock::now() < until) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        ASSERT_TRUE(socket->Failed());
        EXPECT_EQ(ETIMEDOUT, socket->non_zero_error_code());
        if (waiter) {
            EXPECT_EQ(0, waiter->cancelled.timed_wait(butil::seconds_from_now(2)));
        }
    }
}

TEST(RdmaReadSessionTest, stale_grant_wakeup_and_timer_cannot_affect_replacement_rq) {
    auto stale = std::make_shared<rdma_test::DeferredReadAllocator>();
    auto current = std::make_shared<rdma_test::DeferredReadAllocator>();
    SocketOptions options;
    options.socket_mode = SOCKET_MODE_RDMA;
    SocketId sid;
    ASSERT_EQ(0, Socket::Create(options, &sid));
    SocketUniquePtr socket;
    ASSERT_EQ(0, Socket::Address(sid, &socket));
    BRPC_SCOPE_EXIT { socket->SetFailed(); };
    auto ep = static_cast<RdmaTransport*>(socket->_transport.get())->GetRdmaEp();
    auto begin = [&](std::shared_ptr<RqConnection> rq,
                     std::shared_ptr<rdma_test::DeferredReadAllocator> pool) {
        ep->_connection = rq;
        ASSERT_NO_FATAL_FAILURE(NegotiateRead(rq.get()));
        auto session = rq->_read_session.get();
        session->_target_allocator = std::move(pool);
        ReadFrame frame;
        frame.transfer_id = 1;
        frame.attachment_size = 1;
        ASSERT_EQ(0, session->Admit(&frame));
    };
    auto previous = std::make_shared<RqConnection>(socket.get());
    ASSERT_NO_FATAL_FAILURE(begin(previous, stale));
    // Keep a dispatched timeout alive across destruction of its session.
    ASSERT_EQ(0, bthread_timer_del(previous->_read_session->_timer_id));
    std::unique_ptr<RqConnection::ReadSession::TimerContext> late_timer(
        previous->_read_session->_timer_context);
    ep->Reset();
    EXPECT_EQ(nullptr, previous->_read_session);
    auto replacement = std::make_shared<RqConnection>(socket.get());
    ASSERT_NO_FATAL_FAILURE(begin(replacement, current));
    auto session = replacement->_read_session.get();
    ReadTarget late, target;
    auto pool = rdma_test::CreateReadTargetPool(2);
    ASSERT_TRUE(pool);
    ASSERT_EQ(0, pool->Allocate(1, 0).Take(&late));
    ASSERT_EQ(0, pool->Allocate(1, 0).Take(&target));
    stale->Grant(&late);
    EXPECT_FALSE(previous->_read_wakeup.load(butil::memory_order_acquire));
    EXPECT_FALSE(replacement->_read_wakeup.load(butil::memory_order_acquire));

    previous.reset();
    auto timer = session->_timer_id;
    RqConnection::ReadSession::RunTimeout(late_timer.release());
    EXPECT_FALSE(socket->Failed());
    EXPECT_EQ(timer, session->_timer_id);

    current->Grant(&target);
    EXPECT_TRUE(replacement->_read_wakeup.load(butil::memory_order_acquire));
}

}  // namespace
}  // namespace rdma
}  // namespace brpc

#endif  // BRPC_WITH_RDMA
