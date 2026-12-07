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
#include <vector>
#include "bthread/countdown_event.h"
#include "brpc/policy/baidu_rpc_meta.pb.h"
#include "rdma_read_verbs_test.h"

namespace brpc {
DECLARE_int64(socket_max_unwritten_bytes);

namespace rdma {
DECLARE_uint32(rdma_read_max_receives);
}  // namespace rdma
}  // namespace brpc

namespace brpc {
namespace rdma_test {

static butil::IOBuf PrpcHeader(uint32_t body_size) {
    uint32_t header[3]{0, butil::HostToNet32(body_size), 0};
    memcpy(header, "PRPC", 4);
    butil::IOBuf rpc;
    rpc.append(header, sizeof(header));
    return rpc;
}

TEST_F(RdmaReadVerbsTest, another_qp_releases_its_source_while_a_deleter_blocks) {
    // Use the same fixture setup for a second socket, QP and CQ.
    struct Peer : RdmaReadVerbsTest {
        using RdmaReadVerbsTest::SetUp;
        using RdmaReadVerbsTest::TearDown;
        using RdmaReadVerbsTest::ReceiveReadResult;
        using RdmaReadVerbsTest::rq;
        void TestBody() override {}
    } peer;
    BRPC_SCOPE_EXIT { peer.TearDown(); };
    ASSERT_NO_FATAL_FAILURE(peer.SetUp());

    struct Gate {
        bthread::CountdownEvent entered;
        std::promise<void> resume;
        bthread::CountdownEvent peer_freed;
    };
    auto gate = std::make_shared<Gate>();
    uint32_t bytes = 128 * 1024;
    char header[policy::RpcHeader::SIZE]{'P', 'R', 'P', 'C'};
    uint32_t body_size = butil::HostToNet32(bytes);
    memcpy(header + 4, &body_size, sizeof(body_size));
    for (int i = 0; i < 2; ++i) {
        auto data = std::make_shared<std::string>(bytes, 'a');
        auto release = [gate, i, data](void*) {
            if (i == 0) {
                gate->entered.signal();
                // Block the worker pthread, as an arbitrary user callback can.
                EXPECT_EQ(std::future_status::ready,
                          gate->resume.get_future().wait_for(std::chrono::seconds(5)));
            } else {
                gate->peer_freed.signal();
            }
        };
        butil::IOBuf rpc;
        ASSERT_EQ(0, rpc.append(header, sizeof(header)));
        ASSERT_EQ(0, rpc.append_user_data_with_rdma_keys(&(*data)[0], bytes, release, {17, 23}));
        ASSERT_EQ(0, (i == 0 ? rq : peer.rq)->SetupWrite(bytes, &rpc));
    }
    auto first_cq = std::async(std::launch::async, [&] { return ReceiveReadResult(1, 0, 0); });
    {
        BRPC_SCOPE_EXIT { gate->resume.set_value(); };
        ASSERT_EQ(0, gate->entered.timed_wait(butil::seconds_from_now(3)));
        ASSERT_EQ(0, peer.ReceiveReadResult(1, 0, EAGAIN));
        ASSERT_EQ(0, gate->peer_freed.timed_wait(butil::seconds_from_now(3)));
    }
    ASSERT_EQ(0, first_cq.get());
}

TEST_F(RdmaReadVerbsTest, send_only_batch_releases_forwarded_read_pool_page) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Send requires the device's scatter/gather limit";
    }
    ASSERT_EQ(0, AttachRq(0));
    rq->_sbuf.resize(rq->_sq_size);
    rq->_remote_recv_block_size = 1;

    for (bool exhaust_window : {false, true}) {
        SCOPED_TRACE(exhaust_window);
        butil::IOBuf regular;
        ASSERT_EQ(0, regular.append_user_data_with_rdma_keys(
                recv_buffer, exhaust_window ? 2 : 1, [](void*) {}, {17, 0},
                butil::IOBuf::RdmaAccess::LOCAL_ONLY));
        rq->_remote_rq_window_size.store(exhaust_window ? 2 : rq->_local_window_capacity);
        butil::IOBuf* from[]{&held_page, &regular};
        posted.clear();
        ASSERT_EQ(2, rq->Send(from, 2));
        EXPECT_EQ(exhaust_window ? 1u : 0u, regular.size());
        for (const auto& wr : posted) {
            if (wr.flags & IBV_SEND_SIGNALED) {
                ibv_wc wc{};
                wc.opcode = IBV_WC_SEND;
                wc.wr_id = wr.id;
                ASSERT_EQ(0, rq->HandleCompletion(wc));
            }
        }
        ASSERT_EQ(0, HoldPage());
    }
}

