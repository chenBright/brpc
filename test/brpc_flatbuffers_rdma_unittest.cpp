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

#include "butil/config.h"
#if BRPC_WITH_FLATBUFFERS
#if BRPC_WITH_RDMA
#include <gflags/gflags.h>
#include <gtest/gtest.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>
#include "brpc/builtin_service.pb.h"
#include "brpc/channel.h"
#include "brpc/closure_guard.h"
#include "brpc/controller.h"
#include "brpc/details/controller_private_accessor.h"
#include "brpc/errno.pb.h"
#include "brpc/flatbuffers/message.h"
#include "brpc/flatbuffers/service.h"
#include "brpc/global.h"
#include "brpc/rdma/rdma_endpoint.h"
#include "brpc/rdma/rdma_helper.h"
#include "brpc/rdma/rdma_read_session.h"
#include "brpc/rdma_transport.h"
#include "brpc/server.h"
#include "brpc/socket.h"
#include "bthread/countdown_event.h"
#include "butil/memory/scope_guard.h"
#include "butil/single_iobuf.h"
#include "butil/time.h"
#include "flatbuffers_message_generated.h"
#include "rdma_read_test_helper.h"

#if !BRPC_WITH_GLOG
namespace logging {
DECLARE_bool(crash_on_fatal_log);
}
#endif

namespace brpc {
namespace rdma {
DECLARE_uint32(rdma_read_min_avg_segment);
extern ibv_mr* (*IbvRegMr)(ibv_pd*, void*, size_t, int);
}  // namespace rdma
}  // namespace brpc

