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
#include <thread>
#include <gflags/gflags.h>
#include <gtest/gtest.h>
#include "brpc/channel.h"
#include "brpc/checksum.h"
#include "brpc/compress.h"
#include "brpc/global.h"
#include "brpc/input_messenger.h"
#include "brpc/policy/baidu_rpc_meta.pb.h"
#include "brpc/policy/baidu_rpc_protocol.h"
#include "brpc/policy/http_rpc_protocol.h"
#include "brpc/policy/rpc_message_with_attachment.h"
#include "brpc/rdma/rdma_endpoint.h"
#include "brpc/rdma/rdma_read_frame.h"
#include "brpc/rdma/rdma_helper.h"
#include "brpc/rdma/rq_connection.h"
#include "brpc/rdma_transport.h"
#include "brpc/server.h"
#include "bthread/task_group.h"
#include "butil/memory/scope_guard.h"
#include "butil/raw_pack.h"
#include "echo.pb.h"

namespace brpc {
DECLARE_bool(usercode_in_pthread);
namespace rdma {
namespace {

class RdmaReadDeliveryTest : public ::testing::Test {
protected:
    void SetUp() override {
        GlobalInitializeOrDie();
    }

    void OpenSocket() {
        ASSERT_EQ(0, messenger.AddNonProtocolHandler(handler));
        OpenSocket(&messenger);
    }

    void OpenSocket(InputMessenger* user) {
        SocketOptions options;
        options.socket_mode = SOCKET_MODE_RDMA;
        options.user = user;
        SocketId id;
        ASSERT_EQ(0, Socket::Create(options, &id));
        ASSERT_EQ(0, Socket::Address(id, &socket));
        transport = static_cast<RdmaTransport*>(socket->_transport.get());
    }

    void TearDown() override {
        if (socket != nullptr) {
            socket->set_user(nullptr);
            socket->SetFailed();
        }
    }

    // One payload byte and no serialized meta.
    static butil::IOBuf Header() {
        char header[12] = {'P', 'R', 'P', 'C'};
        butil::RawPacker(header + 4).pack32(1).pack32(0);
        butil::IOBuf buf;
        buf.append(header, sizeof(header));
        return buf;
    }

    int Deliver(uint64_t received_us, ReadInputBatch* batch, InputMessageClosure* last) {
        return transport->ProcessRdmaMessages(transport->GetRdmaEp()->_input_processor,
                                              received_us, 0, batch, last);
    }

    int DeliverPrpcRead();