TEST_F(RdmaReadVerbsTest, receive_slot_is_held_until_read_done_is_posted) {
    rdma::FLAGS_rdma_read_max_receives = 1;
    for (uint64_t id = 10; id < 14; ++id) {
        ReadResult result{id, 0};
        ASSERT_EQ(1, rq->_read_session->SendReadResults(&result, 1));
    }
    auto receive_frame = [&](uint64_t id) {
        rdma::ReadFrame frame;
        frame.transfer_id = id;
        frame.inline_size = 12;
        frame.attachment_size = 1;
        frame.segments.push_back({100, 1, 22});
        char inner[12]{'P', 'R', 'P', 'C', 0, 0, 0, 1, 0, 0, 0, 0};
        butil::IOBuf wire;
        ASSERT_EQ(0, rdma::AppendReadFrameHeader(frame, &wire));
        wire.append(inner, sizeof(inner));
        ASSERT_NO_FATAL_FAILURE(Receive(wire));
    };
    ASSERT_NO_FATAL_FAILURE(receive_frame(1));
    auto session = rq->_read_session.get();
    rdma::ReadInputBatch batch;
    ASSERT_EQ(0, rq->_read_session->Progress(true, &batch));
    ASSERT_EQ(1u, batch.parts.size());
    EXPECT_EQ(12u, batch.parts.front().data.size());
    auto ready = batch.parts.front().ready;
    ASSERT_TRUE(ready && ready->IsPending());
    ASSERT_NO_FATAL_FAILURE(ReleaseAwaitedPage(&held_page));
    ASSERT_EQ(0, rq->_read_session->Progress(true, &batch));
    EXPECT_TRUE(batch.parts.empty());

    ASSERT_EQ(5u, posted.size());
    ASSERT_EQ(IBV_WR_RDMA_READ, posted.back().opcode);
    ibv_wc completion{};
    completion.opcode = IBV_WC_RDMA_READ;
    completion.wr_id = posted.back().id;
    ASSERT_EQ(0, rq->HandleCompletion(completion));
    EXPECT_EQ(0, ready->Wait());
    ASSERT_NO_FATAL_FAILURE(receive_frame(2));
    ASSERT_EQ(0, rq->_read_session->Progress(true, &batch));
    EXPECT_TRUE(session->_receives.empty());
    ASSERT_EQ(1u, session->_pending_read_results.size());
    EXPECT_EQ(1u, session->_pending_read_results[0].id);
    EXPECT_EQ(0, session->_pending_read_results[0].error);
    EXPECT_TRUE(batch.parts.empty());
    EXPECT_TRUE(session->_waiting_for_control);

    ASSERT_EQ(0, ReturnControlCredits(1));
    ASSERT_EQ(0, rq->_read_session->Progress(true, &batch));
    EXPECT_EQ(5u, posted.size());
    EXPECT_TRUE(session->_receives.empty());

    completion.opcode = IBV_WC_SEND;
    completion.wr_id = posted.front().id;
    ASSERT_EQ(0, rq->HandleCompletion(completion));
    ASSERT_EQ(0, rq->_read_session->Progress(true, &batch));
    ASSERT_EQ(6u, posted.size());
    EXPECT_EQ(IBV_WR_SEND_WITH_IMM, posted.back().opcode);
    ASSERT_NO_FATAL_FAILURE(ExpectReadResults(posted.back(), {{1, 0}}));
    EXPECT_EQ(1u, session->_receives.size());
    EXPECT_TRUE(session->_pending_read_results.empty());
    EXPECT_FALSE(session->_waiting_for_control);
    ASSERT_EQ(1u, batch.parts.size());
    EXPECT_TRUE(batch.parts.front().ready->IsPending());
}