namespace {

using brpc::flatbuffers::Message;
using brpc::flatbuffers::MessageBuilder;
using brpc::flatbuffers::MethodDescriptor;
using brpc::flatbuffers::ServiceDescriptor;
using brpc_fbtest::Payload;

thread_local bool g_fail_pool_allocation = false;
thread_local bool g_fail_registration = false;

class ScopedAllocationFailures {
public:
    ScopedAllocationFailures(bool pool, bool registration) {
        g_fail_pool_allocation = pool;
        g_fail_registration = registration;
    }
    ~ScopedAllocationFailures() {
        g_fail_pool_allocation = false;
        g_fail_registration = false;
    }
private:
    DISALLOW_COPY_AND_ASSIGN(ScopedAllocationFailures);
};

void InstallAllocationHooks() {
    // Install once before the tests. Only the allocating test thread injects
    // failures; background RPC threads continue to use the real allocators.
    static auto allocate_block = butil::iobuf::blockmem_allocate;
    butil::iobuf::blockmem_allocate = [](size_t size) -> void* {
        if (g_fail_pool_allocation) {
            errno = ENOMEM;
            return nullptr;
        }
        return allocate_block(size);
    };
    static auto register_memory = brpc::rdma::IbvRegMr;
    brpc::rdma::IbvRegMr = [](ibv_pd* pd, void* data, size_t size,
                            int access) -> ibv_mr* {
        if (g_fail_registration) {
            errno = ENOMEM;
            return nullptr;
        }
        return register_memory(pd, data, size, access);
    };
}

bool IsRdmaOn(const brpc::Socket* socket) {
    if (socket == nullptr || socket->socket_mode() != brpc::SOCKET_MODE_RDMA) {
        return false;
    }
    const auto* transport =
        static_cast<const brpc::RdmaTransport*>(socket->_transport.get());
    return transport->_rdma_ep->_state.load(butil::memory_order_acquire) ==
               brpc::rdma::RdmaEndpoint::ESTABLISHED &&
           transport->_rdma_state == brpc::RdmaTransport::RDMA_ON;
}

std::string Bytes(const Message& message) {
    return std::string(reinterpret_cast<const char*>(message.data()),
                       message.size());
}

Message MakePayload(size_t text_size, int64_t value, size_t vector_size) {
    MessageBuilder builder(8);
    auto text = builder.CreateString(std::string(text_size, 'x'));
    std::vector<int32_t> numbers(vector_size);
    for (size_t i = 0; i < numbers.size(); ++i) {
        numbers[i] = static_cast<int32_t>(i) * -3;
    }
    auto values = builder.CreateVector(numbers);
    builder.Finish(brpc_fbtest::CreatePayload(builder, value, text, values));
    return builder.ReleaseMessage();
}

void ExpectReply(const Message& response, const Message& request,
                 const MethodDescriptor* method) {
    ASSERT_NE(nullptr, method);
    ASSERT_TRUE(request.Verify<Payload>());
    // Framing validation is not schema validation; the caller must do this.
    ASSERT_TRUE(response.Verify<Payload>());
    const Payload* in = request.GetRoot<Payload>();
    const Payload* out = response.GetRoot<Payload>();
    EXPECT_EQ(in->value() + method->index(), out->value());
    ASSERT_NE(nullptr, out->message());
    EXPECT_EQ(method->name() + ":" + in->message()->str(),
              out->message()->str());
    ASSERT_NE(nullptr, out->values());
    ASSERT_EQ(in->values()->size(), out->values()->size());
    for (size_t i = 0; i < in->values()->size(); ++i) {
        EXPECT_EQ(in->values()->Get(i), out->values()->Get(i));
    }
}

class Completion : public google::protobuf::Closure {
public:
    void Run() override { ++_calls; }
    int calls() const { return _calls.load(); }
private:
    std::atomic<int> _calls{0};
};

class PayloadService : public brpc::flatbuffers::Service {
public:
    PayloadService() {
        EXPECT_EQ(0, _descriptor.init(
            {"brpc_fbtest", "RdmaService", "Echo", {41}}));
    }
    const ServiceDescriptor* GetDescriptor() override { return &_descriptor; }
    void FBCallMethod(const MethodDescriptor* method,
                      google::protobuf::RpcController* controller,
                      const Message* request, Message* response,
                      google::protobuf::Closure* done) override {
        brpc::ClosureGuard done_guard(done);
        brpc::Controller* cntl = static_cast<brpc::Controller*>(controller);
        if (IsRdmaOn(brpc::ControllerPrivateAccessor(cntl).get_sending_socket())) {
            ++rdma_calls;
        }
        if (!method || _descriptor.FindMethodByIndex(method->index()) != method ||
            cntl->flatbuffers_method() != method) {
            cntl->SetFailed(brpc::ENOMETHOD, "Wrong FlatBuffers method context");
            return;
        }
        if (!request || !request->Verify<Payload>()) {
            cntl->SetFailed(brpc::EREQUEST, "Invalid Payload schema");
            return;
        }
        const Payload* in = request->GetRoot<Payload>();
        if (!in->message() || !in->values()) {
            cntl->SetFailed(brpc::EREQUEST, "Missing application fields");
            return;
        }
        const int failure = fail_next_code.exchange(0);
        if (failure != 0) {
            cntl->SetFailed(failure, "Requested one-shot application failure");
            return;
        }
        MessageBuilder builder(8);
        auto text = builder.CreateString(method->name() + ":" +
                                         in->message()->str());
        const std::vector<int32_t> numbers(in->values()->begin(),
                                           in->values()->end());
        auto values = builder.CreateVector(numbers);
        builder.Finish(brpc_fbtest::CreatePayload(
            builder, in->value() + method->index(), text, values));
        *response = builder.ReleaseMessage();
        if (defer_reply) {
            read_bytes_at_request.store(brpc::rdma_test::RequestedReadBytes().load());
            // Keep the modified reply in one source segment so the extra byte
            // can independently take the response across the READ threshold.
            size_t size = cntl->request_attachment().size();
            butil::SingleIOBuf storage;
            auto bytes = static_cast<char*>(storage.allocate(size + 1));
            if (bytes == nullptr) {
                cntl->SetFailed(ENOMEM, "Cannot allocate test response attachment");
                return;
            }
            cntl->request_attachment().copy_to(bytes, size);
            bytes[size] = '!';
            storage.append_to(&cntl->response_attachment());
            reply_ready.signal();
            resume_reply.wait();
        } else {
            cntl->response_attachment().append(cntl->request_attachment());
        }
    }
    bool defer_reply{false};
    bthread::CountdownEvent reply_ready;
    bthread::CountdownEvent resume_reply;
    std::atomic<size_t> read_bytes_at_request{0};
    std::atomic<int> rdma_calls{0};
    std::atomic<int> fail_next_code{0};
private:
    ServiceDescriptor _descriptor;
};

class FlatBuffersRdmaTest : public ::testing::Test {
protected:
    void StartServer(brpc::SocketMode mode) {
        ASSERT_EQ(0, server.AddFlatBuffersService(
            &service, brpc::SERVER_DOESNT_OWN_SERVICE));
        brpc::ServerOptions options;
        options.socket_mode = mode;
        ASSERT_EQ(0, server.Start("127.0.0.1:0", &options));
    }