    InputMessageHandler handler{policy::ParseRpcMessage, [](InputMessageBase* msg) { msg->Destroy(); },
                                nullptr, nullptr, "baidu_std"};
    InputMessenger messenger;
    SocketUniquePtr socket;
    RdmaTransport* transport{nullptr};
};

// The test driver is the only producer for these synthetic receives.
void CancelPendingAttachment(ReadAttachmentReady* ready) {
    if (ready->IsPending()) {
        ready->Finish(ECANCELED);
    }
}

TEST_F(RdmaReadDeliveryTest, read_rejects_custom_verifiers_even_after_authentication) {
    GFLAGS_NAMESPACE::FlagSaver flags;
    FLAGS_rdma_use_polling = false;
    handler.verify = [](const InputMessageBase* input) {
        auto msg = static_cast<const policy::RpcMessageWithAttachment*>(input);
        EXPECT_EQ(0u, msg->rdma_read_attachment_size);
        return true;
    };
    ASSERT_EQ(0, messenger.AddNonProtocolHandler(handler));
    for (bool authenticate_first : {false, true}) {
        SCOPED_TRACE(authenticate_first);
        ASSERT_NO_FATAL_FAILURE(OpenSocket(&messenger));
        if (authenticate_first) {
            ReadInputBatch send;
            send.parts.emplace_back();
            send.parts.back().data = Header();
            send.parts.back().data.append("S");
            InputMessageClosure last;
            ASSERT_EQ(0, Deliver(100, &send, &last));
            ASSERT_TRUE(socket->IsAuthenticated());
        }
        EXPECT_EQ(-1, DeliverPrpcRead());
        EXPECT_EQ(EPROTONOSUPPORT, socket->non_zero_error_code());
    }
}

TEST_F(RdmaReadDeliveryTest, deferred_refusal_never_dispatches_a_partial_rpc_to_custom_handler) {
    handler.process = [](InputMessageBase* msg) {
        ADD_FAILURE() << "A refused attachment reached the custom handler";
        msg->Destroy();
    };
    ASSERT_NO_FATAL_FAILURE(OpenSocket());
    ReadInputBatch batch;
    batch.parts.emplace_back();
    auto& part = batch.parts.back();
    auto ready = std::make_shared<ReadAttachmentReady>();
    BRPC_SCOPE_EXIT { CancelPendingAttachment(ready.get()); };
    ready->deliver_attachment = true;
    part.ready = ready;
    part.data = Header();
    part.rpc_header.protocol = PROTOCOL_BAIDU_STD;
    part.rpc_header.body_size = part.attachment_size = 1;
    InputMessageClosure last;
    ASSERT_EQ(0, Deliver(100, &batch, &last));
    ASSERT_FALSE(socket->Failed());
    ready->allocation_error = EAGAIN;
    ready->Finish(0);
    auto deadline = butil::monotonic_time_ms() + 3000;
    while (!socket->Failed()) {
        ASSERT_LT(butil::monotonic_time_ms(), deadline);
        bthread_usleep(1000);
    }
    EXPECT_EQ(EPROTONOSUPPORT, socket->non_zero_error_code());
}

TEST_F(RdmaReadDeliveryTest, later_passthrough_is_parsed_while_read_waits) {
    // Event mode leaves the last passthrough message for the caller to process.
    GFLAGS_NAMESPACE::FlagSaver flags;
    FLAGS_rdma_use_polling = false;
    ASSERT_NO_FATAL_FAILURE(OpenSocket());
    InputMessageClosure last;
    ReadInputBatch first;
    first.parts.emplace_back();
    first.parts.back().data = Header();
    first.new_bytes = 12;
    ASSERT_EQ(0, Deliver(100, &first, &last));

    ReadInputBatch batch;
    batch.parts.resize(3);
    batch.parts[0].data.append("A");
    auto ready = std::make_shared<ReadAttachmentReady>();
    BRPC_SCOPE_EXIT { CancelPendingAttachment(ready.get()); };
    auto& read = batch.parts[1];
    read.ready = ready;
    read.rpc_header.protocol = PROTOCOL_BAIDU_STD;
    read.rpc_header.body_size = 1;
    read.attachment_size = 1;
    read.data = Header();
    auto released = std::make_shared<std::promise<void>>();
    auto processed = released->get_future();
    ASSERT_EQ(0, read.data.append_user_data(new char('B'), 1, [released](void* p) {
        delete static_cast<char*>(p);
        released->set_value();
    }));
    auto& tail = batch.parts[2].data;
    tail = Header();
    tail.append("C");
    tail.append(Header());
    tail.append("D");
    batch.new_bytes = 40;

    // Bound the test even if the poller regresses to waiting for B inline.
    auto delivery = std::async(std::launch::async, [&] {
        return Deliver(200, &batch, &last);
    });
    auto status = delivery.wait_for(std::chrono::seconds(3));
    if (status != std::future_status::ready) {
        ready->Finish(ETIMEDOUT);
    }
    ASSERT_EQ(std::future_status::ready, status);
    ASSERT_EQ(0, delivery.get());
    DestroyingPtr<policy::RpcMessageWithAttachment> last_parsed(
        static_cast<policy::RpcMessageWithAttachment*>(last.release()));
    ASSERT_NE(nullptr, last_parsed.get());
    EXPECT_TRUE(last_parsed->payload.equals("D"));
    SocketStat stat{};
    socket->UpdateStatsEverySecond(butil::cpuwide_time_us() / 1000);
    socket->GetStat(&stat);
    EXPECT_EQ(4u, stat.in_num_messages_m);
    EXPECT_EQ(52u, stat.in_size_m);
    EXPECT_EQ(std::future_status::timeout, processed.wait_for(std::chrono::seconds(0)));
    ready->Finish(0);
    EXPECT_EQ(std::future_status::ready, processed.wait_for(std::chrono::seconds(3)));
}

// Signal when the last IOBuf reference to the supplied bytes is released.
std::future<void> AppendObservedBlock(std::shared_ptr<std::string> storage, butil::IOBuf* out) {
    auto released = std::make_shared<std::promise<void>>();
    EXPECT_EQ(0, out->append_user_data(&(*storage)[0], storage->size(),
        [storage, released](void*) { released->set_value(); }));
    return released->get_future();
}

struct PendingRpc {
    std::shared_ptr<ReadAttachmentReady> ready{std::make_shared<ReadAttachmentReady>()};
    std::future<void> target_released;
    butil::IOBuf wire;
    std::shared_ptr<std::string> target{std::make_shared<std::string>("attachment")};
    bthread_t worker{INVALID_BTHREAD};