void RdmaReadVerbsTest::CheckReadDoneBeforeInlineTail(InlineTail tail) {
    char prpc[12]{'P', 'R', 'P', 'C', 0, 0, 0, 5, 0, 0, 0, 2};
    rdma::ReadFrame frame;
    frame.transfer_id = 7;
    frame.inline_size = sizeof(prpc) + 2;
    frame.attachment_size = 3;
    frame.segments.push_back({100, frame.attachment_size, 22});
    butil::IOBuf wire;
    ASSERT_EQ(0, rdma::AppendReadFrameHeader(frame, &wire));
    wire.append(prpc, sizeof(prpc));
    ASSERT_NO_FATAL_FAILURE(Receive(wire));
    rdma::ReadInputBatch batch;
    ASSERT_EQ(0, rq->_read_session->Progress(true, &batch));
    ASSERT_TRUE(batch.parts.empty());
    ASSERT_EQ(sizeof(prpc), batch.new_bytes);
    EXPECT_TRUE(batch.requires_message_boundary_at_end);
    ASSERT_EQ(1u, rq->_read_session->_pending_allocations.size());
    EXPECT_EQ(frame.inline_size, rq->_read_session->_pending_inline_bytes);
    ASSERT_NO_FATAL_FAILURE(ReleaseAwaitedPage(&held_page));
    ASSERT_EQ(0, rq->_read_session->Progress(true, &batch));
    EXPECT_EQ(0u, rq->_read_session->_pending_inline_bytes);
    EXPECT_TRUE(batch.parts.empty());
    EXPECT_EQ(0u, batch.new_bytes);
    EXPECT_TRUE(batch.requires_message_boundary_at_end);
    EXPECT_EQ(1u, rq->TakeCredits());
    EXPECT_EQ(sizeof(prpc), rq->_received.size());
    ASSERT_EQ(1u, posted.size());
    ASSERT_EQ(IBV_WR_RDMA_READ, posted.front().opcode);
    ASSERT_EQ(1u, posted.front().destination.size());
    ASSERT_EQ(3u, posted.front().destination[0].length);
    memcpy(reinterpret_cast<void*>(posted.front().destination[0].addr), "att", 3);
    ibv_wc completion{};
    completion.opcode = IBV_WC_RDMA_READ;
    completion.wr_id = posted.front().id;
    ASSERT_EQ(0, rq->HandleCompletion(completion));
    ASSERT_EQ(0, rq->_read_session->Progress(true, &batch));
    EXPECT_TRUE(batch.parts.empty());
    EXPECT_EQ(0u, batch.new_bytes);
    EXPECT_TRUE(rq->_read_session->_receives.empty());
    ASSERT_EQ(2u, posted.size());
    ASSERT_EQ(IBV_WR_SEND_WITH_IMM, posted.back().opcode);
    ASSERT_NO_FATAL_FAILURE(ExpectReadResults(posted.back(), {{frame.transfer_id, 0}}));

    ASSERT_FALSE(allocator->Allocate(1, 0).ready());
    if (tail == InlineTail::MISSING) {
        int64_t until = butil::monotonic_time_us() + 2000000;
        while (!socket->Failed() && butil::monotonic_time_us() < until) {
            bthread_usleep(1000);
        }
        ASSERT_TRUE(socket->Failed());
        ASSERT_EQ(0, bthread_id_join(rq->_read_session->_failure_id));
        EXPECT_EQ(ETIMEDOUT, socket->non_zero_error_code());
        rq->_resource = nullptr;  // The fixture owns the mock QP.
        ep->Reset();
        EXPECT_EQ(0, HoldPage());
        return;
    }

    wire.clear();
    wire.append("\x08\x01", 2);
    auto next = PrpcHeader(6);
    next.append("ne", 2);
    wire.append(next);
    auto session = rq->_read_session.get();
    if (tail == InlineTail::LATE) {
        std::lock_guard<bthread::Mutex> lock(session->_mutex);
        session->_receive_deadline_us = butil::gettimeofday_us() - 1;
    }
    ASSERT_NO_FATAL_FAILURE(Receive(wire));
    if (tail == InlineTail::LATE) {
        EXPECT_EQ(-1, session->Progress(true, &batch));
        EXPECT_EQ(ETIMEDOUT, errno);
        EXPECT_TRUE(batch.parts.empty());
        ASSERT_NO_FATAL_FAILURE(RunDelayedReadTimer());
        return;
    }
    ASSERT_EQ(0, rq->_read_session->Progress(true, &batch));
    ASSERT_EQ(2u, batch.parts.size());
    EXPECT_EQ(std::string(prpc, sizeof(prpc)) + std::string("\x08\x01", 2) + "att",
              batch.parts[0].data.to_string());
    EXPECT_EQ(PROTOCOL_BAIDU_STD, batch.parts[0].rpc_header.protocol);
    EXPECT_EQ(5u, batch.parts[0].rpc_header.body_size);
    EXPECT_EQ(2u, batch.parts[0].rpc_header.meta_size);
    EXPECT_EQ(3u, batch.parts[0].attachment_size);
    ASSERT_NE(nullptr, batch.parts[0].ready);
    EXPECT_EQ(0, batch.parts[0].ready->Wait());
    EXPECT_EQ(next, batch.parts[1].data);
    EXPECT_EQ(nullptr, batch.parts[1].ready);
    EXPECT_EQ(2 + frame.attachment_size + next.size(), batch.new_bytes);
    EXPECT_FALSE(batch.requires_message_boundary_at_end);
    EXPECT_EQ(0, rq->_read_session->_receive_deadline_us);
    batch.parts.clear();
    EXPECT_EQ(0, HoldPage());

    // The next RECV begins with READ magic inside the ordinary RPC body.
    wire.clear();
    wire.append("RD\x01\x01", 4);
    wire.append(PrpcHeader(0));
    ASSERT_NO_FATAL_FAILURE(Receive(wire));
    ASSERT_EQ(0, session->Progress(true, &batch));
    ASSERT_EQ(1u, batch.parts.size());
    EXPECT_FALSE(batch.parts[0].IsRead());
    EXPECT_EQ(wire, batch.parts[0].data);
    EXPECT_EQ(wire.size(), batch.new_bytes);
}

