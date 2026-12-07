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

#include <gtest/gtest.h>
#include <cstring>
#include <vector>
#include <gflags/gflags.h>
#include "rdma_read_test_helper.h"
#include "brpc/rdma/memory_allocator.h"

TEST(ReadSourceAppenderTest, falls_back_to_ordinary_blocks_when_the_pool_is_unavailable) {
    using namespace brpc::rdma;
#if !BRPC_WITH_RDMA
    EXPECT_EQ(ENOTSUP, WarmUpDefaultReadSourcePool());
#endif
    struct Unavailable : RegisteredBlockProvider {
        int Allocate(size_t, MemoryBlock*) override { return EAGAIN; }
        void Deallocate(void*, size_t) override { ADD_FAILURE(); }
    };
    auto out = MakeReadSourceAppender(3, std::make_shared<Unavailable>());
    butil::IOBuf attachment;
    ASSERT_EQ(0, attachment.append("prefix"));
    ASSERT_EQ(0, out.append("abc", 3));
    ASSERT_EQ(0, out.append_decimal(123));
    attachment.append(out.buf().movable());
    EXPECT_TRUE(attachment.equals("prefixabc123"));
}

#if BRPC_WITH_RDMA
#include <chrono>
#include <map>
#include <future>
#include <mutex>
#include <thread>

#include "brpc/acceptor.h"
#include "brpc/channel.h"
#include "brpc/compress.h"
#include "brpc/protocol.h"
#include "brpc/rdma/rdma_endpoint.h"
#include "brpc/rdma/rdma_handshake.h"
#include "brpc/rdma/rdma_helper.h"
#include "brpc/rdma/rdma_read_allocator.h"
#include "brpc/rdma/rdma_read_session.h"
#include "brpc/rdma/rq_connection.h"
#include "brpc/rdma/srq_worker.h"
#include "brpc/rdma_transport.h"
#include "brpc/server.h"
#include "bthread/countdown_event.h"
#include "bthread/unstable.h"
#include "butil/memory/scope_guard.h"
#include "butil/time.h"
#include "echo.pb.h"

DECLARE_int32(task_group_ntags);
namespace brpc {
DECLARE_bool(usercode_in_pthread);
DECLARE_bool(usercode_in_coroutine);
namespace rdma {
DECLARE_bool(rdma_connect_srq);
DECLARE_bool(rdma_accept_srq);
DECLARE_uint32(rdma_read_min_avg_segment);
DECLARE_uint32(rdma_read_source_pool_arena_mb);
DECLARE_uint32(rdma_read_source_pool_initial_arenas);
DECLARE_uint32(rdma_read_source_pool_max_arenas);
namespace {

DEFINE_bool(rdma_test_enable, false, "Run one-sided tests on a real RDMA device");

constexpr size_t PAYLOAD = 128 * 1024;
constexpr size_t POOL_LIMIT = 1UL << 20;

bool UsesSharedReceiveQueue() {
    return FLAGS_rdma_connect_srq && FLAGS_rdma_accept_srq && IsSrqAvailable();
}

int RegisteredPayload(const std::string& bytes, bthread_tag_t expected_release_tag,
                      butil::IOBuf* buf, std::weak_ptr<void>* lifetime) {
    std::unique_ptr<void, decltype(&free)> data(malloc(bytes.size() + 1), free);
    if (data == nullptr) {
        return ENOMEM;
    }
    int error;
    auto keys = RegisterMemoryForRdma(data.get(), bytes.size() + 1, &error);
    if (error != 0) {
        return error;
    }
    auto owner = std::shared_ptr<void>(data.release(), [expected_release_tag](void* p) {
        if (expected_release_tag != BTHREAD_TAG_INVALID) {
            EXPECT_EQ(expected_release_tag, bthread_self_tag());
        }
        ReleaseRegisteredMemory(p, free);
    });
    *lifetime = owner;
    auto p = static_cast<char*>(owner.get());
    size_t half = bytes.size() / 2;
    memcpy(p, bytes.data(), half);
    memcpy(p + half + 1, bytes.data() + half, bytes.size() - half);
    if (buf->append_user_data_with_rdma_keys(p, half, [owner](void*) {}, keys) != 0 ||
        buf->append_user_data_with_rdma_keys(p + half + 1, bytes.size() - half,
                                             [owner](void*) {}, keys) != 0) {
        return ENOMEM;
    }
    return 0;
}

// The custom backend owns the raw regions. Verify that RPC attachments
// retain slices of those regions through the real READ and protocol paths.
class TestReadMemory {
public:
    static std::shared_ptr<TestReadMemory> Get() {
        static auto memory = std::make_shared<TestReadMemory>();
        return memory;
    }