    ~PendingRpc() {
        CancelPendingAttachment(ready.get());
        if (worker != INVALID_BTHREAD) {
            bthread_join(worker, nullptr);
        }
    }

    void Build(policy::RpcMeta meta, const google::protobuf::Message& body) {
        meta.set_attachment_size(target->size());
        std::string body_bytes = body.SerializeAsString();
        if (meta.checksum_with_attachment()) {
            Controller checksum;
            butil::IOBuf body_buf, attachment_buf;
            body_buf.append(body_bytes);
            attachment_buf.append(*target);
            ComputeDataChecksum({&body_buf, &checksum, &attachment_buf}, CHECKSUM_TYPE_CRC32C);
            meta.set_checksum_value(checksum._checksum_value);
        }
        std::string meta_bytes = meta.SerializeAsString();
        char header[policy::RpcHeader::SIZE] = {'P', 'R', 'P', 'C'};
        butil::RawPacker(header + 4).pack32(meta_bytes.size() + body_bytes.size() + target->size())
                                    .pack32(meta_bytes.size());
        wire.append(header, sizeof(header));
        wire.append(meta_bytes);
        wire.append(body_bytes);
        target_released = AppendObservedBlock(target, &wire);
    }

    // Run the handler in an identifiable bthread. With an uncontended call ID,
    // its first blocking operation is waiting for the READ attachment.
    void StartAndAwaitRead(Socket* socket, Protocol::ProcessRequest process, void* arg) {
        auto parsed = policy::ParseRpcMessage(&wire, socket, false, arg);
        ASSERT_TRUE(parsed.is_ok());
        auto msg = static_cast<policy::RpcMessageWithAttachment*>(parsed.message());
        ASSERT_NE(nullptr, msg);
        msg->attachment_ready = ready;
        msg->rdma_read_attachment_size = target->size();
        msg->_process = process;
        msg->_arg = arg;
        msg->_received_us = butil::cpuwide_time_us();
        socket->ReAddress(&msg->_socket);
        socket->PostponeEOF();
        int rc = bthread_start_background(&worker, nullptr, Transport::ProcessInputMessage, msg);
        if (rc != 0) {
            msg->Destroy();
        }
        ASSERT_EQ(0, rc);
        auto task = bthread::TaskGroup::address_meta(worker);
        auto until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (task->current_waiter.load(butil::memory_order_acquire) == nullptr) {
            ASSERT_LT(std::chrono::steady_clock::now(), until) << "Handler did not block on READ";
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
};

TEST_F(RdmaReadDeliveryTest, request_checksum_waits_for_final_dma_bytes) {
    ASSERT_NO_FATAL_FAILURE(OpenSocket());
    class Service : public test::EchoService {
    public:
        std::atomic<int> calls{0};
        void Echo(google::protobuf::RpcController* controller, const test::EchoRequest* request,
                  test::EchoResponse*, google::protobuf::Closure* done) override {
            auto cntl = static_cast<Controller*>(controller);
            EXPECT_EQ("inline request", request->message());
            EXPECT_TRUE(cntl->request_attachment().equals("attachment"));
            ++calls;
            // The delivery fixture has no connected peer to send a reply to.
            cntl->CloseConnection("synthetic request completed");
            done->Run();
        }
    } service;
    GFLAGS_NAMESPACE::FlagSaver flags;
    FLAGS_usercode_in_pthread = false;
    Server server;
    ASSERT_EQ(0, server.AddService(&service, SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(0, nullptr));
    BRPC_SCOPE_EXIT { server.Stop(0); server.Join(); };
    policy::RpcMeta meta;
    meta.set_correlation_id(1);
    meta.mutable_request()->set_service_name(test::EchoService::descriptor()->full_name());
    meta.mutable_request()->set_method_name("Echo");
    meta.set_checksum_type(CHECKSUM_TYPE_CRC32C);
    meta.set_checksum_with_attachment(true);
    test::EchoRequest request;
    request.set_message("inline request");

    for (int result : {EIO, 0}) {
        SCOPED_TRACE(result);
        PendingRpc pending;
        ASSERT_NO_FATAL_FAILURE(pending.Build(meta, request));
        pending.target->front() = '?';
        ASSERT_NO_FATAL_FAILURE(pending.StartAndAwaitRead(socket.get(), policy::ProcessRpcRequest,
                                                          &server));
        EXPECT_EQ(0, service.calls.load());
        pending.target->front() = 'a';
        pending.ready->Finish(result);
        ASSERT_EQ(std::future_status::ready,
                  pending.target_released.wait_for(std::chrono::seconds(3)));
        EXPECT_EQ(result == 0 ? 1 : 0, service.calls.load());
    }
}

TEST_F(RdmaReadDeliveryTest, timeout_can_destroy_response_before_admitted_read_finishes) {
    ASSERT_NO_FATAL_FAILURE(OpenSocket());
    class Completion : public google::protobuf::Closure {
    public:
        std::atomic<int> calls{0};
        std::promise<void> done;
        void Run() override {
            if (calls.fetch_add(1) == 0) {
                done.set_value();
            }
        }
    } completion;
    auto completed = completion.done.get_future();
    auto cntl = std::unique_ptr<Controller>(new Controller);
    auto response = std::unique_ptr<test::EchoResponse>(new test::EchoResponse);
    response->set_message("unchanged");
    cntl->_response = response.get();
    cntl->_done = &completion;
    cntl->set_max_retry(0);
    auto cid = cntl->call_id();
    ASSERT_EQ(0, bthread_id_lock_and_reset_range(cid, nullptr, 2));
    cntl->set_used_by_rpc();
    socket->ReAddress(&cntl->_current_call.sending_sock);
    ASSERT_EQ(0, bthread_id_unlock(cid));
    policy::RpcMeta meta;
    meta.set_correlation_id(cntl->current_id().value);
    meta.mutable_response()->set_error_code(0);
    (*meta.mutable_user_fields())["attempt"] = "late";
    test::EchoResponse late;
    late.set_message("late response");
    PendingRpc pending;
    ASSERT_NO_FATAL_FAILURE(pending.Build(meta, late));
    ASSERT_NO_FATAL_FAILURE(pending.StartAndAwaitRead(socket.get(), policy::ProcessRpcResponse, nullptr));

    // Drive the same base-ID error as the RPC timer while the posted READ
    // still owns its target. Completing the call must not require a READ CQE.
    EXPECT_EQ(0, bthread_id_error(cid, ERPCTIMEDOUT));
    auto status = completed.wait_for(std::chrono::seconds(3));
    if (status != std::future_status::ready) {
        pending.ready->Finish(0);
    }
    Join(cid);
    ASSERT_EQ(std::future_status::ready, status);
    EXPECT_EQ(ERPCTIMEDOUT, cntl->ErrorCode());
    EXPECT_EQ("unchanged", response->message());
    EXPECT_TRUE(cntl->response_attachment().empty());
    EXPECT_TRUE(cntl->response_user_fields()->empty());
    EXPECT_EQ(std::future_status::timeout,
              pending.target_released.wait_for(std::chrono::seconds(0)));
    cntl.reset();
    response.reset();
    pending.ready->Finish(0);
    EXPECT_EQ(std::future_status::ready,
              pending.target_released.wait_for(std::chrono::seconds(3)));
    EXPECT_EQ(1, completion.calls.load());
}

TEST_F(RdmaReadDeliveryTest, read_requires_a_complete_progressive_http_message) {
    GFLAGS_NAMESPACE::FlagSaver flags;
    FLAGS_rdma_disable_bthread = true;
    ASSERT_EQ(0, messenger.AddNonProtocolHandler({policy::ParseHttpMessage, [](InputMessageBase* msg) {
        EXPECT_TRUE(static_cast<policy::HttpContext*>(msg)->is_stage2());
        msg->Destroy();
    }, nullptr, nullptr, "http"}));
    ASSERT_EQ(0, messenger.AddNonProtocolHandler(handler));
    for (bool complete_body : {false, true}) {
        SCOPED_TRACE(complete_body);
        ASSERT_NO_FATAL_FAILURE(OpenSocket(&messenger));
        socket->read_will_be_progressive(CONNECTION_TYPE_SHORT);
        InputMessageClosure last;
        ReadInputBatch headers;
        headers.parts.emplace_back();
        headers.parts.back().data.append("POST /echo HTTP/1.1\r\nContent-Length: 4\r\n\r\n");
        ASSERT_EQ(0, Deliver(100, &headers, &last));
        ASSERT_NE(nullptr, socket->parsing_context());
        ASSERT_TRUE(transport->GetRdmaEp()->_input_processor.read_buf().empty());

        ReadInputBatch next;
        if (complete_body) {
            next.parts.emplace_back();
            next.parts.back().data.append("body");
        }
        next.parts.emplace_back();
        auto& read = next.parts.back();
        read.ready = std::make_shared<ReadAttachmentReady>();
        read.ready->Finish(0);
        read.rpc_header.protocol = PROTOCOL_BAIDU_STD;
        read.rpc_header.body_size = 1;
        read.attachment_size = 1;
        read.data = Header();
        read.data.append("R");
        if (complete_body) {
            EXPECT_EQ(0, Deliver(200, &next, &last));
            EXPECT_EQ(nullptr, socket->parsing_context());
            socket->SetFailed();
        } else {
            EXPECT_EQ(-1, Deliver(200, &next, &last));
            EXPECT_EQ(EPROTO, socket->non_zero_error_code());
        }
    }
}

TEST_F(RdmaReadDeliveryTest, polling_last_passthrough_callback_can_exit_bthread) {
    GFLAGS_NAMESPACE::FlagSaver flags;
    FLAGS_rdma_use_polling = true;
    FLAGS_rdma_disable_bthread = true;
    handler.process = [](InputMessageBase* msg) {
        msg->Destroy();
        bthread_exit(nullptr);
    };
    ASSERT_NO_FATAL_FAILURE(OpenSocket());
    // Exercise both a plain data CQ batch and a one-sided passthrough batch.
    for (bool framed : {false, true}) {
        auto deliver = [&] {
            InputMessageClosure last;
            auto data = Header();
            data.append("A");
            if (framed) {
                ReadInputBatch input;
                input.parts.emplace_back();
                input.parts.back().data.swap(data);
                Deliver(100, &input, &last);
            } else {
                auto& processor = transport->GetRdmaEp()->_input_processor;
                processor.read_buf().append(data);
                processor.ProcessNewMessage(data.size(), false, 100, 0, last);
            }
            ADD_FAILURE() << "The batch must run its last callback before returning";
        };
        bthread_t tid;
        ASSERT_EQ(0, bthread_start_background(&tid, nullptr, [](void* arg) -> void* {
            (*static_cast<decltype(deliver)*>(arg))();
            return nullptr;
        }, &deliver));
        ASSERT_EQ(0, bthread_join(tid, nullptr));
    }
}

TEST_F(RdmaReadDeliveryTest, parser_consumed_partial_message_before_read) {
    // Model a streaming parser that consumed every byte of an incomplete RPC.
    handler.parse =
        [](butil::IOBuf* data, Socket*, bool, const void*) {
            data->clear();
            return MakeParseError(PARSE_ERROR_NOT_ENOUGH_DATA);
        };
    ASSERT_NO_FATAL_FAILURE(OpenSocket());
    ReadInputBatch input;
    input.parts.emplace_back();
    input.parts.back().data.append("partial");
    input.new_bytes = 7;
    InputMessageClosure last;
    ASSERT_EQ(0, Deliver(100, &input, &last));
    auto& processor = transport->GetRdmaEp()->_input_processor;
    EXPECT_TRUE(processor.read_buf().empty());
    // Neither resetting size statistics nor probing empty input finishes the RPC.
    processor.ResetMsgSizeStats();
    ASSERT_EQ(0, processor.ProcessNewMessage(0, false, 100, 0, last));
    ReadInputBatch pending;
    pending.requires_message_boundary_at_end = true;
    EXPECT_EQ(-1, Deliver(200, &pending, &last));
    EXPECT_EQ(EPROTO, socket->non_zero_error_code());
    EXPECT_EQ(100u, socket->_last_readtime_us.load());
}

int RdmaReadDeliveryTest::DeliverPrpcRead() {
    ReadInputBatch input;
    input.parts.emplace_back();
    auto& part = input.parts.back();
    part.rpc_header.protocol = PROTOCOL_BAIDU_STD;
    part.rpc_header.body_size = 1;
    part.attachment_size = 1;
    part.ready = std::make_shared<ReadAttachmentReady>();
    part.ready->Finish(0);
    part.data = Header();
    auto released = AppendObservedBlock(std::make_shared<std::string>("X"), &part.data);
    input.new_bytes = part.data.size();
    InputMessageClosure last;
    int rc = Deliver(101, &input, &last);
    if (rc == 0) {
        EXPECT_EQ(std::future_status::ready, released.wait_for(std::chrono::seconds(3)));
    }
    return rc;
}

TEST_F(RdmaReadDeliveryTest, read_uses_handlers_registered_before_socket_init) {
    handler.parse =
        [](butil::IOBuf*, Socket*, bool, const void*) {
            ADD_FAILURE() << "RDMA READ reached the replacement parser";
            return MakeParseError(PARSE_ERROR_ABSOLUTELY_WRONG);
        };
    ASSERT_NO_FATAL_FAILURE(OpenSocket());
    handler.parse = policy::ParseRpcMessage;
    ASSERT_EQ(0, messenger.AddNonProtocolHandler(handler));
    EXPECT_EQ(-1, DeliverPrpcRead());
    EXPECT_EQ(EPROTO, socket->non_zero_error_code());

    ASSERT_NO_FATAL_FAILURE(OpenSocket(&messenger));
    EXPECT_EQ(0, DeliverPrpcRead());
}

TEST_F(RdmaReadDeliveryTest, read_uses_prpc_handler_after_passthrough_selects_wrapper) {
    GFLAGS_NAMESPACE::FlagSaver flags;
    FLAGS_rdma_use_polling = false;
    auto wrapper = [](butil::IOBuf* data, Socket* s, bool eof, const void* arg) {
        return policy::ParseRpcMessage(data, s, eof, arg);
    };
    ASSERT_EQ(0, messenger.AddNonProtocolHandler({wrapper, [](InputMessageBase* input) {
        auto msg = static_cast<policy::RpcMessageWithAttachment*>(input);
        EXPECT_EQ(0u, msg->rdma_read_attachment_size);
        msg->Destroy();
    }, nullptr, nullptr, "wrapped"}));
    ASSERT_EQ(0, messenger.AddNonProtocolHandler({policy::ParseRpcMessage, [](InputMessageBase* input) {
        auto msg = static_cast<policy::RpcMessageWithAttachment*>(input);
        EXPECT_EQ(1u, msg->rdma_read_attachment_size);
        EXPECT_TRUE(msg->payload.equals("X"));
        msg->Destroy();
    }, nullptr, nullptr, "direct"}));
    ASSERT_NO_FATAL_FAILURE(OpenSocket(&messenger));

    ReadInputBatch send;
    send.parts.emplace_back();
    send.parts.back().data = Header();
    send.parts.back().data.append("S");
    InputMessageClosure last;
    ASSERT_EQ(0, Deliver(100, &send, &last));
    last.reset(nullptr);
    ASSERT_EQ(0, socket->preferred_index());

    ASSERT_EQ(0, DeliverPrpcRead());
    EXPECT_EQ(1, socket->preferred_index());
}

TEST_F(RdmaReadDeliveryTest, client_with_unrelated_protocol_rejects_read_response) {
    ASSERT_NO_FATAL_FAILURE(OpenSocket(get_client_side_messenger()));
    socket->set_preferred_index(PROTOCOL_HTTP);
    EXPECT_EQ(-1, DeliverPrpcRead());
    EXPECT_EQ(EPROTO, socket->non_zero_error_code());
    EXPECT_EQ(PROTOCOL_HTTP, socket->preferred_index());
}

}  // namespace
}  // namespace rdma
}  // namespace brpc

#endif  // BRPC_WITH_RDMA