TEST_F(RdmaReadVerbsTest, read_done_before_inline_tail_preserves_attachment_order) {
    CheckReadDoneBeforeInlineTail(InlineTail::ON_TIME);
}

TEST_F(RdmaReadVerbsTest, receive_deadline_covers_missing_inline_after_read_done) {
    GFLAGS_NAMESPACE::SetCommandLineOption("rdma_read_timeout_ms", "300");
    CheckReadDoneBeforeInlineTail(InlineTail::MISSING);
}

TEST_F(RdmaReadVerbsTest, late_inline_tail_cannot_clear_receive_deadline) {
    CheckReadDoneBeforeInlineTail(InlineTail::LATE);
}

TEST_F(RdmaReadVerbsTest, data_send_retries_only_before_credits_are_taken) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Send requires the device's scatter/gather limit";
    }
    rq->_sbuf.resize(1);
    butil::IOBuf data;
    ASSERT_EQ(0, data.append_user_data_with_rdma_keys(
            recv_buffer, 1, [](void*) {}, {17, 0}, butil::IOBuf::RdmaAccess::LOCAL_ONLY));
    butil::IOBuf* from = &data;
    rq->_new_rq_wrs.store(2);
    rq->_read_session->_control_credits_to_return.store(1);
    socket->_unwritten_bytes.store(data.size());  // Normally charged by WriteRequest::Setup.

    rq->_remote_rq_window_size.store(0);
    ASSERT_EQ(-1, rq->Send(&from, 1));
    ASSERT_EQ(EAGAIN, errno);
    EXPECT_EQ(1u, data.size());
    EXPECT_EQ(2u, rq->_new_rq_wrs.load());
    EXPECT_EQ(1u, rq->_read_session->_control_credits_to_return.load());

    context.ops.post_send = [](ibv_qp*, ibv_send_wr* wr, ibv_send_wr** bad) {
        EXPECT_EQ((1u << 16) | 2u, butil::NetToHost32(wr->imm_data));
        *bad = wr;
        return EAGAIN;
    };
    rq->_remote_rq_window_size.store(1);
    ASSERT_EQ(-1, rq->Send(&from, 1));
    EXPECT_EQ(ERDMA, errno);
    EXPECT_TRUE(data.empty());
    EXPECT_EQ(0, socket->_unwritten_bytes.load());
}

