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
#include <algorithm>
#include <atomic>
#include <future>
#include <mutex>
#include <thread>
#include "bthread/countdown_event.h"
#include "bthread/unstable.h"
#include "rdma_read_verbs_test.h"

namespace brpc {
DECLARE_bool(usercode_in_coroutine);

namespace rdma {
DECLARE_bool(rdma_connect_srq);
extern ibv_mr* (*IbvRegMr)(ibv_pd*, void*, size_t, int);

}  // namespace rdma
}  // namespace brpc

namespace brpc {
namespace rdma_test {

TEST_F(RdmaReadVerbsTest, grant_does_not_run_idle_cq_on_releasing_thread) {
    GFLAGS_NAMESPACE::FlagSaver flags;
    FLAGS_usercode_in_coroutine = true;
    rdma::FLAGS_rdma_use_polling = false;

    // A page's last reference can be dropped while its owner holds a lock.
    struct Context : SocketUser {
        pthread_t releasing_thread{pthread_self()};
        butil::atomic<int> ran_inline{-1};
        void BeforeRecycle(Socket*) override { delete this; }
    };
    SocketOptions options;
    options.on_edge_triggered_events = [](Socket* s) {
        auto context = static_cast<Context*>(s->user());
        int progress = Socket::PROGRESS_INIT;
        while (s->MoreReadEvents(&progress)) {}
        context->ran_inline.store(pthread_equal(context->releasing_thread, pthread_self()) != 0,
                                  butil::memory_order_release);
    };
    int fds[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
    butil::fd_guard peer(fds[1]);
    butil::fd_guard fd(fds[0]);
    SocketId cq_sid;
    ASSERT_EQ(0, Socket::Create(options, &cq_sid));
    SocketUniquePtr cq;
    ASSERT_EQ(0, Socket::Address(cq_sid, &cq));
    rq->_cq_sid = cq_sid;
    BRPC_SCOPE_EXIT {
        rq->_cq_sid = INVALID_SOCKET_ID;
        cq->SetFailed();
    };
    auto context = new Context;
    cq->set_user(context);
    ASSERT_EQ(0, cq->ResetFileDescriptor(fd));
    fd.release();

    rdma::ReadTargetPromise promise;
    auto future = promise.GetFuture();
    ASSERT_FALSE(future.ReadyOrArm([&] {
        EXPECT_TRUE(pthread_equal(context->releasing_thread, pthread_self()));
        rq->_read_session->_wake_read();
    }));
    promise.SetTarget(&held_page);
    EXPECT_TRUE(rq->_read_wakeup.load(butil::memory_order_acquire));
    ASSERT_EQ(0, future.Take(&held_page));
    ASSERT_TRUE(WaitUntil([&] {
        return context->ran_inline.load(butil::memory_order_acquire) != -1;
    }));
    EXPECT_EQ(0, context->ran_inline.load());
}

TEST_F(RdmaReadVerbsTest, data_recv_refreshes_activity_while_read_admission_waits) {
    rdma::FLAGS_rdma_use_polling = true;
    SocketId cq_id;
    ASSERT_EQ(0, Socket::Create(SocketOptions{}, &cq_id));
    SocketUniquePtr cq_socket;
    ASSERT_EQ(0, Socket::Address(cq_id, &cq_socket));
    cq_socket->set_user(new rdma::RqConnection::CqContext(rq));
    rq->_cq_sid = cq_id;

    ibv_wc next{};
    next.opcode = IBV_WC_RECV;
    ibv_cq cq{};
    cq.context = &context;
    cq.cq_context = &next;
    resource.polling_cq = &cq;
    context.ops.poll_cq = [](ibv_cq* cq, int, ibv_wc* wc) {
        auto next = static_cast<ibv_wc*>(cq->cq_context);
        if (next->byte_len == 0) {
            return 0;
        }
        *wc = *next;
        next->byte_len = 0;
        return 1;
    };
    BRPC_SCOPE_EXIT {
        resource.polling_cq = nullptr;
        rq->_cq_sid = INVALID_SOCKET_ID;
        cq_socket->SetFailed();
    };

    rdma::ReadFrame frame;
    frame.transfer_id = 1;
    frame.inline_size = 13;
    frame.attachment_size = 1;
    frame.segments.push_back({100, 1, 22});
    butil::IOBuf wire;
    ASSERT_EQ(0, rdma::AppendReadFrameHeader(frame, &wire));
    char prpc[12]{'P', 'R', 'P', 'C', 0, 0, 0, 2, 0, 0, 0, 0};
    wire.append(prpc, sizeof(prpc));
    // First only a fragment of the outer header, then the inner header.
    // Inline bytes are accounted even while both the tail and target are pending.
    SocketStat stats{};
    for (size_t bytes : {size_t{1}, wire.size() - 1}) {
        socket->_last_readtime_us.store(0);
        ASSERT_EQ(bytes, wire.cutn(recv_buffer, bytes));
        next.byte_len = bytes;
        int64_t before = butil::cpuwide_time_us();
        rdma::RqConnection::PollCq(cq_socket.get());
        ASSERT_FALSE(socket->Failed());
        EXPECT_GE(socket->_last_readtime_us.load(), before);
        socket->UpdateStatsEverySecond(butil::gettimeofday_ms());
        socket->GetStat(&stats);
        EXPECT_EQ(bytes == 1 ? 0u : sizeof(prpc), stats.in_size_m);
    }
    ASSERT_FALSE(rq->_read_session->_pending_allocations.empty());
    int64_t last_recv = socket->_last_readtime_us.load();
    ASSERT_NO_FATAL_FAILURE(ReleaseAwaitedPage(&held_page));
    // Allocation completion alone neither counts new input nor refreshes activity.
    rdma::RqConnection::PollCq(cq_socket.get());
    EXPECT_FALSE(socket->Failed());
    socket->UpdateStatsEverySecond(butil::gettimeofday_ms());
    socket->GetStat(&stats);
    EXPECT_EQ(sizeof(prpc), stats.in_size_m);
    EXPECT_EQ(last_recv, socket->_last_readtime_us.load());
}

TEST_F(RdmaReadVerbsTest, negotiate_read_limits_within_local_and_peer_capacity) {
    struct {
        uint16_t local, peer, reserved, depth;
        uint32_t segments;
    } cases[] = {
        {2, 16, 8, 2, 16}, {8, 3, 8, 3, rdma::RDMA_READ_MAX_SEGMENTS + 1},
        {2, 3, 1, 1, 7}, {2, 3, 0, 0, 7},
    };
    for (const auto& test : cases) {
        SCOPED_TRACE(test.depth);
        remote.read_depth = test.peer;
        remote.max_read_segments = test.segments;
        resource.read_wr_capacity = test.reserved;
        ASSERT_EQ(0, AttachRq(test.local));
        EXPECT_EQ(test.depth, rq->_read_depth);
        ASSERT_EQ(test.depth != 0, rq->one_sided_enabled());
        if (test.depth != 0) {
            rdma::RdmaLocalInfo info;
            rq->GetLocalInfo(&info);
            ASSERT_GT(info.max_read_segments, 0u);
            EXPECT_EQ(std::min(test.segments, info.max_read_segments),
                      rq->_read_session->_remote_max_read_segments);
        }
    }
    resource.read_wr_capacity = 2;
    ASSERT_EQ(0, socket->SetFailed(ECONNRESET, "failed before READ negotiation"));
    ASSERT_EQ(-1, AttachRq(2));
    EXPECT_EQ(ECONNRESET, errno);
    EXPECT_EQ(nullptr, rq->_read_session);
}

TEST_F(RdmaReadVerbsTest, read_reservation_fits_qp_and_completion_queues) {
    rdma::FLAGS_rdma_enable_read = true;
    rdma::RdmaReadCapabilities caps{};
    caps.max_sge = 1;
    caps.max_message_size = 4096;
    caps.initiator_depth = 16;
    caps.responder_depth = 16;
    remote.read_depth = 16;
    auto check = [&](bool polling, uint32_t max_wr, uint32_t max_cqe, uint16_t expected) {
        rdma::FLAGS_rdma_use_polling = polling;
        caps.max_qp_wr = max_wr;
        caps.max_cqe = max_cqe;
        resource.read_wr_capacity = rdma::RqConnection::ReadQueueDepth(caps, 128, 64);
        EXPECT_EQ(expected, resource.read_wr_capacity);
        ASSERT_EQ(0, AttachRq(resource.read_wr_capacity));
        rdma::RdmaLocalInfo info;
        rq->GetLocalInfo(&info);
        EXPECT_EQ(expected, info.read_depth);
        EXPECT_EQ(expected > 0, rq->one_sided_enabled());
    };
    check(false, 256, 256, 16); // A capable QP can use the full initiator depth.
    check(false, 130, 256, 2); // Private SQ has only two spare WRs.
    check(false, 256, 131, 3); // Event mode has a separate receive CQ.
    check(false, 128, 256, 0);
    check(true, 256, 200, 8);  // The combined CQ covers all three queues.
    check(true, 256, 193, 1);
    check(true, 256, 192, 0);
    check(true, 256, 191, 0); // No unsigned wrap if the base already exceeds the limit.

    caps.initiator_depth = 3;
    check(false, 256, 256, 3);

    // A SEND-only deployment declines even a fully capable private-RQ peer.
    caps.initiator_depth = 16;
    rdma::FLAGS_rdma_enable_read = false;
    check(false, 256, 256, 0);
    auto modify = rdma::IbvModifyQp;
    BRPC_SCOPE_EXIT { rdma::IbvModifyQp = modify; };
    rdma::IbvModifyQp = [](ibv_qp*, ibv_qp_attr* attr, ibv_qp_attr_mask mask) {
        EXPECT_NE(0, mask & IBV_QP_ACCESS_FLAGS);
        EXPECT_EQ(0, attr->qp_access_flags & IBV_ACCESS_REMOTE_READ);
        return 0;
    };
    bool use_ece;
    EXPECT_EQ(0, rdma::InitializeRcQp(&qp, remote, rq->one_sided_enabled(), &use_ece));
}

class TestBlockProvider : public rdma::RegisteredBlockProvider {
public:
    int Allocate(size_t, rdma::MemoryBlock* out) override {
        *out = memory;
        return error;
    }
    void Deallocate(void* data, size_t size) override {
        EXPECT_EQ(memory.data, data);
        EXPECT_EQ(memory.size, size);
        ++returns;
    }
    char data[8]{};
    rdma::MemoryBlock memory{data, sizeof(data), {0, 0}, butil::IOBuf::RdmaAccess::LOCAL_ONLY};
    int error{EAGAIN};
    std::atomic<int> returns{0};
};

TEST_F(RdmaReadVerbsTest, custom_allocator_releases_original_extent) {
    auto custom = std::make_shared<TestBlockProvider>();
    auto session = rq->_read_session.get();
    session->_target_allocator = rdma::MakeSyncReadTargetAllocator(custom);
    rdma::ReadFrame frame;
    frame.transfer_id = 1;
    frame.attachment_size = 4;
    frame.segments.push_back({100, 4, 22});
    custom->error = 0;
    ASSERT_EQ(0, session->Admit(&frame));
    ASSERT_EQ(1u, posted.size());
    ASSERT_EQ(1u, posted[0].destination.size());
    EXPECT_EQ(0u, posted[0].destination[0].lkey);
    EXPECT_EQ(4u, posted[0].destination[0].length);
    butil::IOBuf target = session->_current_receive->attachment.data;
    butil::StringPiece bytes;
    uint32_t rkey;
    EXPECT_FALSE(target.backing_block_with_rkey(0, &bytes, &rkey));
    ASSERT_EQ(0, session->CompleteReadBatch(posted[0].id));
    session->_current_receive.reset();
    EXPECT_EQ(0, custom->returns.load());
    target.clear();
    EXPECT_EQ(1, custom->returns.load());
}

TEST_F(RdmaReadVerbsTest, close_during_custom_allocation_returns_late_target_without_post) {
    struct WaitingBlockProvider : TestBlockProvider {
        int Allocate(size_t bytes, rdma::MemoryBlock* out) override {
            entered.signal();
            int rc = resume.timed_wait(butil::seconds_from_now(5));
            return rc == 0 ? TestBlockProvider::Allocate(bytes, out) : rc;
        }
        bthread::CountdownEvent entered, resume;
    };
    auto custom = std::make_shared<WaitingBlockProvider>();
    custom->error = 0;
    rq->_read_session->_target_allocator = rdma::MakeSyncReadTargetAllocator(custom);
    rdma::ReadFrame frame;
    frame.transfer_id = 1;
    frame.attachment_size = 4;
    frame.segments.push_back({100, 4, 22});
    auto admission = std::async(std::launch::async, [&] { return rq->_read_session->Admit(&frame); });
    ASSERT_EQ(0, custom->entered.timed_wait(butil::seconds_from_now(2)));
    // Keep the QP and session alive while the allocator returns the late target.
    rq->_read_session->Fail(ECONNRESET);
    custom->resume.signal();
    EXPECT_EQ(EPIPE, admission.get());
    EXPECT_EQ(1, custom->returns.load());
    EXPECT_TRUE(posted.empty());
}

TEST_F(RdmaReadVerbsTest, invalid_custom_target_is_returned_before_post) {
    auto custom = std::make_shared<TestBlockProvider>();
    auto session = rq->_read_session.get();
    session->_target_allocator = rdma::MakeSyncReadTargetAllocator(custom);
    rdma::ReadFrame frame;
    frame.attachment_size = sizeof(custom->data);
    auto expect_rejected = [&] {
        ++frame.transfer_id;
        ASSERT_EQ(0, session->Admit(&frame));
        EXPECT_EQ(EINVAL, session->_current_receive->attachment.allocation_error);
    };
    custom->error = -ENOMEM;
    ASSERT_NO_FATAL_FAILURE(expect_rejected());
    EXPECT_EQ(0, custom->returns.load());
    custom->error = 0;
    custom->memory.data = nullptr;
    ASSERT_NO_FATAL_FAILURE(expect_rejected());
    EXPECT_EQ(1, custom->returns.load());
    custom->memory.data = custom->data;
    --custom->memory.size;
    ASSERT_NO_FATAL_FAILURE(expect_rejected());
    EXPECT_EQ(2, custom->returns.load());

    struct InvalidTarget : rdma::ReadTargetAllocator {
        rdma::ReadTargetFuture Allocate(size_t bytes, uint64_t) override {
            rdma::ReadTarget target;
            auto release = [this](void*) { ++returns; };
            if (registered) {
                EXPECT_EQ(0, target.Append(data, bytes - 1, {0, 0}, release));
            } else {
                EXPECT_EQ(0, target.append_user_data(data, bytes, release));
            }
            return rdma::ReadTargetFuture::Ready(&target);
        }
        char data[8]{};
        bool registered{false};
        int returns{0};
    };
    auto native = std::make_shared<InvalidTarget>();
    session->_target_allocator = native;
    ++frame.transfer_id;
    EXPECT_EQ(EINVAL, session->Admit(&frame));
    native->registered = true;
    ++frame.transfer_id;
    EXPECT_EQ(EINVAL, session->Admit(&frame));
    EXPECT_EQ(2, native->returns);
    EXPECT_TRUE(posted.empty());
}

TEST_F(RdmaReadVerbsTest, oversized_inline_prefix_only_refuses_a_waiting_allocation) {
    auto session = rq->_read_session.get();
    rdma::ReadFrame frame;
    frame.transfer_id = 1;
    frame.inline_size = uint64_t{rq->_remote_window_capacity} * rdma::g_rdma_recv_block_size + 1;
    frame.attachment_size = 1;
    frame.segments.push_back({100, 1, 22});
    ASSERT_EQ(0, session->Admit(&frame));
    EXPECT_EQ(ENOBUFS, session->_current_receive->attachment.allocation_error);
    EXPECT_TRUE(session->_pending_allocations.empty());
    EXPECT_TRUE(posted.empty());

    held_page.clear();
    ++frame.transfer_id;
    ASSERT_EQ(0, session->Admit(&frame));
    ASSERT_EQ(1u, posted.size());
    EXPECT_EQ(IBV_WR_RDMA_READ, posted.front().opcode);
}

TEST_F(RdmaReadVerbsTest, close_or_expiry_after_grant_does_not_post_read) {
    for (bool expire : {false, true}) {
        SCOPED_TRACE(expire);
        ASSERT_EQ(0, AttachRq(2));
        auto session = rq->_read_session.get();
        rdma::ReadFrame frame;
        frame.transfer_id = 1;
        frame.inline_size = 12;
        frame.attachment_size = 1;
        frame.segments.push_back({100, 1, 22});
        ASSERT_EQ(0, session->Admit(&frame));
        ASSERT_NO_FATAL_FAILURE(ReleaseAwaitedPage(&held_page));
        if (expire) {
            // Delay the timer callback until CQ progress observes the deadline.
            {
                std::lock_guard<bthread::Mutex> lock(session->_mutex);
                session->CancelTimer();
                session->_current_receive->deadline_us = butil::gettimeofday_us() - 1;
            }
            EXPECT_EQ(ETIMEDOUT, session->ResumeAllocations(nullptr));
        }
        session->Fail(expire ? ETIMEDOUT : ECONNRESET);
        EXPECT_EQ(EPIPE, session->Admit(&frame));
        ASSERT_EQ(0, HoldPage());
        EXPECT_TRUE(session->_pending_allocations.empty());
        EXPECT_EQ(0u, session->_pending_inline_bytes);
        EXPECT_TRUE(session->_current_receive->attachment.data.empty());
        EXPECT_EQ(expire ? ETIMEDOUT : ECONNRESET, session->_current_receive->attachment.Wait());
        EXPECT_TRUE(posted.empty());
    }
}

TEST_F(RdmaReadVerbsTest, default_pool_registration_failure_reaches_read_initialization) {
    // Start before the process-wide READ pool has been initialized by other tests.
#ifdef GTEST_FLAG_SET
    GTEST_FLAG_SET(death_test_style, "threadsafe");
#else
    ::testing::GTEST_FLAG(death_test_style) = "threadsafe";
#endif
    ASSERT_EXIT({
        // Give the mock device enough room for READ so startup needs the pool.
        rdma::FLAGS_rdma_enable_read = true;
        auto& caps = const_cast<rdma::RdmaReadCapabilities&>(rdma::GetRdmaReadCapabilities());
        caps.max_message_size = 4096;
        caps.max_sge = caps.initiator_depth = caps.responder_depth = 1;
        caps.max_qp_wr = caps.max_cqe = UINT16_MAX;
        // The mocked endpoint has no MR registry. On hardware, inject ENOMEM
        // from verbs so both modes exercise a failed default pool registration.
        rdma::IbvRegMr = [](ibv_pd*, void*, size_t, int) -> ibv_mr* {
            errno = ENOMEM;
            return nullptr;
        };
        int registration_error = FLAGS_rdma_test_enable ? ENOMEM : ENODEV;
        // A pool smaller than max_body_size still attempts registration.
        GFLAGS_NAMESPACE::SetCommandLineOption("rdma_read_pool_initial_mb", "32");
        GFLAGS_NAMESPACE::SetCommandLineOption("rdma_read_pool_mb", "32");
        rdma::FLAGS_rdma_use_polling = false;
        rdma::FLAGS_rdma_connect_srq = false;
        ServerOptions server_options;
        ASSERT_EQ(-1, RdmaTransport::ContextInitOrDie(true, &server_options));
        ASSERT_EQ(registration_error, errno);
        ChannelOptions channel_options;
        ASSERT_EQ(-1, RdmaTransport::ContextInitOrDie(false, &channel_options));
        ASSERT_EQ(registration_error, errno);

        rdma::FLAGS_rdma_connect_srq = true;
        // A client without local SRQ support starts directly on a private RQ.
        ASSERT_EQ(rdma::IsSrqAvailable() ? 0 : -1,
                  RdmaTransport::ContextInitOrDie(false, &channel_options));
        ASSERT_EQ(-1, RdmaTransport::ContextInitOrDie(true, &server_options));
        ASSERT_EQ(registration_error, errno);

        ASSERT_EQ(0, AttachRq(0));
        rq->_read_depth = 2;
        butil::optional<ibv_ece> outgoing_ece;
        ASSERT_EQ(-1, rq->Activate(remote, false, &outgoing_ece));
        ASSERT_EQ(registration_error, errno);
        ASSERT_EQ(nullptr, rq->_read_session);

        // A zero body limit skips target pool registration.
        FLAGS_max_body_size = 0;
        ASSERT_EQ(0, rdma::GetReceiveAllocator(nullptr));
        _exit(HasFailure() ? 1 : 0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST_F(RdmaReadVerbsTest, zero_local_read_depth_starts_channel_and_server_without_pool) {
    // Isolate the process-wide pool and device snapshot from other tests.
#ifdef GTEST_FLAG_SET
    GTEST_FLAG_SET(death_test_style, "threadsafe");
#else
    ::testing::GTEST_FLAG(death_test_style) = "threadsafe";
#endif
    auto check = [] {
        // An invalid default pool exposes any unexpected attempt to initialize it.
        GFLAGS_NAMESPACE::SetCommandLineOption("rdma_read_pool_initial_mb", "0");
        rdma::FLAGS_rdma_enable_read = true;
        rdma::FLAGS_rdma_connect_srq = false;
        rdma::FLAGS_rdma_use_polling = false;
        auto& caps = const_cast<rdma::RdmaReadCapabilities&>(rdma::GetRdmaReadCapabilities());
        caps.max_sge = caps.responder_depth = 1;
        caps.max_message_size = 4096;
        caps.max_qp_wr = caps.max_cqe = UINT16_MAX;
        caps.initiator_depth = 0;
        ServerOptions server_options;
        server_options.socket_mode = SOCKET_MODE_RDMA;
        Server server;
        ASSERT_EQ(0, server.Start(0, &server_options));
        BRPC_SCOPE_EXIT { server.Stop(0); server.Join(); };
        ChannelOptions options;
        options.socket_mode = SOCKET_MODE_RDMA;
        Channel channel;
        ASSERT_EQ(0, channel.Init(server.listen_address(), &options));

        // A capable NIC can also run out of SQ capacity for extra READ WRs.
        caps.initiator_depth = 1;
        auto info = rdma::DefaultRdmaLocalInfo(rdma::RdmaQueueMode::PRIVATE_RQ);
        caps.max_qp_wr = info.sq_size;
        ASSERT_EQ(0, RdmaTransport::ContextInitOrDie(true, &server_options));
        ++caps.max_qp_wr;
        ASSERT_EQ(-1, RdmaTransport::ContextInitOrDie(true, &server_options));
        EXPECT_EQ(EINVAL, errno);

        // A custom allocator takes over admission without initializing the default pool.
        auto custom = std::make_shared<TestBlockProvider>();
        FLAGS_max_body_size = (3UL << 20) + 1;
        auto adapter = rdma::MakeSyncReadTargetAllocator(custom);
        ASSERT_EQ(EINVAL, rdma::SetReadTargetAllocator(nullptr));
        ASSERT_EQ(0, rdma::SetReadTargetAllocator(adapter));
        EXPECT_TRUE(rdma::RqConnection::CanNegotiateRead());
        // Race server startup with readers of the allocator and its advertised limit.
        std::promise<void> start;
        auto go = start.get_future().share();
        std::thread readers[4];
        for (auto& reader : readers) {
            reader = std::thread([&, go] {
                go.wait();
                rdma::ReceiveAllocatorConfig selected;
                ASSERT_EQ(0, rdma::GetReceiveAllocator(&selected));
                EXPECT_EQ(adapter, selected.allocator);
                EXPECT_EQ(FLAGS_max_body_size, selected.max_bytes);
            });
        }
        start.set_value();
        EXPECT_EQ(0, RdmaTransport::ContextInitOrDie(true, &server_options));
        for (auto& reader : readers) {
            reader.join();
        }
        EXPECT_EQ(EBUSY, rdma::SetReadTargetAllocator(adapter));
    };
    ASSERT_EXIT({ check(); _exit(HasFailure() ? 1 : 0); }, ::testing::ExitedWithCode(0), "");
}

TEST_F(RdmaReadVerbsTest, split_across_remote_regions_local_sges_and_inflight_limit) {
    std::vector<rdma::RemoteReadSegment> remote_segments{{100, 13, 11}, {800, 17, 22}};
    std::vector<ibv_sge> local{{200, 3, 4}, {900, 5, 5}, {1000, 12, 6}, {2000, 10, 7}};
    ASSERT_EQ(0, rq->_read_session->SubmitRead(1, remote_segments, local));
    ASSERT_EQ(2u, posted.size());
    EXPECT_EQ(100u, posted[0].remote_address);
    EXPECT_EQ(11u, posted[0].rkey);
    EXPECT_EQ(IBV_WR_RDMA_READ, posted[0].opcode);
    EXPECT_EQ(0u, posted[0].flags);
    ASSERT_EQ(2u, posted[0].destination.size());
    EXPECT_EQ(3u, posted[0].destination[0].length);
    EXPECT_EQ(5u, posted[0].destination[1].length);
    EXPECT_EQ(108u, posted[1].remote_address);
    EXPECT_EQ(IBV_SEND_SIGNALED, posted[1].flags);
    ASSERT_EQ(1u, posted[1].destination.size());
    EXPECT_EQ(5u, posted[1].destination[0].length);
    ibv_wc completion{};
    completion.opcode = IBV_WC_RDMA_READ;
    completion.wr_id = posted[1].id;
    ASSERT_EQ(0, rq->HandleCompletion(completion));
    ASSERT_EQ(4u, posted.size());
    EXPECT_EQ(800u, posted[2].remote_address);
    EXPECT_EQ(22u, posted[2].rkey);
    EXPECT_EQ(0u, posted[2].flags);
    ASSERT_EQ(2u, posted[2].destination.size());
    EXPECT_EQ(1005u, posted[2].destination[0].addr);
    EXPECT_EQ(7u, posted[2].destination[0].length);
    EXPECT_EQ(3u, posted[2].destination[1].length);
    EXPECT_EQ(810u, posted[3].remote_address);
    EXPECT_EQ(IBV_SEND_SIGNALED, posted[3].flags);
    EXPECT_EQ(2003u, posted[3].destination[0].addr);
    EXPECT_EQ(7u, posted[3].destination[0].length);
}

TEST_F(RdmaReadVerbsTest, large_gather_list_resumes_after_full_read_batch) {
    resource.read_wr_capacity = 16;
    remote.read_depth = resource.read_wr_capacity;
    ASSERT_EQ(0, AttachRq(remote.read_depth));
    resource.max_read_sge = 30;
    uint32_t bytes = remote.read_depth * resource.max_read_sge + 1;
    resource.max_read_message_size = bytes;
    std::vector<ibv_sge> local;
    for (uint32_t i = 0; i < bytes; ++i) {
        local.push_back({1000 + 2 * i, 1, 7});
    }
    auto session = rq->_read_session.get();
    auto receive = std::make_shared<rdma::RqConnection::ReadSession::Receive>();
    session->_receives[1] = receive;
    ASSERT_EQ(0, session->SubmitRead(1, {{100, bytes, 11}}, std::move(local)));
    uint32_t offset = 0;
    for (size_t i = 0; i < posted.size(); ++i) {
        const auto& wr = posted[i];
        ASSERT_EQ(IBV_WR_RDMA_READ, wr.opcode);
        EXPECT_EQ(100u + offset, wr.remote_address);
        ASSERT_FALSE(wr.destination.empty());
        EXPECT_LE(wr.destination.size(), resource.max_read_sge);
        for (const auto& sge : wr.destination) {
            ASSERT_LT(offset, bytes);
            EXPECT_EQ(1000u + 2 * offset, sge.addr);
            ASSERT_EQ(1u, sge.length);
            ++offset;
        }
        if (wr.flags & IBV_SEND_SIGNALED) {
            EXPECT_TRUE(receive->attachment.IsPending());
            ibv_wc completion{};
            completion.opcode = IBV_WC_RDMA_READ;
            completion.wr_id = wr.id;
            ASSERT_EQ(0, rq->HandleCompletion(completion));
        }
    }
    EXPECT_EQ(bytes, offset);
    EXPECT_FALSE(receive->attachment.IsPending());
}

TEST_F(RdmaReadVerbsTest, failed_partial_read_keeps_target_until_qp_destruction) {
    rdma::ReadFrame frame;
    frame.transfer_id = 1;
    frame.inline_size = 12;
    frame.attachment_size = 30;
    frame.segments.push_back({100, 30, 22});
    char inner[12]{'P', 'R', 'P', 'C', 0, 0, 0, 30, 0, 0, 0, 0};
    butil::IOBuf wire;
    ASSERT_EQ(0, rdma::AppendReadFrameHeader(frame, &wire));
    wire.append(inner, sizeof(inner));
    ASSERT_NO_FATAL_FAILURE(Receive(wire));
    rdma::ReadInputBatch batch;
    ASSERT_EQ(0, rq->_read_session->Progress(true, &batch));

    fail_at = 1;
    post_error = EAGAIN;
    auto session = rq->_read_session.get();
    ASSERT_EQ(1u, session->_pending_allocations.size());
    ASSERT_NO_FATAL_FAILURE(ReleaseAwaitedPage(&held_page));
    ASSERT_EQ(-1, rq->_read_session->Progress(true, &batch));
    EXPECT_EQ(EAGAIN, errno);
    EXPECT_TRUE(session->_pending_allocations.empty());
    ASSERT_EQ(1u, posted.size());
    EXPECT_EQ(0u, posted.front().flags & IBV_SEND_SIGNALED);
    ibv_wc completion{};
    completion.opcode = IBV_WC_RDMA_READ;
    completion.wr_id = posted.front().id;
    EXPECT_EQ(-1, rq->HandleCompletion(completion));
    EXPECT_EQ(EPROTO, errno);
    auto receive = session->_receives.seek(1);
    ASSERT_NE(nullptr, receive);
    session->Fail(ERDMA);
    EXPECT_EQ(ERDMA, (*receive)->attachment.Wait());
    EXPECT_FALSE(allocator->Allocate(1, 0).ready());

    auto original_destroy = rdma::IbvDestroyQp;
    auto restore = butil::MakeScopeGuard([original_destroy] { rdma::IbvDestroyQp = original_destroy; });
    rdma::IbvDestroyQp = DestroyWithOutstandingTarget;
    rq->_resource = new rdma::RdmaResource;
    rq->_resource->qp = &qp;
    ep->Reset();
    EXPECT_TRUE(qp_destroyed);
    EXPECT_EQ(0, HoldPage());
}

TEST_F(RdmaReadVerbsTest, destroy_failure_resets_before_releasing_targets) {
    ASSERT_NO_FATAL_FAILURE(VerifyDestroyFailure(0));
}

TEST_F(RdmaReadVerbsTest, destroy_and_reset_failure_retain_dma_buffers) {
    // A double fault intentionally retains this QP and its budget forever.
#ifdef GTEST_FLAG_SET
    GTEST_FLAG_SET(death_test_style, "threadsafe");
#else
    ::testing::GTEST_FLAG(death_test_style) = "threadsafe";
#endif
    ASSERT_EXIT({ VerifyDestroyFailure(EIO); _exit(HasFailure() ? 1 : 0); },
                ::testing::ExitedWithCode(0), "");
}

TEST_F(RdmaReadVerbsTest, send_only_destroy_failure_holds_send_until_fenced) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Send requires the device's scatter/gather limit";
    }
    auto destroy = rdma::IbvDestroyQp;
    auto modify = rdma::IbvModifyQp;
    BRPC_SCOPE_EXIT { rdma::IbvDestroyQp = destroy; rdma::IbvModifyQp = modify; };
    rdma::IbvDestroyQp = FailFirstDestroy;
    rdma::IbvModifyQp = TryReset;
    for (int error : {0, EIO}) {
        SCOPED_TRACE(error);
        ASSERT_EQ(0, AttachRq(0));
        ASSERT_FALSE(rq->one_sided_enabled());
        rq->_sbuf.resize(rq->_sq_size);
        auto test_qp = new ibv_qp{};
        test_qp->context = &context;
        test_qp->qp_context = this;
        rq->_resource = new rdma::RdmaResource;
        rq->_resource->qp = test_qp;
        auto storage = std::make_shared<char>('s');
        source_lifetime = storage;
        butil::IOBuf source;
        ASSERT_EQ(0, source.append_user_data_with_rdma_keys(
                storage.get(), 1, [storage](void*) {}, {17, 23}));
        storage.reset();
        butil::IOBuf* from = &source;
        ASSERT_EQ(1, rq->Send(&from, 1));
        ASSERT_TRUE(source.empty());
        ASSERT_EQ(0u, posted.back().flags & IBV_SEND_INLINE);

        // Close before any SEND completion. A double failure retains the QP.
        destroy_attempts = 0;
        reset_error = error;
        ep->Reset();
        EXPECT_EQ(error == 0 ? 2 : 1, destroy_attempts);
        EXPECT_EQ(error == 0, source_lifetime.expired());
        if (error == 0) {
            delete test_qp;
        } else {
            test_qp->context = nullptr;
            test_qp->qp_context = nullptr;
        }
    }
}

TEST_F(RdmaReadVerbsTest, control_slot_and_remote_credit_recover_independently) {
    auto session = rq->_read_session.get();
    auto& pending = session->_pending_read_results;
    for (uint64_t id = 1; id <= 129; ++id) {
        pending.push_back({id, 0});
    }
    pending.insert(pending.end(),
            {{130, EAGAIN}, {131, ENOMEM}, {132, 0}, {133, EBUSY}, {134, 0}});
    ASSERT_EQ(0, session->FlushReadResults());
    ASSERT_EQ(4u, posted.size());
    EXPECT_EQ(IBV_SEND_SIGNALED | IBV_SEND_SOLICITED, posted.front().flags);
    EXPECT_EQ(0x80000000u, posted.front().imm);
    ASSERT_EQ(1u, posted.front().destination.size());
    ASSERT_EQ(128u * sizeof(uint64_t), posted.front().destination[0].length);
    auto first_payload = reinterpret_cast<uint64_t*>(posted.front().destination[0].addr);
    EXPECT_EQ(1u, butil::NetToHost64(first_payload[0]));
    EXPECT_EQ(128u, butil::NetToHost64(first_payload[127]));
    ASSERT_NO_FATAL_FAILURE(ExpectReadResults(posted[1], {{129, 0}}));
    ASSERT_NO_FATAL_FAILURE(ExpectReadResults(posted[2], {{130, EAGAIN}, {131, ENOMEM}}));
    ASSERT_NO_FATAL_FAILURE(ExpectReadResults(posted[3], {{132, 0}}));
    ASSERT_EQ(2u, pending.size());

    ASSERT_EQ(0, ReturnControlCredits(1));
    ASSERT_EQ(0, session->FlushReadResults());
    EXPECT_EQ(4u, posted.size());  // No free local slot yet.
    ibv_wc completion{};
    completion.opcode = IBV_WC_SEND;
    completion.wr_id = posted[1].id;
    ASSERT_EQ(0, rq->HandleCompletion(completion));
    ASSERT_EQ(0, session->FlushReadResults());
    ASSERT_EQ(5u, posted.size());
    ASSERT_NO_FATAL_FAILURE(ExpectReadResults(posted.back(), {{133, EBUSY}}));
    EXPECT_EQ(128u, butil::NetToHost64(first_payload[127]));
    completion.wr_id = posted.front().id;
    ASSERT_EQ(0, rq->HandleCompletion(completion));
    ASSERT_EQ(0, session->FlushReadResults());
    EXPECT_EQ(5u, posted.size());  // No remote credit yet.
    ASSERT_EQ(0, ReturnControlCredits(1));
    ASSERT_EQ(0, session->FlushReadResults());
    ASSERT_EQ(6u, posted.size());
    ASSERT_NO_FATAL_FAILURE(ExpectReadResults(posted.back(), {{134, 0}}));
    EXPECT_TRUE(pending.empty());
}

}  // namespace rdma_test
}  // namespace brpc

#endif  // BRPC_WITH_RDMA