    void* Allocate(size_t bytes) {
        void* base = malloc(bytes);
        if (base != nullptr) {
            std::lock_guard<std::mutex> lock(_mutex);
            _regions.emplace(reinterpret_cast<uintptr_t>(base), bytes);
        }
        return base;
    }

    void Free(void* base) {
        std::lock_guard<std::mutex> lock(_mutex);
        ASSERT_EQ(1u, _regions.erase(reinterpret_cast<uintptr_t>(base)));
        free(base);
    }

    bool ContainsAlignedBlocks(const butil::IOBuf& attachment) {
        size_t page_size = ReadTargetPoolOptions{}.page_size;
        std::lock_guard<std::mutex> lock(_mutex);
        for (size_t i = 0; i < attachment.backing_block_num(); ++i) {
            auto part = attachment.backing_block(i);
            auto start = reinterpret_cast<uintptr_t>(part.data());
            auto it = _regions.upper_bound(start);
            if (start % page_size != 0 || it == _regions.begin()) {
                return false;
            }
            --it;
            auto offset = start - it->first;
            if (offset > it->second || part.size() > it->second - offset) {
                return false;
            }
        }
        return !attachment.empty();
    }

private:
    std::mutex _mutex;
    std::map<uintptr_t, size_t> _regions;
};

// Send an ordinary RPC, optionally large enough to consume a data window.
void WarmUp(Channel* channel, size_t send_bytes) {
    Controller cntl;
    if (send_bytes != 0) {
        cntl.set_timeout_ms(2000);
        cntl.request_attachment().append(std::string(send_bytes, 's'));
    }
    test::EchoRequest req;
    test::EchoResponse res;
    req.set_message("warmup");
    test::EchoService_Stub(channel).Echo(&cntl, &req, &res, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    EXPECT_EQ("warmup", res.message());
}

ReadTargetPoolOptions TestReadPoolOptions(size_t arena_count) {
    ReadTargetPoolOptions options;
    options.arena_count = arena_count;
    options.arena_size = POOL_LIMIT;
    auto memory = TestReadMemory::Get();
    options.memory_backend = {
        [memory](size_t n) { return memory->Allocate(n); },
        [memory](void* p) { memory->Free(p); }
    };
    return options;
}

void HoldPoolPages(Socket* socket, size_t bytes, ReadTarget* held) {
    auto ep = static_cast<RdmaTransport*>(socket->_transport.get())->GetRdmaEp();
    auto rq = dynamic_cast<RqConnection*>(ep->_connection.get());
    ASSERT_NE(nullptr, rq);
    ASSERT_NE(nullptr, rq->_read_session);
    std::shared_ptr<BuddyReadTargetAllocator> allocator;
    ASSERT_EQ(0, BuddyReadTargetAllocator::Create(TestReadPoolOptions(1), &allocator));
    ASSERT_EQ(0, allocator->Allocate(bytes, 0).Take(held));
    std::lock_guard<bthread::Mutex> lock(rq->_read_session->_mutex);
    rq->_read_session->_target_allocator = std::move(allocator);
}

bool WaitingForAdmission(Socket* socket) {
    auto ep = static_cast<RdmaTransport*>(socket->_transport.get())->GetRdmaEp();
    auto rq = static_cast<RqConnection*>(ep->_connection.get());
    auto pool = static_cast<BuddyReadTargetAllocator*>(rq->_read_session->_target_allocator.get());
    std::lock_guard<butil::Mutex> lock(pool->_mutex);
    return !pool->_queue.empty();
}

class CheckService : public test::EchoService {
public:
    std::string expected;
    butil::IOBuf reply;
    bool check_pthread_stack{false};
    bool check_read_target{false};
    std::atomic<int> calls{0};
    bthread_tag_t expected_tag{BTHREAD_TAG_INVALID};

    void Echo(google::protobuf::RpcController* controller, const test::EchoRequest* request,
              test::EchoResponse* response, google::protobuf::Closure* done) override {
        ClosureGuard guard(done);
        auto cntl = static_cast<Controller*>(controller);
        if (request->message() == "warmup") {
            response->set_message("warmup");
            return;
        }
        ++calls;
        if (check_pthread_stack && bthread_self() != INVALID_BTHREAD) {
            bthread_attr_t attr{};
            EXPECT_EQ(0, bthread_getattr(bthread_self(), &attr));
            EXPECT_EQ(BTHREAD_STACKTYPE_PTHREAD, attr.stack_type);
        }
        if (expected_tag != BTHREAD_TAG_INVALID) {
            EXPECT_EQ(expected_tag, bthread_self_tag());
        }
        if (!cntl->request_attachment().equals(expected)) {
            cntl->SetFailed(EINVAL, "Invalid reconstructed request");
        }
        if (check_read_target) {
            EXPECT_TRUE(TestReadMemory::Get()->ContainsAlignedBlocks(cntl->request_attachment()));
        }
        response->set_message(request->message());
        cntl->set_response_compress_type(cntl->request_compress_type());
        cntl->response_attachment().swap(reply.empty() ? cntl->request_attachment() : reply);
    }
};

bool WaitForIdleCq(Socket* socket) {
    auto ep = static_cast<RdmaTransport*>(socket->_transport.get())->GetRdmaEp();
    auto rq = dynamic_cast<RqConnection*>(ep->_connection.get());
    SocketUniquePtr cq;
    if (rq == nullptr || Socket::Address(rq->_cq_sid, &cq) != 0) {
        return false;
    }
    auto until = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    while (cq->_nevent.load(butil::memory_order_acquire) != 0) {
        if (std::chrono::steady_clock::now() >= until) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

class RdmaOneSidedTest : public ::testing::Test {
protected:
    void SetUp() override {
        if (!FLAGS_rdma_test_enable) {
            GTEST_SKIP() << "RDMA hardware tests are disabled";
        }
    }

    static void TearDownTestSuite() {
        if (FLAGS_rdma_test_enable) {
            StopAllSrqWorkers();
        }
    }

    void Start(SocketMode mode, int retries = 0, bthread_tag_t tag = BTHREAD_TAG_DEFAULT) {
        ServerOptions server_opts;
        server_opts.socket_mode = mode;
        server_opts.bthread_tag = tag;
        ASSERT_EQ(0, server.AddService(&service, SERVER_DOESNT_OWN_SERVICE));
        ASSERT_EQ(0, server.Start(0, &server_opts));
        ChannelOptions opt;
        opt.socket_mode = SOCKET_MODE_RDMA;
        opt.connection_type = CONNECTION_TYPE_SINGLE;
        opt.timeout_ms = 10000;
        opt.max_retry = retries;
        ASSERT_EQ(0, channel.Init("127.0.0.1", server.listen_address().port, &opt));
    }

    void GetServerSocket(SocketUniquePtr* socket) {
        std::vector<SocketId> ids;
        server._am->ListConnections(&ids);
        ASSERT_EQ(1u, ids.size());
        ASSERT_EQ(0, Socket::Address(ids.front(), socket));
    }

    void Call(Controller* cntl, const std::string& message = "one-sided") {
        test::EchoRequest req;
        req.set_message(message);
        test::EchoResponse res;
        test::EchoService_Stub(&channel).Echo(cntl, &req, &res, nullptr);
        if (!cntl->Failed()) {
            EXPECT_EQ(message, res.message());
        }
    }

    void PrepareAttachments(Controller* cntl) {
        service.reply.clear();
        service.expected.assign(PAYLOAD, 'a');
        ASSERT_EQ(0, RegisteredPayload(service.expected, BTHREAD_TAG_INVALID,
                                       &cntl->request_attachment(), &request_lifetime));
        ASSERT_EQ(0, RegisteredPayload(reply_bytes, service.expected_tag,
                                       &service.reply, &reply_lifetime));
    }

    void CheckIdleRelease(bool service_ran) {
        auto deadline = butil::monotonic_time_ms() + 2000;
        while (!request_lifetime.expired() || (service_ran && !reply_lifetime.expired())) {
            ASSERT_LT(butil::monotonic_time_ms(), deadline);
            bthread_usleep(1000);
        }
        EXPECT_EQ(service_ran, reply_lifetime.expired());
    }

    void CheckRoundTrip(SocketMode mode) {
        bool read = mode == SOCKET_MODE_RDMA && !UsesSharedReceiveQueue() &&
                    RqConnection::CanNegotiateRead();
        service.check_read_target = read;
        ASSERT_NO_FATAL_FAILURE(Start(mode));
        size_t before = rdma_test::RequestedReadBytes().load();
        {
            Controller cntl;
            ASSERT_NO_FATAL_FAILURE(PrepareAttachments(&cntl));
            Call(&cntl, read ? std::string(32UL * 1024 * 1024, 'p') : "fallback");
            ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
            EXPECT_TRUE(cntl.response_attachment().equals(reply_bytes));
            if (read) {
                EXPECT_TRUE(TestReadMemory::Get()->ContainsAlignedBlocks(cntl.response_attachment()));
            } else if (mode == SOCKET_MODE_RDMA && UsesSharedReceiveQueue()) {
                SocketUniquePtr socket;
                ASSERT_NO_FATAL_FAILURE(GetServerSocket(&socket));
                auto ep = static_cast<RdmaTransport*>(socket->_transport.get())->GetRdmaEp();
                EXPECT_EQ(RdmaEndpoint::ESTABLISHED, ep->_state.load(butil::memory_order_acquire));
                EXPECT_EQ(RdmaQueueMode::SHARED_RQ, ep->_queue_mode);
            }
        }
        EXPECT_EQ(read ? 2 * PAYLOAD : 0u, rdma_test::RequestedReadBytes().load() - before);
        if (read) {
            CheckIdleRelease(true);
        }
    }

    GFLAGS_NAMESPACE::FlagSaver flags;
    CheckService service;
    Server server;
    Channel channel;
    const std::string reply_bytes = std::string(PAYLOAD, 'b');
    std::weak_ptr<void> request_lifetime, reply_lifetime;
};

TEST_F(RdmaOneSidedTest, registered_bidirectional_idle_completion) {
    FLAGS_usercode_in_coroutine = false;
    FLAGS_usercode_in_pthread = true;
    service.check_pthread_stack = true;
    CheckRoundTrip(SOCKET_MODE_RDMA);
}

TEST_F(RdmaOneSidedTest, registered_attachment_falls_back_with_tcp_server) {
    CheckRoundTrip(SOCKET_MODE_TCP);
}

TEST_F(RdmaOneSidedTest, custom_allocator_rejection_completes_only_the_affected_rpc) {
    if (UsesSharedReceiveQueue() || !RqConnection::CanNegotiateRead()) {
        GTEST_SKIP() << "Requires a private RQ with one-sided READ";
    }
    ASSERT_NO_FATAL_FAILURE(Start(SOCKET_MODE_RDMA, 1));
    ASSERT_NO_FATAL_FAILURE(WarmUp(&channel, 0));
    SocketUniquePtr server_socket, client_socket;
    ASSERT_NO_FATAL_FAILURE(GetServerSocket(&server_socket));
    ASSERT_EQ(0, Socket::Address(channel._server_id, &client_socket));
    for (bool reject_request : {true, false}) {
        SCOPED_TRACE(reject_request);
        auto socket = reject_request ? server_socket.get() : client_socket.get();
        auto ep = static_cast<RdmaTransport*>(socket->_transport.get())->GetRdmaEp();
        auto rq = dynamic_cast<RqConnection*>(ep->_connection.get());
        ASSERT_TRUE(rq && rq->_read_session);
        auto session = rq->_read_session.get();
        auto reject = std::make_shared<rdma_test::RejectingBlockProvider>();
        auto allocator = MakeSyncReadTargetAllocator(reject);
        {
            std::lock_guard<bthread::Mutex> lock(session->_mutex);
            session->_target_allocator.swap(allocator);
        }
        BRPC_SCOPE_EXIT {
            std::lock_guard<bthread::Mutex> lock(session->_mutex);
            session->_target_allocator.swap(allocator);
        };
        size_t before = rdma_test::RequestedReadBytes().load();
        {
            Controller cntl;
            ASSERT_NO_FATAL_FAILURE(PrepareAttachments(&cntl));
            Call(&cntl);
            EXPECT_EQ(reject_request ? ERDMAREADALLOC : ERESPONSE, cntl.ErrorCode()) << cntl.ErrorText();
            EXPECT_EQ(reject_request ? 1 : 0, cntl.retried_count());
            EXPECT_TRUE(cntl.response_attachment().empty());
        }
        EXPECT_EQ(reject_request ? 0u : PAYLOAD, rdma_test::RequestedReadBytes().load() - before);
        EXPECT_EQ(reject_request ? 2 : 1, reject->attempts.load());
        EXPECT_EQ(reject_request ? 0 : 1, service.calls.load());
        ASSERT_NO_FATAL_FAILURE(CheckIdleRelease(!reject_request));
        ASSERT_NO_FATAL_FAILURE(WarmUp(&channel, 0));
        SocketUniquePtr current;
        ASSERT_NO_FATAL_FAILURE(GetServerSocket(&current));
        EXPECT_EQ(server_socket->id(), current->id());
    }
}

TEST_F(RdmaOneSidedTest, same_connection_send_completes_while_read_waits_for_pool_pages) {
    if (UsesSharedReceiveQueue() || !RqConnection::CanNegotiateRead()) {
        GTEST_SKIP() << "Requires a private RQ with one-sided READ";
    }
    FLAGS_usercode_in_coroutine = false;
    FLAGS_usercode_in_pthread = false;
    service.expected_tag = !FLAGS_rdma_use_polling && FLAGS_task_group_ntags >= 2
                               ? 1 : BTHREAD_TAG_DEFAULT;
    ASSERT_NO_FATAL_FAILURE(Start(SOCKET_MODE_RDMA, 0, service.expected_tag));
    ASSERT_NO_FATAL_FAILURE(WarmUp(&channel, 0));
    SocketUniquePtr socket;
    ASSERT_NO_FATAL_FAILURE(GetServerSocket(&socket));
    ReadTarget held;
    ASSERT_NO_FATAL_FAILURE(HoldPoolPages(socket.get(), POOL_LIMIT, &held));
    size_t before = rdma_test::RequestedReadBytes().load();
    {
        Controller cntl;
        ASSERT_NO_FATAL_FAILURE(PrepareAttachments(&cntl));
        auto rpc = std::async(std::launch::async, [&] { Call(&cntl); });
        BRPC_SCOPE_EXIT { held.clear(); };
        auto until = butil::monotonic_time_ms() + 4000;
        while (!WaitingForAdmission(socket.get())) {
            ASSERT_LT(butil::monotonic_time_ms(), until);
            bthread_usleep(1000);
        }
        // A SEND larger than the receive window needs credits from the same QP.
        ASSERT_NO_FATAL_FAILURE(WarmUp(&channel, 4 * POOL_LIMIT));
        SocketUniquePtr current;
        ASSERT_NO_FATAL_FAILURE(GetServerSocket(&current));
        ASSERT_EQ(socket->id(), current->id());
        EXPECT_EQ(0, service.calls.load());
        EXPECT_EQ(std::future_status::timeout, rpc.wait_for(std::chrono::seconds(0)));
        if (!FLAGS_rdma_use_polling) {
            ASSERT_TRUE(WaitForIdleCq(socket.get()));
        }
        held.clear();
        rpc.get();
        ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
        EXPECT_TRUE(cntl.response_attachment().equals(reply_bytes));
    }
    EXPECT_EQ(2 * PAYLOAD, rdma_test::RequestedReadBytes().load() - before);
    CheckIdleRelease(true);
}

TEST_F(RdmaOneSidedTest, shared_pool_echo_reads_only_complete_attachments_within_limit) {
    if (UsesSharedReceiveQueue() || !RqConnection::CanNegotiateRead()) {
        GTEST_SKIP() << "Requires a private RQ with one-sided READ";
    }
    FLAGS_rdma_read_min_size = 32 * 1024;
    ASSERT_NO_FATAL_FAILURE(Start(SOCKET_MODE_RDMA));
    std::string noise(64 * 1024, ' ');
    uint32_t seed = 123;
    for (char& byte : noise) {
        seed = 1664525 * seed + 1013904223;
        byte += (seed >> 24) % 95;
    }
    test::EchoRequest req;
    req.set_message(noise);
    butil::IOBuf encoded;
    ASSERT_TRUE(SerializeAsCompressedData(req, &encoded, COMPRESS_TYPE_GZIP));
    ASSERT_GE(encoded.size(), FLAGS_rdma_read_min_size);

    auto echo = [&](const butil::IOBuf& attachment, size_t expected_read_bytes) {
        Controller cntl;
        cntl.set_request_compress_type(COMPRESS_TYPE_GZIP);
        cntl.request_attachment() = attachment;
        service.expected = attachment.to_string();
        size_t before = rdma_test::RequestedReadBytes().load();
        Call(&cntl, noise);
        ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
        EXPECT_EQ(COMPRESS_TYPE_GZIP, cntl.response_compress_type());
        EXPECT_TRUE(cntl.response_attachment().equals(attachment));
        EXPECT_EQ(expected_read_bytes, rdma_test::RequestedReadBytes().load() - before);
    };
    auto payload = MakeReadSourceAppender(POOL_LIMIT + 1);
    ASSERT_EQ(0, payload.append(std::string(POOL_LIMIT + 1, 'a')));
    butil::IOBuf at_limit;
    ASSERT_NO_FATAL_FAILURE(echo(at_limit, 0));
    ASSERT_EQ(POOL_LIMIT, payload.buf().append_to(&at_limit, POOL_LIMIT));
    ASSERT_NO_FATAL_FAILURE(echo(at_limit, 2 * POOL_LIMIT));
    ASSERT_NO_FATAL_FAILURE(echo(payload.buf(), 0));
}

TEST_F(RdmaOneSidedTest, default_read_source_pool_grows_to_configured_arena_limit) {
    // The default source pool is initialized once per process.
#ifdef GTEST_FLAG_SET
    GTEST_FLAG_SET(death_test_style, "threadsafe");
#else
    ::testing::GTEST_FLAG(death_test_style) = "threadsafe";
#endif
    auto check = [] {
        FLAGS_rdma_read_source_pool_arena_mb = 1;
        FLAGS_rdma_read_source_pool_initial_arenas = 1;
        FLAGS_rdma_read_source_pool_max_arenas = 2;
        ASSERT_EQ(0, WarmUpDefaultReadSourcePool());
        auto pool = GetDefaultReadSourceBlockProvider();
        ASSERT_TRUE(pool);

        MemoryBlock first, grown, extra;
        ASSERT_EQ(0, pool->Allocate(POOL_LIMIT, &first));
        BRPC_SCOPE_EXIT { pool->Deallocate(first.data, first.size); };
        int64_t deadline = butil::monotonic_time_ms() + 3000;
        int rc;
        while ((rc = pool->Allocate(POOL_LIMIT, &grown)) == EAGAIN) {
            ASSERT_LT(butil::monotonic_time_ms(), deadline);
            bthread_usleep(1000);
        }
        ASSERT_EQ(0, rc);
        BRPC_SCOPE_EXIT { pool->Deallocate(grown.data, grown.size); };
        EXPECT_EQ(EAGAIN, pool->Allocate(POOL_LIMIT, &extra));
    };
    ASSERT_EXIT({ check(); _exit(HasFailure() ? 1 : 0); }, ::testing::ExitedWithCode(0), "");
}

TEST_F(RdmaOneSidedTest, shared_receive_queue_sends_registered_attachments) {
    if (FLAGS_rdma_use_polling) {
        GTEST_SKIP() << "Requires an RDMA device in event mode";
    }
    FLAGS_rdma_connect_srq = true;
    FLAGS_rdma_accept_srq = true;
    if (!IsSrqAvailable()) {
        GTEST_SKIP() << "Requires SRQ support";
    }
    CheckRoundTrip(SOCKET_MODE_RDMA);
}

class BackupService : public test::EchoService {
public:
    void Echo(google::protobuf::RpcController* controller, const test::EchoRequest* req,
              test::EchoResponse* response, google::protobuf::Closure* done) override {
        ClosureGuard guard(done);
        if (req->message() == "warmup") {
            response->set_message("warmup");
            return;
        }
        auto cntl = static_cast<Controller*>(controller);
        EXPECT_TRUE(cntl->request_attachment().equals(request_bytes));
        EXPECT_TRUE(TestReadMemory::Get()->ContainsAlignedBlocks(cntl->request_attachment()));
        int attempt = calls.fetch_add(1);
        if (attempt == 0) {
            response->set_message("first");
            cntl->response_attachment().swap(first);
        } else if (attempt == 1) {
            response->set_message("backup");
            cntl->response_attachment().swap(backup);
        } else {
            cntl->SetFailed(EINVAL, "Unexpected backup attempt");
        }
    }

    std::atomic<int> calls{0};
    std::string request_bytes;
    butil::IOBuf first;
    butil::IOBuf backup;
};

TEST_F(RdmaOneSidedTest, late_read_response_preserves_winning_backup_result) {
    if (UsesSharedReceiveQueue() || !RqConnection::CanNegotiateRead()) {
        GTEST_SKIP() << "Requires one-sided RDMA hardware";
    }
    BackupService backup_service;
    backup_service.request_bytes.assign(PAYLOAD, 'q');
    std::string backup_bytes(PAYLOAD, 'b');
    std::weak_ptr<void> first_lifetime, backup_lifetime;
    ASSERT_EQ(0, RegisteredPayload(std::string(POOL_LIMIT, 'f'), BTHREAD_TAG_INVALID,
                                   &backup_service.first, &first_lifetime));
    ASSERT_EQ(0, RegisteredPayload(backup_bytes, BTHREAD_TAG_INVALID,
                                   &backup_service.backup, &backup_lifetime));

    Server first, second;
    ServerOptions server_opts;
    server_opts.socket_mode = SOCKET_MODE_RDMA;
    ASSERT_EQ(0, first.AddService(&backup_service, SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, second.AddService(&backup_service, SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, first.Start(0, &server_opts));
    BRPC_SCOPE_EXIT { first.Stop(0); first.Join(); };
    ASSERT_EQ(0, second.Start(0, &server_opts));
    BRPC_SCOPE_EXIT { second.Stop(0); second.Join(); };

    Channel backup_channel;
    ChannelOptions options;
    options.socket_mode = SOCKET_MODE_RDMA;
    options.backup_request_ms = 100;
    options.timeout_ms = 5000;
    options.max_retry = 1;
    std::string servers = "list://127.0.0.1:" + std::to_string(first.listen_address().port) +
                          ",127.0.0.1:" + std::to_string(second.listen_address().port);
    ASSERT_EQ(0, backup_channel.Init(servers.c_str(), "rr", &options));

    size_t read_before = rdma_test::RequestedReadBytes().load();
    test::EchoRequest req;
    req.set_message("backup test");
    test::EchoResponse response;
    Controller cntl;
    std::weak_ptr<void> request_lifetime;
    ASSERT_EQ(0, RegisteredPayload(backup_service.request_bytes, BTHREAD_TAG_INVALID,
                                   &cntl.request_attachment(), &request_lifetime));
    // Give the two client RQs independent pools. Each has room for the backup
    // response, while the larger first response waits for pages on its own RQ.
    Channel clients[2];
    int ports[] = {first.listen_address().port, second.listen_address().port};
    SocketUniquePtr sockets[2];
    ReadTarget held[2];
    for (size_t i = 0; i < 2; ++i) {
        ASSERT_EQ(0, clients[i].Init("127.0.0.1", ports[i], &options));
        ASSERT_NO_FATAL_FAILURE(WarmUp(&clients[i], 0));
        ASSERT_EQ(0, Socket::Address(clients[i]._server_id, &sockets[i]));
        ASSERT_NO_FATAL_FAILURE(HoldPoolPages(sockets[i].get(), POOL_LIMIT - PAYLOAD, &held[i]));
    }
    test::EchoService_Stub(&backup_channel).Echo(&cntl, &req, &response, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_TRUE(cntl.has_backup_request());
    EXPECT_EQ(2, backup_service.calls.load());
    EXPECT_EQ("backup", response.message());
    EXPECT_TRUE(cntl.response_attachment().equals(backup_bytes));
    EXPECT_FALSE(first_lifetime.expired());
    // Both requests have completed their READ. The first response is still gated.
    EXPECT_EQ(3 * PAYLOAD, rdma_test::RequestedReadBytes().load() - read_before);

    auto deadline = butil::monotonic_time_ms() + 2000;
    while (!WaitingForAdmission(sockets[0].get()) && !WaitingForAdmission(sockets[1].get())) {
        ASSERT_LT(butil::monotonic_time_ms(), deadline);
        bthread_usleep(1000);
    }
    for (auto& target : held) {
        target.clear();
    }
    auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while ((!first_lifetime.expired() || !backup_lifetime.expired()) &&
           std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_TRUE(first_lifetime.expired());
    EXPECT_TRUE(backup_lifetime.expired());
    EXPECT_EQ(3 * PAYLOAD + POOL_LIMIT, rdma_test::RequestedReadBytes().load() - read_before);
    EXPECT_TRUE(TestReadMemory::Get()->ContainsAlignedBlocks(cntl.response_attachment()));
    EXPECT_EQ("backup", response.message());
    EXPECT_TRUE(cntl.response_attachment().equals(backup_bytes));
}

}  // namespace
}  // namespace rdma
}  // namespace brpc
#endif

int main(int argc, char** argv) {
    brpc::rdma_test::InitRdmaTest(argc, argv);
#if BRPC_WITH_RDMA
    // Exercise cross-tag CQ wakes unless the caller chose another group count.
    GFLAGS_NAMESPACE::SetCommandLineOptionWithMode(
        "task_group_ntags", "2", GFLAGS_NAMESPACE::SET_FLAG_IF_DEFAULT);
    // Hardware tests use 64 KiB segments. Mock sessions also publish one-byte segments.
    brpc::rdma::FLAGS_rdma_read_min_size = 64 * 1024;
    brpc::rdma::FLAGS_rdma_read_min_avg_segment = 1;
#ifdef GTEST_FLAG_GET
    bool list_tests = GTEST_FLAG_GET(list_tests);
#else
    bool list_tests = ::testing::GTEST_FLAG(list_tests);
#endif
    bool require_hardware = brpc::rdma::FLAGS_rdma_test_enable && !list_tests;
    if (require_hardware) {
        brpc::rdma::GlobalRdmaInitializeOrDie();
        // Each contiguous target fits one arena. Both endpoints can hold a
        // maximum-size attachment in the shared pool during a zero-copy echo.
        auto pool = brpc::rdma::NewContiguousReadTargetAllocator(brpc::rdma::TestReadPoolOptions(4));
        CHECK_EQ(0, brpc::rdma::SetReadTargetAllocator(std::move(pool)));
        brpc::rdma_test::ObserveReadWorkRequests(brpc::rdma::GetRdmaContext());
    }
#endif
    int rc = RUN_ALL_TESTS();
#if BRPC_WITH_RDMA
    if (rc == 0 && require_hardware) {
        auto tests = testing::UnitTest::GetInstance();
        for (int i = 0; i < tests->total_test_suite_count(); ++i) {
            auto suite = tests->GetTestSuite(i);
            if (strcmp(suite->name(), "RdmaOneSidedTest") == 0 &&
                suite->successful_test_count() > 0) {
                return 0;
            }
        }
        LOG(ERROR) << "--rdma_test_enable was set but no RDMA hardware test ran";
        return 1;
    }
#endif
    return rc;
}