TEST_F(RdmaReadVerbsTest, failed_data_send_settles_bytes_and_allows_writes_after_revival) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Send requires the device's scatter/gather limit";
    }
    FLAGS_socket_max_unwritten_bytes = 1;
    context.ops.post_send = [](ibv_qp* qp, ibv_send_wr* wr, ibv_send_wr** bad) {
        return PostSend(qp, wr, bad) == 0 ? 0 : EAGAIN;
    };
    auto connect = [&] {
        ASSERT_EQ(0, socket->ResetFileDescriptor(Socket::STREAM_FAKE_FD));
        socket->_ssl_state = SSL_OFF;
        RdmaTransportOf(socket)->_rdma_state = RdmaTransport::RDMA_ON;
        rq->_sbuf.resize(rq->_sq_size);
    };
    ASSERT_NO_FATAL_FAILURE(connect());

    enum Failure { FIRST_POST, SECOND_POST, MISSING_LKEY };
    size_t expected_output = 0;
    for (auto failure : {FIRST_POST, SECOND_POST, MISSING_LKEY}) {
        SCOPED_TRACE(failure);
        auto before = posted.size();
        auto data = PrpcHeader(failure == MISSING_LKEY ? 2 : 1);
        ASSERT_EQ(0, data.append_user_data_with_rdma_keys(
                recv_buffer, 1, [](void*) {}, {17, 0}, butil::IOBuf::RdmaAccess::LOCAL_ONLY));
        if (failure == MISSING_LKEY) {
            ASSERT_EQ(0, data.append_user_data(recv_buffer + 1, 1, [](void*) {}));
        }
        // Post the native RPC header separately to exercise a failure on a later WR.
        rq->_remote_recv_block_size = failure == FIRST_POST ? 1024 : policy::RpcHeader::SIZE;
        fail_at = failure == MISSING_LKEY ? -1 : static_cast<int>(before) + (failure == SECOND_POST);
        int expected_error = failure == MISSING_LKEY ? ERDMAMEM : ERDMA;
        if (failure == SECOND_POST) {
            Socket::WriteOptions opt;
            opt.write_in_background = true;
            int reported = 0;
            ASSERT_EQ(0, bthread_id_create(&opt.id_wait, &reported, [](bthread_id_t id, void* arg, int error) {
                *static_cast<int*>(arg) = error;
                return bthread_id_unlock_and_destroy(id);
            }));
            ASSERT_EQ(0, socket->Write(&data, &opt));
            ASSERT_EQ(0, bthread_id_join(opt.id_wait));
            EXPECT_EQ(expected_error, reported);
        } else {
            ASSERT_EQ(-1, socket->Write(&data));
            EXPECT_EQ(expected_error, errno);
        }
        ASSERT_TRUE(socket->Failed());
        EXPECT_EQ(0, socket->_unwritten_bytes.load());
        size_t prefix = 0;
        for (size_t i = before; i < posted.size(); ++i) {
            for (auto& sge : posted[i].destination) {
                prefix += sge.length;
            }
        }
        if (failure == FIRST_POST) {
            EXPECT_EQ(0u, prefix);
        } else {
            EXPECT_EQ(failure == MISSING_LKEY && rdma::GetRdmaMaxSge() == 1 ? 13u : 12u, prefix);
        }
        expected_output += prefix;
        socket->UpdateStatsEverySecond(butil::gettimeofday_ms());
        SocketStat stats{};
        socket->GetStat(&stats);
        EXPECT_EQ(expected_output, stats.out_size_m);

        rq->_resource = nullptr;  // The fixture owns the mock QP.
        socket->_is_hc_related_ref_held = true;
        ASSERT_EQ(0, socket->WaitAndReset(1));
        socket->_is_hc_related_ref_held = false;
        socket->Revive(1);
        ASSERT_EQ(0, AttachRq(2));
        ASSERT_NO_FATAL_FAILURE(connect());
        fail_at = -1;
        auto next = PrpcHeader(1);
        ASSERT_EQ(0, next.append_user_data_with_rdma_keys(
                recv_buffer, 1, [](void*) {}, {17, 0}, butil::IOBuf::RdmaAccess::LOCAL_ONLY));
        ASSERT_EQ(0, socket->Write(&next));
        EXPECT_EQ(0, socket->_unwritten_bytes.load());
        expected_output += policy::RpcHeader::SIZE + 1;
    }
}

TEST_F(RdmaReadVerbsTest, shared_blocks_follow_independent_send_and_read_completions) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Send requires the device's scatter/gather limit";
    }
    uint32_t bytes = 128 * 1024;
    uint32_t body = butil::HostToNet32(bytes);
    butil::IOBuf rpc[2];
    std::weak_ptr<std::vector<char>> sources[2];
    for (size_t i = 0; i < 2; ++i) {
        auto block = std::make_shared<std::vector<char>>(policy::RpcHeader::SIZE + bytes);
        memcpy(block->data(), "PRPC", 4);
        memcpy(block->data() + 4, &body, sizeof(body));
        sources[i] = block;
        ASSERT_EQ(0, rpc[i].append_user_data_with_rdma_keys(
            block->data(), block->size(), [block](void*) {}, {17, 23}));
        ASSERT_EQ(0, rq->SetupWrite(bytes, &rpc[i]));
    }
    rq->_sbuf.resize(rq->_sq_size);
    butil::IOBuf* from[]{&rpc[0], &rpc[1]};
    auto total = static_cast<ssize_t>(rpc[0].size() + rpc[1].size());
    ASSERT_EQ(total, rq->Send(from, 2));
    ASSERT_FALSE(posted.empty());

    // READ_DONE retires the second publication while SEND still owns both buffers.
    ASSERT_EQ(0, ReceiveReadResult(2, 0, 0));
    EXPECT_EQ(bytes, socket->_unwritten_bytes.load());
    EXPECT_FALSE(sources[1].expired());

    // Drive the send queue until a completion covers the last shared buffer.
    while (!(posted.back().flags & IBV_SEND_SIGNALED)) {
        ASSERT_GT(rq->_remote_rq_window_size.load(), 0u);
        butil::IOBuf next;
        ASSERT_EQ(0, next.append_user_data_with_rdma_keys(
                recv_buffer, 1, [](void*) {}, {17, 0}, butil::IOBuf::RdmaAccess::LOCAL_ONLY));
        butil::IOBuf* data = &next;
        ASSERT_EQ(1, rq->Send(&data, 1));
    }
    for (const auto& wr : posted) {
        if (wr.flags & IBV_SEND_SIGNALED) {
            ibv_wc cqe{};
            cqe.opcode = IBV_WC_SEND;
            cqe.wr_id = wr.id;
            ASSERT_EQ(0, rq->HandleCompletion(cqe));
        }
    }
    EXPECT_TRUE(sources[1].expired());
    EXPECT_FALSE(sources[0].expired());

    ASSERT_EQ(0, ReceiveReadResult(1, 0, 0));
    EXPECT_EQ(0, socket->_unwritten_bytes.load());
    EXPECT_TRUE(sources[0].expired());
}