    void StartChannel(brpc::SocketMode mode) {
        brpc::ChannelOptions options;
        options.protocol = "fb_rpc";
        options.connection_type = "single";
        options.socket_mode = mode;
        options.timeout_ms = 10000;
        options.connect_timeout_ms = 5000;
        options.max_retry = 0;
        ASSERT_EQ(0, channel.Init(server.listen_address(), &options));
    }

    void TearDown() override {
        server.Stop(0);
        server.Join();
    }

    void CheckTransport(bool expect_rdma) {
        brpc::SocketUniquePtr socket;
        ASSERT_EQ(0, brpc::Socket::Address(channel._server_id, &socket));
        ASSERT_EQ(expect_rdma, IsRdmaOn(socket.get()));
        if (!expect_rdma && socket->socket_mode() == brpc::SOCKET_MODE_RDMA) {
            const auto* transport =
                static_cast<const brpc::RdmaTransport*>(socket->_transport.get());
            EXPECT_EQ(brpc::rdma::RdmaEndpoint::FALLBACK_TCP,
                      transport->_rdma_ep->_state.load(butil::memory_order_acquire));
            EXPECT_EQ(brpc::RdmaTransport::RDMA_OFF, transport->_rdma_state);
        }
    }

    void RoundTrips(bool expect_rdma) {
        const MethodDescriptor* method =
            service.GetDescriptor()->FindMethodByIndex(41);
        // The last payload exceeds the RDMA pool's largest block. The tiny
        // initial builder size also exercises growth, and both peers must
        // merge multiple receive blocks into an aligned contiguous message.
        for (size_t size : {0u, 63u, 8193u, 3u * 1024 * 1024 + 17}) {
            for (bool asynchronous : {false, true}) {
                SCOPED_TRACE(size);
                SCOPED_TRACE(asynchronous);
                const Message request = MakePayload(size, 31, 19);
                const std::string original = Bytes(request);
                Message response;
                brpc::Controller cntl;
                std::string attachment(std::min<size_t>(size / 3, 131073), '\0');
                for (size_t i = 0; i < attachment.size(); ++i) {
                    attachment[i] = static_cast<char>(i % 251);
                }
                cntl.request_attachment().append(attachment);
                Completion done;
                const int calls_before = service.rdma_calls.load();
                channel.FBCallMethod(method, &cntl, &request, &response,
                                     asynchronous ? &done : nullptr);
                if (asynchronous) {
                    brpc::Join(cntl.call_id());
                    EXPECT_EQ(1, done.calls());
                }
                ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
                ASSERT_NO_FATAL_FAILURE(CheckTransport(expect_rdma));
                EXPECT_EQ(calls_before + (expect_rdma ? 1 : 0),
                          service.rdma_calls.load());
                ExpectReply(response, request, method);
                EXPECT_EQ(attachment, cntl.response_attachment().to_string());
                EXPECT_EQ(original, Bytes(request));
            }
        }

        // Error responses have no application payload. They must complete
        // sync and async calls over the negotiated transport as well.
        for (bool asynchronous : {false, true}) {
            SCOPED_TRACE(asynchronous);
            const Message request = MakePayload(16, 123, 4);
            Message response;
            brpc::Controller cntl;
            Completion done;
            service.fail_next_code = EACCES;
            const int calls_before = service.rdma_calls.load();
            channel.FBCallMethod(method, &cntl, &request, &response,
                                 asynchronous ? &done : nullptr);
            if (asynchronous) {
                brpc::Join(cntl.call_id());
                EXPECT_EQ(1, done.calls());
            }
            ASSERT_EQ(EACCES, cntl.ErrorCode()) << cntl.ErrorText();
            EXPECT_EQ(0u, response.size());
            ASSERT_NO_FATAL_FAILURE(CheckTransport(expect_rdma));
            EXPECT_EQ(calls_before + (expect_rdma ? 1 : 0),
                      service.rdma_calls.load());
        }
    }