static void MakeMockReadRpc(uint32_t bytes, butil::IOBuf* rpc) {
    *rpc = PrpcHeader(bytes);
    auto source = std::make_shared<std::string>(bytes, 'a');
    ASSERT_EQ(0, rpc->append_user_data_with_rdma_keys(
            &(*source)[0], bytes, [source](void*) {}, {17, 23}));
}

TEST_F(RdmaReadVerbsTest, queued_send_completes_before_read_done_and_stops_at_shutdown) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Send requires the device's scatter/gather limit";
    }
    ASSERT_EQ(0, socket->ResetFileDescriptor(Socket::STREAM_FAKE_FD));
    socket->_ssl_state = SSL_OFF;
    RdmaTransportOf(socket)->_rdma_state = RdmaTransport::RDMA_ON;
    rq->_sbuf.resize(rq->_sq_size);
    uint32_t bytes = 128 * 1024;
    struct Completion {
        bthread::CountdownEvent done;
        int error{-1};
    } completed[3];
    Socket::WriteOptions options[3];
    butil::IOBuf messages[3];
    ASSERT_NO_FATAL_FAILURE(MakeMockReadRpc(bytes, &messages[0]));
    options[0].attachment_size = bytes;
    messages[1] = PrpcHeader(0);
    options[1].shutdown_write = true;
    ASSERT_NO_FATAL_FAILURE(MakeMockReadRpc(bytes, &messages[2]));
    options[2].attachment_size = bytes;
    auto enqueue = [&](size_t i) {
        options[i].notify_on_success = true;
        ASSERT_EQ(0, bthread_id_create(&options[i].id_wait, &completed[i],
            [](bthread_id_t id, void* arg, int rc) {
                auto completion = static_cast<Completion*>(arg);
                completion->error = rc;
                completion->done.signal();
                return bthread_id_unlock_and_destroy(id);
            }));
        EXPECT_EQ(0, socket->Write(&messages[i], &options[i]));
    };
    butil::IOBuf wire;
    auto post = [&](ibv_send_wr* wr) {
        if (wire.empty()) {
            // Queue READ, SEND with shutdown, then a READ that must never be published.
            enqueue(0);
            enqueue(1);
            enqueue(2);
        }
        for (int i = 0; i < wr->num_sge; ++i) {
            auto& sge = wr->sg_list[i];
            wire.append(reinterpret_cast<void*>(sge.addr), sge.length);
        }
    };
    qp.qp_context = &post;
    context.ops.post_send = [](ibv_qp* qp, ibv_send_wr* wr, ibv_send_wr**) {
        (*static_cast<decltype(post)*>(qp->qp_context))(wr);
        return 0;
    };
    auto initial = PrpcHeader(0);
    ASSERT_EQ(0, socket->Write(&initial));
    int rc = completed[2].done.timed_wait(butil::seconds_from_now(3));
    if (rc != 0) {
        socket->SetFailed();
    }
    EXPECT_EQ(0, rc);
    for (auto& opt : options) {
        EXPECT_EQ(0, bthread_id_join(opt.id_wait));
    }
    EXPECT_EQ(0, completed[0].error);
    EXPECT_EQ(0, completed[1].error);
    EXPECT_EQ(ESHUTDOWNWRITE, completed[2].error);
    EXPECT_FALSE(socket->Failed());
    rdma::ReadFrame frame;
    for (uint64_t id : {0u, 1u, 0u}) {
        ASSERT_EQ(0, rdma::ParseReadFrameHeader(wire, 1, bytes, &frame));
        EXPECT_EQ(id, frame.transfer_id);
        wire.pop_front(frame.header_size + frame.inline_size);
    }
    EXPECT_TRUE(wire.empty());
    EXPECT_EQ(bytes, socket->_unwritten_bytes.load());
    ASSERT_EQ(0, rq->_read_session->ReleasePublication(1, 0));
    EXPECT_EQ(0, socket->_unwritten_bytes.load());
}

TEST_F(RdmaReadVerbsTest, publish_only_within_body_and_peer_receive_limits) {
    GFLAGS_NAMESPACE::FlagSaver flags;
    uint32_t limit = (1U << 20) + 1;
    auto check = [&](uint32_t bytes) {
        butil::IOBuf rpc;
        ASSERT_NO_FATAL_FAILURE(MakeMockReadRpc(bytes, &rpc));
        size_t original_size = rpc.size();
        ASSERT_EQ(0, rq->SetupWrite(bytes, &rpc));
        rdma::ReadFrame frame;
        ASSERT_EQ(0, rdma::ParseReadFrameHeader(rpc, 1, UINT32_MAX, &frame));
        if (bytes == limit) {
            EXPECT_EQ(bytes, frame.attachment_size);
            ASSERT_NE(0u, frame.transfer_id);
            ASSERT_EQ(0, ReceiveReadResult(frame.transfer_id, 0, 0));
        } else {
            EXPECT_EQ(0u, frame.transfer_id);
            EXPECT_EQ(0u, frame.header_size);
            EXPECT_EQ(original_size, rpc.size());
            EXPECT_EQ(original_size, frame.inline_size);
            EXPECT_TRUE(rq->_read_session->_published.empty());
        }
    };
    // The local target pool only holds 4 KiB. Outgoing READs are bounded
    // by our body limit and the other end's advertised target capacity.
    for (bool smaller_peer : {false, true}) {
        FLAGS_max_body_size = smaller_peer ? 2 * limit : limit;
        remote.read_max_size = smaller_peer ? limit : 2 * limit;
        ASSERT_EQ(0, AttachRq(2));
        ASSERT_NO_FATAL_FAILURE(check(limit));
        ASSERT_NO_FATAL_FAILURE(check(limit + 1));
    }
}

TEST_F(RdmaReadVerbsTest, malformed_control_cannot_retire_a_publication_or_return_credits) {
    constexpr uint32_t bytes = 128 * 1024;
    butil::IOBuf rpc;
    ASSERT_NO_FATAL_FAILURE(MakeMockReadRpc(bytes, &rpc));
    ASSERT_EQ(0, rq->SetupWrite(bytes, &rpc));
    auto session = rq->_read_session.get();
    struct { uint32_t imm, bytes, reason; } invalid[] = {
        {0x90000000u, 8, EAGAIN}, {0x80000000u, 12, EAGAIN}, {0x90000000u, 0, EAGAIN},
        {0x90000000u, 12, 0}, {0x90000000u, 12, UINT32_MAX},
        {0xa0000000u, 8, 0}, {0x90010000u, 12, EAGAIN},  // Unspent control credit.
    };
    uint64_t id = butil::HostToNet64(1);
    memcpy(recv_buffer, &id, sizeof(id));
    for (auto test : invalid) {
        SCOPED_TRACE(testing::Message() << test.imm << " bytes=" << test.bytes
                                        << " reason=" << test.reason);
        uint32_t reason = butil::HostToNet32(test.reason);
        memcpy(recv_buffer + sizeof(id), &reason, sizeof(reason));
        EXPECT_EQ(-1, ReceiveControl(test.imm, test.bytes));
        EXPECT_EQ(EPROTO, errno);
        EXPECT_NE(nullptr, session->_published.seek(1));
        EXPECT_EQ(bytes, socket->_unwritten_bytes.load());
        EXPECT_EQ(0u, session->_control_credits_to_return.load());
    }
    ASSERT_EQ(0, ReceiveReadResult(1, 0, EAGAIN));
    EXPECT_TRUE(session->_published.empty());
    EXPECT_EQ(0, socket->_unwritten_bytes.load());
    EXPECT_EQ(1u, session->_control_credits_to_return.load());
}