    PayloadService service;
    brpc::Server server;
    brpc::Channel channel;
};

TEST_F(FlatBuffersRdmaTest, PoolExhaustionFallsBackToRegisteredStorage) {
    Message request;
    {
        ScopedAllocationFailures failures(true, false);
        request = MakePayload(256 * 1024, 123, 4);
    }
    ASSERT_TRUE(request.Verify<Payload>());
    const auto* block = request._iobuf.get_cur_ref().block;
    ASSERT_TRUE(block->is_user_data());
    void* data = block->data;
    const uint32_t lkey = brpc::rdma::GetLKey(data);
    ASSERT_NE(0u, lkey);
    butil::IOBuf wire;
    ASSERT_TRUE(request.append_msg_to_iobuf(wire));
    EXPECT_EQ(lkey, wire.get_first_data_meta());

    Message alias;
    alias.CopyFrom(request);
    request.Clear();
    EXPECT_TRUE(alias.Verify<Payload>());
    EXPECT_EQ(lkey, brpc::rdma::GetLKey(data));
    alias.Clear();
    EXPECT_EQ(lkey, brpc::rdma::GetLKey(data));
    wire.clear();
    EXPECT_EQ(0u, brpc::rdma::GetLKey(data));
}

// Its destructor runs after the RDMA atexit handler installed in main().
Message g_late_message;

class FlatBuffersRdmaDeathTest : public ::testing::Test {
protected:
    void SetUp() override {
        // Re-exec with a fresh RDMA context and its own exit handlers.
        GTEST_FLAG_SET(death_test_style, "threadsafe");
    }
};

TEST_F(FlatBuffersRdmaDeathTest, MessageOutlivesRdmaCleanup) {
    ASSERT_EXIT({
        g_late_message = MakePayload(3 * 1024 * 1024, 123, 4);
        void* data = g_late_message._iobuf.get_cur_ref().block->data;
        ASSERT_NE(0u, brpc::rdma::GetLKey(data));
        std::exit(0);  // Run RDMA cleanup, then the Message destructor.
    }, ::testing::ExitedWithCode(0), "");
}

#if !BRPC_WITH_GLOG
TEST_F(FlatBuffersRdmaDeathTest, ReleasesRegisteredMessageAfterRdmaDisable) {
    ASSERT_EXIT({
        Message message = MakePayload(3 * 1024 * 1024, 123, 4);
        void* data = message._iobuf.get_cur_ref().block->data;
        const uint32_t lkey = brpc::rdma::GetLKey(data);
        ASSERT_NE(0u, lkey);
        logging::FLAGS_crash_on_fatal_log = false;
        brpc::rdma::GlobalDisableRdma();
        ASSERT_FALSE(brpc::rdma::IsRdmaAvailable());
        ASSERT_EQ(lkey, brpc::rdma::GetLKey(data));
        message.Clear();
        ASSERT_EQ(0u, brpc::rdma::GetLKey(data));
        std::exit(0);
    }, ::testing::ExitedWithCode(0), "");
}
#endif  // !BRPC_WITH_GLOG

TEST_F(FlatBuffersRdmaTest, RegistrationFailureStillSupportsTcp) {
    ASSERT_NO_FATAL_FAILURE(StartServer(brpc::SOCKET_MODE_TCP));
    ASSERT_NO_FATAL_FAILURE(StartChannel(brpc::SOCKET_MODE_TCP));
    const MethodDescriptor* method =
        service.GetDescriptor()->FindMethodByIndex(41);
    for (size_t size : {256u * 1024, 3u * 1024 * 1024}) {
        SCOPED_TRACE(size);
        Message request;
        {
            ScopedAllocationFailures failures(true, true);
            request = MakePayload(size, 123, 4);
        }
        ASSERT_TRUE(request.Verify<Payload>());
        const auto* block = request._iobuf.get_cur_ref().block;
        ASSERT_TRUE(block->is_user_data());
        EXPECT_EQ(0u, brpc::rdma::GetLKey(block->data));
        butil::IOBuf wire;
        ASSERT_TRUE(request.append_msg_to_iobuf(wire));
        EXPECT_EQ(0u, wire.get_first_data_meta());

        // Receive-side reassembly must also tolerate pool and MR failures.
        const std::string original = Bytes(request);
        butil::IOBuf fragmented;
        ASSERT_EQ(0, fragmented.append(request.data(), request.size()));
        ASSERT_GT(fragmented.backing_block_num(), 1u);
        Message parsed;
        {
            ScopedAllocationFailures failures(true, true);
            ASSERT_TRUE(parsed.parse_msg_from_iobuf(
                fragmented, request.size(), 0));
        }
        ASSERT_EQ(original, Bytes(parsed));
        ASSERT_TRUE(parsed._iobuf.get_cur_ref().block->is_user_data());
        EXPECT_EQ(0u, brpc::rdma::GetLKey(
            parsed._iobuf.get_cur_ref().block->data));
        request.Clear();
        wire.clear();

        Message response;
        brpc::Controller cntl;
        channel.FBCallMethod(method, &cntl, &parsed, &response, nullptr);
        ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
        ASSERT_NO_FATAL_FAILURE(CheckTransport(false));
        ExpectReply(response, parsed, method);
        EXPECT_EQ(original, Bytes(parsed));
    }
}

TEST_F(FlatBuffersRdmaTest, RegistrationFailureReturnsRdmaMemoryError) {
    ASSERT_NO_FATAL_FAILURE(StartServer(brpc::SOCKET_MODE_RDMA));
    ASSERT_NO_FATAL_FAILURE(StartChannel(brpc::SOCKET_MODE_RDMA));
    const MethodDescriptor* method =
        service.GetDescriptor()->FindMethodByIndex(41);
    const Message warmup = MakePayload(16, 123, 4);
    Message response;
    brpc::Controller cntl;
    channel.FBCallMethod(method, &cntl, &warmup, &response, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_NO_FATAL_FAILURE(CheckTransport(true));

    Message request;
    {
        ScopedAllocationFailures failures(true, true);
        request = MakePayload(256 * 1024, 123, 4);
    }
    ASSERT_TRUE(request.Verify<Payload>());
    const int calls_before = service.rdma_calls.load();
    cntl.Reset();
    response.Clear();
    channel.FBCallMethod(method, &cntl, &request, &response, nullptr);
    EXPECT_EQ(brpc::ERDMAMEM, cntl.ErrorCode()) << cntl.ErrorText();
    EXPECT_EQ(calls_before, service.rdma_calls.load());
    EXPECT_TRUE(request.Verify<Payload>());
}

TEST_F(FlatBuffersRdmaTest, ProtocolAdmissionAndChannelOptions) {
    EXPECT_TRUE(brpc::rdma::SupportedByRdma("fb_rpc"));
    EXPECT_TRUE(brpc::rdma::SupportedByRdma("baidu_std"));
    EXPECT_FALSE(brpc::rdma::SupportedByRdma("http"));
    ASSERT_NO_FATAL_FAILURE(StartServer(brpc::SOCKET_MODE_TCP));
    brpc::ChannelOptions options;
    options.socket_mode = brpc::SOCKET_MODE_RDMA;
    options.connection_type = "single";
    brpc::Channel baidu;
    ASSERT_EQ(0, baidu.Init(server.listen_address(), &options));
    options.protocol = "fb_rpc";
    for (const char* connection_type : {"single", "pooled", "short"}) {
        SCOPED_TRACE(connection_type);
        brpc::Channel candidate;
        options.connection_type = connection_type;
        ASSERT_EQ(0, candidate.Init(server.listen_address(), &options));
        EXPECT_EQ(baidu._server_id, candidate._server_id);
    }
}

TEST_F(FlatBuffersRdmaTest, RdmaClientFallsBackToTcpServer) {
    ASSERT_NO_FATAL_FAILURE(StartServer(brpc::SOCKET_MODE_TCP));
    ASSERT_NO_FATAL_FAILURE(StartChannel(brpc::SOCKET_MODE_RDMA));
    ASSERT_NO_FATAL_FAILURE(RoundTrips(false));
}

TEST_F(FlatBuffersRdmaTest, TcpClientCallsRdmaServer) {
    ASSERT_NO_FATAL_FAILURE(StartServer(brpc::SOCKET_MODE_RDMA));
    ASSERT_NO_FATAL_FAILURE(StartChannel(brpc::SOCKET_MODE_TCP));
    ASSERT_NO_FATAL_FAILURE(RoundTrips(false));
}

TEST_F(FlatBuffersRdmaTest, HardwareRdmaRoundTrips) {
    ASSERT_TRUE(brpc::rdma::IsRdmaAvailable());
    ASSERT_NO_FATAL_FAILURE(StartServer(brpc::SOCKET_MODE_RDMA));
    ASSERT_NO_FATAL_FAILURE(StartChannel(brpc::SOCKET_MODE_RDMA));
    ASSERT_NO_FATAL_FAILURE(RoundTrips(true));
}

TEST_F(FlatBuffersRdmaTest, ReadSelectsOnlyTheCompleteAttachmentInEachDirection) {
    GFLAGS_NAMESPACE::FlagSaver flags;
    constexpr uint32_t threshold = 128 * 1024;
    brpc::rdma::FLAGS_rdma_read_min_size = threshold;
    brpc::rdma::FLAGS_rdma_read_min_avg_segment = threshold;
    service.defer_reply = true;
    server.set_version("PRPC reply");
    ASSERT_NO_FATAL_FAILURE(StartServer(brpc::SOCKET_MODE_RDMA));
    ASSERT_NO_FATAL_FAILURE(StartChannel(brpc::SOCKET_MODE_RDMA));
    brpc::ChannelOptions options;
    options.socket_mode = brpc::SOCKET_MODE_RDMA;
    options.connection_type = "single";
    options.max_retry = 0;
    brpc::Channel baidu;
    ASSERT_EQ(0, baidu.Init(server.listen_address(), &options));
    ASSERT_EQ(channel._server_id, baidu._server_id);

    auto method = service.GetDescriptor()->FindMethodByIndex(41);
    Message request = MakePayload(2 * threshold, 123, 4);
    // A large inline body always uses SEND. The extra reply byte can cross
    // either the minimum READ size or the configured 1 MiB receive limit.
    for (uint32_t size : {0u, threshold - 1, threshold, 1u << 20}) {
        SCOPED_TRACE(size);
        brpc::Controller cntl;
        std::string attachment(size, 'a');
        if (size != 0) {
            butil::SingleIOBuf storage;
            void* data = storage.allocate(size);
            ASSERT_NE(nullptr, data);
            memcpy(data, attachment.data(), size);
            storage.append_to(&cntl.request_attachment());
        }
        service.reply_ready.reset();
        service.resume_reply.reset();
        Message response;
        Completion done;
        size_t before = brpc::rdma_test::RequestedReadBytes().load();
        channel.FBCallMethod(method, &cntl, &request, &response, &done);
        {
            BUTIL_SCOPE_EXIT {
                service.resume_reply.signal();
                brpc::Join(cntl.call_id());
            };
            ASSERT_EQ(0, service.reply_ready.timed_wait(butil::seconds_from_now(5)));
            // Change the shared socket's preferred protocol before the FRPC reply.
            brpc::Controller pb;
            brpc::VersionRequest req;
            brpc::VersionResponse res;
            brpc::version_Stub(&baidu).default_method(&pb, &req, &res, nullptr);
            ASSERT_FALSE(pb.Failed()) << pb.ErrorText();
            EXPECT_TRUE(pb.response_attachment().equals("PRPC reply"));
        }
        ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
        EXPECT_EQ(1, done.calls());
        ExpectReply(response, request, method);
        EXPECT_TRUE(cntl.response_attachment().equals(attachment + '!'));
        brpc::SocketUniquePtr socket;
        ASSERT_EQ(0, brpc::Socket::Address(channel._server_id, &socket));
        ASSERT_TRUE(IsRdmaOn(socket.get()));
        auto transport = static_cast<brpc::RdmaTransport*>(socket->_transport.get());
        auto rq = dynamic_cast<brpc::rdma::RqConnection*>(transport->GetRdmaEp()->_connection.get());
        auto session = rq ? rq->_read_session.get() : nullptr;
        ASSERT_EQ(rq && brpc::rdma::RqConnection::CanNegotiateRead(), session != nullptr);
        size_t at_service = service.read_bytes_at_request.load();
        bool request_read = session && size >= threshold && size <= session->_remote_read_max_size;
        bool response_read = session && size + 1 >= threshold && size + 1 <= session->_local_read_max_size;
        EXPECT_EQ(request_read ? size : 0u, at_service - before);
        EXPECT_EQ(response_read ? size + 1 : 0u, brpc::rdma_test::RequestedReadBytes().load() - at_service);
    }
}

}  // namespace

int main(int argc, char* argv[]) {
    brpc::rdma_test::InitRdmaTest(argc, argv);
    // RDMA must initialize before any test allocates IOBuf storage.
    brpc::GlobalInitializeOrDie();
    brpc::rdma::GlobalRdmaInitializeOrDie();
    InstallAllocationHooks();
    brpc::rdma_test::ObserveReadWorkRequests(brpc::rdma::GetRdmaContext());
    return RUN_ALL_TESTS();
}
#endif  // BRPC_WITH_RDMA
#endif  // BRPC_WITH_FLATBUFFERS