TEST_F(RdmaReadVerbsTest, late_read_done_cannot_retire_publication) {
    uint32_t bytes = 128 * 1024;
    butil::IOBuf rpc;
    ASSERT_NO_FATAL_FAILURE(MakeMockReadRpc(bytes, &rpc));
    ASSERT_EQ(0, rq->SetupWrite(bytes, &rpc));
    auto session = rq->_read_session.get();
    {
        std::lock_guard<bthread::Mutex> lock(session->_mutex);
        auto entry = session->_published.seek(1);
        ASSERT_NE(nullptr, entry);
        entry->deadline_us = butil::gettimeofday_us() - 1;
        session->_published_deadline_us = entry->deadline_us;
    }
    EXPECT_EQ(-1, ReceiveReadResult(1, 0, 0));
    EXPECT_EQ(ETIMEDOUT, errno);
    EXPECT_EQ(bytes, socket->_unwritten_bytes.load());
    EXPECT_EQ(1u, session->_published.size());
    ASSERT_NO_FATAL_FAILURE(RunDelayedReadTimer());
    EXPECT_EQ(0, socket->_unwritten_bytes.load());
}

TEST_F(RdmaReadVerbsTest, waiting_reads_return_credits_and_resume_in_completion_order) {
    struct Allocator : rdma::ReadTargetAllocator {
        rdma::ReadTargetFuture Allocate(size_t, uint64_t) override {
            promises.emplace_back();
            return promises.back().GetFuture();
        }
        std::vector<rdma::ReadTargetPromise> promises;
    };
    uint16_t window = rq->_remote_window_capacity;
    ASSERT_GT(window, 2u);
    rdma::FLAGS_rdma_read_max_receives = window - 1;
    auto session = rq->_read_session.get();
    auto custom = std::make_shared<Allocator>();
    session->_target_allocator = custom;
    rdma::ReadFrame frame;
    frame.attachment_size = 1;
    frame.inline_size = 12;
    char inner[12]{'P', 'R', 'P', 'C', 0, 0, 0, 1, 0, 0, 0, 0};
    for (uint16_t i = 1; i <= window; ++i) {
        frame.transfer_id = i;
        frame.segments = {{100u + i, 1, 22}};
        butil::IOBuf wire;
        ASSERT_EQ(0, rdma::AppendReadFrameHeader(frame, &wire));
        wire.append(inner, sizeof(inner));
        ASSERT_NO_FATAL_FAILURE(Receive(wire));
    }
    // Before parsing, the whole data window is occupied. A further RECV
    // must be rejected without appending its bytes to the pending frames.
    EXPECT_EQ(0u, rq->TakeCredits());
    ibv_wc excess{};
    excess.opcode = IBV_WC_RECV;
    excess.byte_len = 4;
    EXPECT_EQ(-1, rq->HandleCompletion(excess));
    EXPECT_EQ(EPROTO, errno);
    EXPECT_EQ(-1, ReceiveControl(1, 0));  // No data credit was spent.
    EXPECT_EQ(EPROTO, errno);
    EXPECT_EQ(-1, ReturnControlCredits(1));  // No control credit was spent.
    EXPECT_EQ(EPROTO, errno);
    rdma::ReadInputBatch batch;
    ASSERT_EQ(0, session->Progress(true, &batch));
    ASSERT_EQ(window, batch.parts.size());
    ASSERT_EQ(window - 1u, custom->promises.size());
    EXPECT_EQ(ENOBUFS, batch.parts.back().allocation_error);
    uint32_t credits = 0;
    for (auto& wr : posted) {
        ASSERT_EQ(IBV_WR_SEND_WITH_IMM, wr.opcode);
        credits += wr.imm & UINT16_MAX;
    }
    EXPECT_EQ(window, credits);
    auto head = batch.parts[0].ready;
    auto second = batch.parts[1].ready;
    ASSERT_TRUE(head && second);

    // The second grant must make progress without waiting for the first promise.
    custom->promises[1].SetTarget(&held_page);
    ASSERT_EQ(0, session->Progress(true, &batch));
    EXPECT_TRUE(batch.parts.empty());
    ASSERT_EQ(IBV_WR_RDMA_READ, posted.back().opcode);
    EXPECT_EQ(102u, posted.back().remote_address);
    ASSERT_EQ(0, session->CompleteReadBatch(posted.back().id));
    EXPECT_EQ(0, second->Wait());
    EXPECT_TRUE(head->IsPending());
    session->Fail(ECONNRESET);
    EXPECT_EQ(ECONNRESET, head->Wait());
    EXPECT_TRUE(custom->promises[0].cancelled());
    EXPECT_FALSE(custom->promises[1].cancelled());
}

}  // namespace rdma_test
}  // namespace brpc

#endif  // BRPC_WITH_RDMA
