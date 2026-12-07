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
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <algorithm>
#include <gflags/gflags.h>
#include "butil/fd_guard.h"
#include "butil/memory/scope_guard.h"
#include "butil/sys_byteorder.h"
#include "brpc/policy/baidu_rpc_meta.pb.h"
#include "brpc/rdma/rdma_handshake.h"
#include "brpc/rdma/rdma_handshake_constants.h"
#include "brpc/rdma/rdma_handshake.pb.h"
#include "brpc/rdma/rdma_helper.h"
#include "brpc/rdma/rdma_read_frame.h"
#include "brpc/rdma/rq_connection.h"
#include "brpc/rdma/srq_worker.h"
#include "rdma_test_helper.h"

namespace brpc {
DECLARE_int32(connect_timeout_as_unreachable);
DECLARE_bool(rdma_test_enable);
namespace rdma {
namespace v3_wire {
bool ValidRdmaHello(const RdmaHello& msg);
bool IsLegacyDeclinedHello(const RdmaHello& msg);
void TranslateHello(const RdmaHello& msg, ParsedHello* out);
}

DECLARE_bool(rdma_connect_srq);
DECLARE_bool(rdma_accept_srq);
DECLARE_int32(rdma_client_handshake_version);
DECLARE_int32(rdma_srq_workers);
DECLARE_int32(rdma_srq_inline_size);
DECLARE_bool(rdma_ece);
extern ibv_qp* (*IbvCreateQp)(ibv_pd*, ibv_qp_init_attr*);
extern bool g_skip_rdma_init;
extern butil::atomic<bool> g_fail_resource_alloc_for_test;
extern butil::atomic<bool> g_fail_srq_bringup_for_test;

}  // namespace rdma
}  // namespace brpc

using namespace brpc;
using namespace brpc::rdma_test;

static rdma::RdmaHello MakeV3Refusal() {
    rdma::RdmaHello refusal;
    refusal.set_block_size(0);
    refusal.set_sq_size(0);
    refusal.set_rq_size(0);
    refusal.set_lid(0);
    refusal.set_gid(std::string(sizeof(ibv_gid), '\0'));
    refusal.set_qp_num(0);
    refusal.set_declined(true);
    return refusal;
}

// A raw peer can reject v3 exactly as an old server would, without adding a
// server-side version flag or requiring RDMA hardware.
class RdmaHandshakeRetryTest : public RdmaTest {
protected:
    RdmaHandshakeRetryTest() : _started(false) {}

    void SetUp() override {
        _listener.reset(butil::tcp_listen(butil::EndPoint(g_ep.ip, 0)));
        ASSERT_GE(_listener, 0);
        ASSERT_EQ(0, butil::get_local_side(_listener, &g_ep));
    }

    void TearDown() override {
        if (_socket && !_socket->Failed()) {
            _socket->SetFailed(ECANCELED, "Handshake test finished");
        }
        if (_started) {
            bthread_id_join(_cntl.call_id());
        }
        RdmaTest::TearDown();
    }

    void StartRpc(int connect_timeout_ms) {
        ChannelOptions options;
        options.socket_mode = SOCKET_MODE_RDMA;
        options.connection_type = CONNECTION_TYPE_SINGLE;
        options.connect_timeout_ms = connect_timeout_ms;
        options.timeout_ms = 5000;
        options.max_retry = 0;
        ASSERT_EQ(0, _channel.Init(g_ep, &options));
        _req.set_message("handshake retry");
        _started = true;
        test::EchoService::Stub(&_channel).Echo(&_cntl, &_req, &_res, DoNothing());
        ASSERT_EQ(0, Socket::Address(_cntl._single_server_id, &_socket));
    }

    int AcceptPeer() {
        return ::AcceptPeer(_listener);
    }

    void ExpectNoConnection() {
        pollfd pfd = {_listener, POLLIN, 0};
        ASSERT_EQ(0, poll(&pfd, 1, 0));
    }

    void ReplyV2(int fd, bool use_rdma) {
        rdma::v2_wire::HelloMessage hello{};
        hello.msg_len = rdma::HELLO_V2_MSG_LEN_MIN;
        hello.hello_ver = use_rdma ? rdma::HELLO_V2_VERSION : 0;
        hello.impl_ver = rdma::IMPL_V2_VERSION;
        hello.block_size = 8192;
        hello.sq_size = 16;
        hello.rq_size = 16;
        hello.gid = rdma::GetRdmaGid();
        char packet[rdma::HELLO_V2_MSG_LEN_MIN];
        memcpy(packet, "RDMA", 4);
        hello.Serialize(packet + 4);
        ASSERT_TRUE(WriteAll(fd, packet, sizeof(packet)));
    }

    void ReadAck(int fd, bool use_rdma) {
        uint32_t ack_be;
        ASSERT_TRUE(ReadAll(fd, sizeof(ack_be), &ack_be));
        ASSERT_EQ(use_rdma ? rdma::HELLO_ACK_RDMA_OK : 0,
                  butil::NetToHost32(ack_be));
    }

    // Complete the queued RPC over TCP after an unnegotiable v2/v3 hello.
    // Reading its request proves the retry retained the original WriteRequest.
    void CompleteRpc(int fd) {
        uint32_t header[3];
        ASSERT_TRUE(ReadAll(fd, sizeof(header), header));
        ASSERT_EQ(0, memcmp(header, "PRPC", 4));
        uint32_t body_size = butil::NetToHost32(header[1]);
        uint32_t meta_size = butil::NetToHost32(header[2]);
        ASSERT_LE(meta_size, body_size);
        ASSERT_GT(body_size, 0u);
        ASSERT_LT(body_size, 1024u * 1024u);
        std::string body(body_size, '\0');
        ASSERT_TRUE(ReadAll(fd, body.size(), &body[0]));
        policy::RpcMeta request_meta;
        ASSERT_TRUE(request_meta.ParseFromArray(body.data(), meta_size));
        test::EchoRequest request;
        ASSERT_TRUE(request.ParseFromArray(body.data() + meta_size,
                                           body_size - meta_size));
        ASSERT_EQ(_req.message(), request.message());

        policy::RpcMeta response_meta;
        response_meta.set_correlation_id(request_meta.correlation_id());
        response_meta.mutable_response()->set_error_code(0);
        test::EchoResponse response;
        response.set_message(request.message());
        std::string meta = response_meta.SerializeAsString();
        std::string payload = response.SerializeAsString();
        header[1] = butil::HostToNet32(meta.size() + payload.size());
        header[2] = butil::HostToNet32(meta.size());
        ASSERT_TRUE(WriteAll(fd, header, sizeof(header)));
        ASSERT_TRUE(WriteAll(fd, meta.data(), meta.size()));
        ASSERT_TRUE(WriteAll(fd, payload.data(), payload.size()));
        bthread_id_join(_cntl.call_id());
        ASSERT_FALSE(_cntl.Failed()) << _cntl.ErrorText();
        ASSERT_EQ(_req.message(), _res.message());
        ASSERT_EQ(0, _cntl.retried_count());
    }

    void CheckEstablishedPrivateRq(int version) {
        auto* client = RdmaTransportOf(_socket);
        ASSERT_RDMA_STATE(rdma::RdmaEndpoint::ESTABLISHED, client);
        auto peer = WaitForServerSocket(_socket->id());
        ASSERT_NE(nullptr, peer);
        auto* server = RdmaTransportOf(peer);
        ASSERT_RDMA_STATE(rdma::RdmaEndpoint::ESTABLISHED, server);
        for (auto* transport : {client, server}) {
            auto* ep = transport->GetRdmaEp();
            EXPECT_EQ(version, ep->_handshake_version);
            EXPECT_EQ(rdma::RdmaQueueMode::PRIVATE_RQ, ep->_queue_mode);
        }
        if (FLAGS_rdma_test_enable) {
            bthread_id_join(_cntl.call_id());
            ASSERT_FALSE(_cntl.Failed()) << _cntl.ErrorText();
            EXPECT_EQ("MyEchoService", _res.message());
        }
    }

    void ExchangeSrqHello(const rdma::RdmaHello& reply, int fd) {
        ASSERT_NO_FATAL_FAILURE(ReadHello(fd, 3, true));
        std::string packet = MakeV3Packet(reply);
        ASSERT_TRUE(WriteAll(fd, packet.data(), packet.size()));
        ASSERT_NO_FATAL_FAILURE(ReadAck(fd, false));
    }

    void CheckServerSrqFallback(bool accept_srq);

    void CheckPrivateRetryAfterV3Reply(const rdma::RdmaHello& reply) {
        if (rdma::FLAGS_rdma_use_polling) {
            GTEST_SKIP() << "The first hello must offer an SRQ";
        }
        GFLAGS_NAMESPACE::FlagSaver flags;
        rdma::FLAGS_rdma_connect_srq = true;
        ASSERT_NO_FATAL_FAILURE(StartRpc(2000));
        butil::fd_guard first(AcceptPeer());
        ASSERT_GE(first, 0);
        // Let a real server accept the retry and serve the queued RPC.
        _listener.reset(-1);
        StartServer();
        ASSERT_NO_FATAL_FAILURE(ExchangeSrqHello(reply, first));
        ASSERT_NO_FATAL_FAILURE(CheckEstablishedPrivateRq(3));
    }

    void CheckPooledTimeoutConversion(bool retry_v2) {
        GFLAGS_NAMESPACE::FlagSaver saved_flags;
        FLAGS_connect_timeout_as_unreachable = 2;
        Channel channel;
        ChannelOptions options;
        options.socket_mode = SOCKET_MODE_RDMA;
        options.connection_type = CONNECTION_TYPE_POOLED;
        options.connect_timeout_ms = 500;
        options.timeout_ms = 5000;
        options.max_retry = 0;
        ASSERT_EQ(0, channel.Init(g_ep, &options));
        SocketUniquePtr main_socket;
        for (int i = 0; i < 2; ++i) {
            Controller cntl;
            test::EchoRequest req;
            test::EchoResponse res;
            req.set_message("pooled handshake timeout");
            test::EchoService::Stub(&channel).Echo(&cntl, &req, &res, DoNothing());
            auto join_rpc = butil::MakeScopeGuard([&cntl] {
                bthread_id_join(cntl.call_id());
            });
            if (!main_socket) {
                ASSERT_EQ(0, Socket::Address(cntl._single_server_id, &main_socket));
            }
            butil::fd_guard peer(AcceptPeer());
            ASSERT_GE(peer, 0);
            ASSERT_NO_FATAL_FAILURE(ReadHello(peer, 3, ExpectSrqOnFirstHello()));
            if (retry_v2) {
                peer.reset(-1);
                peer.reset(AcceptPeer());
                ASSERT_GE(peer, 0);
                ASSERT_NO_FATAL_FAILURE(ReadHello(peer, 2, false));
            }
            // Leave the hello unanswered until the original connect deadline.
            bthread_id_join(cntl.call_id());
            EXPECT_EQ(i == 0 ? ETIMEDOUT : ENETUNREACH, cntl.ErrorCode());
            EXPECT_EQ(i != 0, main_socket->Failed());
            EXPECT_EQ(0, cntl.retried_count());
        }
    }

    bool _started;
    butil::fd_guard _listener;
    Channel _channel;
    Controller _cntl;
    test::EchoRequest _req;
    test::EchoResponse _res;
    SocketUniquePtr _socket;
};

TEST_F(RdmaHandshakeRetryTest, eof_retries_v2_rdma) {
    ASSERT_NO_FATAL_FAILURE(StartRpc(2000));
    butil::fd_guard first(AcceptPeer());
    ASSERT_GE(first, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(first, 3, ExpectSrqOnFirstHello()));
    first.reset(-1);

    butil::fd_guard second(AcceptPeer());
    ASSERT_GE(second, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(second, 2, false));
    ASSERT_NO_FATAL_FAILURE(ReplyV2(second, true));
    ASSERT_NO_FATAL_FAILURE(ReadAck(second, true));
    ASSERT_RDMA_STATE(rdma::RdmaEndpoint::ESTABLISHED, RdmaTransportOf(_socket));
    EXPECT_EQ(2, RdmaTransportOf(_socket)->_rdma_ep->_handshake_version);
    EXPECT_FALSE(RdmaTransportOf(_socket)->_rdma_ep->_outgoing_ece.has_value());
    EXPECT_FALSE(_socket->Failed());
}

TEST_F(RdmaHandshakeRetryTest, srq_client_retries_v2_with_a_dedicated_rq) {
    if (rdma::FLAGS_rdma_use_polling) {
        GTEST_SKIP() << "The first hello must offer an SRQ";
    }
    GFLAGS_NAMESPACE::FlagSaver flags;
    rdma::FLAGS_rdma_connect_srq = true;
    rdma::FLAGS_rdma_accept_srq = false;
    ASSERT_NO_FATAL_FAILURE(StartRpc(2000));
    butil::fd_guard first(AcceptPeer());
    ASSERT_GE(first, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(first, 3, ExpectSrqOnFirstHello()));

    // Let the real server receive the retry on the original port. Closing
    // the first connection after listen() makes the v3 rejection deterministic.
    _listener.reset(-1);
    StartServer();
    first.reset(-1);
    ASSERT_NO_FATAL_FAILURE(CheckEstablishedPrivateRq(2));
}

TEST_F(RdmaHandshakeRetryTest, reset_retries_v2_and_completes_rpc) {
    ASSERT_NO_FATAL_FAILURE(StartRpc(2000));
    butil::fd_guard first(AcceptPeer());
    ASSERT_GE(first, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(first, 3, ExpectSrqOnFirstHello()));
    linger reset = {1, 0};
    ASSERT_EQ(0, setsockopt(first, SOL_SOCKET, SO_LINGER, &reset, sizeof(reset)));
    first.reset(-1);

    butil::fd_guard second(AcceptPeer());
    ASSERT_GE(second, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(second, 2, false));
    ASSERT_NO_FATAL_FAILURE(ReplyV2(second, false));
    ASSERT_NO_FATAL_FAILURE(ReadAck(second, false));
    ASSERT_NO_FATAL_FAILURE(CompleteRpc(second));
    EXPECT_EQ(2, RdmaTransportOf(_socket)->_rdma_ep->_handshake_version);
    ASSERT_NO_FATAL_FAILURE(ExpectNoConnection());
}

TEST_F(RdmaHandshakeRetryTest, v2_reply_retries_on_new_connection) {
    ASSERT_NO_FATAL_FAILURE(StartRpc(2000));
    butil::fd_guard first(AcceptPeer());
    ASSERT_GE(first, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(first, 3, ExpectSrqOnFirstHello()));
    ASSERT_NO_FATAL_FAILURE(ReplyV2(first, false));

    butil::fd_guard second(AcceptPeer());
    ASSERT_GE(second, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(second, 2, false));
    ASSERT_NO_FATAL_FAILURE(ReplyV2(second, false));
    ASSERT_NO_FATAL_FAILURE(ReadAck(second, false));
    ASSERT_NO_FATAL_FAILURE(CompleteRpc(second));
}

TEST_F(RdmaHandshakeRetryTest, v3_reply_establishes_without_retry) {
    ASSERT_NO_FATAL_FAILURE(StartRpc(2000));
    butil::fd_guard peer(AcceptPeer());
    ASSERT_GE(peer, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(peer, 3, ExpectSrqOnFirstHello()));
    auto reply = MakeValidV3Hello();
    reply.set_declined(false);
    std::string packet = MakeV3Packet(reply);
    ASSERT_TRUE(WriteAll(peer, packet.data(), packet.size()));
    ASSERT_NO_FATAL_FAILURE(ReadAck(peer, true));
    ASSERT_RDMA_STATE(rdma::RdmaEndpoint::ESTABLISHED, RdmaTransportOf(_socket));
    EXPECT_EQ(3, RdmaTransportOf(_socket)->_rdma_ep->_handshake_version);
    ASSERT_NO_FATAL_FAILURE(ExpectNoConnection());
}

TEST_F(RdmaHandshakeRetryTest, deprecated_version_flag_does_not_select_v2) {
    GFLAGS_NAMESPACE::FlagSaver saved_flags;
    ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption(
        "rdma_client_handshake_version", "2").empty());
    ASSERT_EQ(2, rdma::FLAGS_rdma_client_handshake_version);
    ASSERT_NO_FATAL_FAILURE(StartRpc(2000));
    butil::fd_guard peer(AcceptPeer());
    ASSERT_GE(peer, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(peer, 3, ExpectSrqOnFirstHello()));
    std::string packet = MakeV3Packet(MakeValidV3Hello());
    ASSERT_TRUE(WriteAll(peer, packet.data(), packet.size()));
    ASSERT_NO_FATAL_FAILURE(ReadAck(peer, true));
    ASSERT_RDMA_STATE(rdma::RdmaEndpoint::ESTABLISHED, RdmaTransportOf(_socket));
    EXPECT_EQ(3, RdmaTransportOf(_socket)->_rdma_ep->_handshake_version);
    ASSERT_NO_FATAL_FAILURE(ExpectNoConnection());
}

TEST_F(RdmaHandshakeRetryTest, invalid_v3_parameters_do_not_retry) {
    GFLAGS_NAMESPACE::FlagSaver flags;
    rdma::FLAGS_rdma_connect_srq = true;
    ASSERT_NO_FATAL_FAILURE(StartRpc(2000));
    butil::fd_guard peer(AcceptPeer());
    ASSERT_GE(peer, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(peer, 3, ExpectSrqOnFirstHello()));
    rdma::RdmaHello hello = MakeValidV3Hello();
    hello.set_block_size(0);
    std::string packet = MakeV3Packet(hello);
    ASSERT_TRUE(WriteAll(peer, packet.data(), packet.size()));
    ASSERT_NO_FATAL_FAILURE(ReadAck(peer, false));
    ASSERT_NO_FATAL_FAILURE(CompleteRpc(peer));
    EXPECT_EQ(3, RdmaTransportOf(_socket)->_rdma_ep->_handshake_version);
    ASSERT_NO_FATAL_FAILURE(ExpectNoConnection());
}

TEST_F(RdmaHandshakeRetryTest, srq_client_retries_v3_private_rq_if_peer_omits_srq) {
    auto reply = MakeValidV3Hello();
    reply.set_qp_num(1);
    CheckPrivateRetryAfterV3Reply(reply);
}

TEST_F(RdmaHandshakeRetryTest, srq_client_retries_private_rq_after_early_v3_refusal) {
    // Early v3 servers returned private parameters with QPN zero and no refusal flag.
    CheckPrivateRetryAfterV3Reply(MakeValidV3Hello());
}

TEST_F(RdmaHandshakeRetryTest, explicit_v3_refusal_takes_precedence_over_valid_srq_parameters) {
    auto reply = MakeValidV3Hello();
    reply.set_qp_num(1);
    reply.set_srq_protocol(1);
    reply.set_rq_size(0);
    reply.set_fc_window(32);
    reply.set_declined(true);
    CheckPrivateRetryAfterV3Reply(reply);
}

TEST_F(RdmaHandshakeRetryTest, invalid_srq_options_send_private_hello_on_original_fd) {
    if (!rdma::g_skip_rdma_init) {
        GTEST_SKIP() << "Uses per-test startup options and simulated QP activation";
    }
    GFLAGS_NAMESPACE::FlagSaver flags;
    rdma::FLAGS_rdma_connect_srq = true;
    rdma::FLAGS_rdma_srq_workers = 0;
    ASSERT_NO_FATAL_FAILURE(StartRpc(2000));
    butil::fd_guard peer(AcceptPeer());
    ASSERT_GE(peer, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(peer, 3, false));
    std::string packet = MakeV3Packet(MakeValidV3Hello());
    ASSERT_TRUE(WriteAll(peer, packet.data(), packet.size()));
    ASSERT_NO_FATAL_FAILURE(ReadAck(peer, true));
    ASSERT_RDMA_STATE(rdma::RdmaEndpoint::ESTABLISHED, RdmaTransportOf(_socket));
    EXPECT_EQ(rdma::RdmaQueueMode::PRIVATE_RQ, RdmaTransportOf(_socket)->_rdma_ep->_queue_mode);
    ASSERT_NO_FATAL_FAILURE(ExpectNoConnection());
}

namespace {
decltype(rdma::IbvCreateQp) g_real_create_qp;
butil::atomic<int> g_srq_qp_attempts{0};

ibv_qp* RefuseSecondSrqQp(ibv_pd* pd, ibv_qp_init_attr* attr) {
    if (attr->srq != nullptr && g_srq_qp_attempts.fetch_add(1) != 0) {
        errno = ENOMEM;
        return nullptr;
    }
    return g_real_create_qp(pd, attr);
}
}  // namespace

void RdmaHandshakeRetryTest::CheckServerSrqFallback(bool accept_srq) {
    if (!FLAGS_rdma_test_enable || rdma::FLAGS_rdma_use_polling) {
        GTEST_SKIP() << "Requires event-mode RDMA hardware";
    }
    GFLAGS_NAMESPACE::FlagSaver flags;
    rdma::FLAGS_rdma_connect_srq = true;
    // One create call per endpoint, including on devices that refuse inline data.
    rdma::FLAGS_rdma_srq_inline_size = 0;
    _listener.reset(-1);
    StartServer();
    ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption(
        "rdma_accept_srq", accept_srq ? "true" : "false").empty());
    g_srq_qp_attempts.store(0);
    g_real_create_qp = rdma::IbvCreateQp;
    rdma::IbvCreateQp = RefuseSecondSrqQp;
    auto restore = butil::MakeScopeGuard([] { rdma::IbvCreateQp = g_real_create_qp; });

    int served_before = g_echo_served.load(butil::memory_order_relaxed);
    ASSERT_NO_FATAL_FAILURE(StartRpc(2000));
    bthread_id_join(_cntl.call_id());
    ASSERT_FALSE(_cntl.Failed()) << _cntl.ErrorText();
    EXPECT_EQ(0, _cntl.retried_count());
    EXPECT_EQ(served_before + 1, g_echo_served.load(butil::memory_order_relaxed));
    // Only the outgoing QP is created when the server declines SRQ by policy.
    EXPECT_EQ(accept_srq ? 2 : 1, g_srq_qp_attempts.load());
    ASSERT_NO_FATAL_FAILURE(CheckEstablishedPrivateRq(3));
}

TEST_F(RdmaHandshakeRetryTest, server_srq_qp_failure_completes_rpc_over_private_rq) {
    CheckServerSrqFallback(true);
}

TEST_F(RdmaHandshakeRetryTest, server_declines_srq_before_creating_an_srq_qp) {
    CheckServerSrqFallback(false);
}

TEST_F(RdmaHandshakeRetryTest, rejected_srq_retries_private_once_then_completes_rpc_over_tcp) {
    if (rdma::FLAGS_rdma_use_polling) {
        GTEST_SKIP() << "The first hello must offer an SRQ";
    }
    GFLAGS_NAMESPACE::FlagSaver flags;
    rdma::FLAGS_rdma_connect_srq = true;
    ASSERT_NO_FATAL_FAILURE(StartRpc(2000));
    butil::fd_guard first(AcceptPeer());
    ASSERT_GE(first, 0);
    int64_t deadline_us = _socket->_connect_deadline_us;
    auto refusal = MakeV3Refusal();
    refusal.clear_declined();  // All-zero refusal from an older v3 server.
    ASSERT_NO_FATAL_FAILURE(ExchangeSrqHello(refusal, first));

    butil::fd_guard second(AcceptPeer());
    ASSERT_GE(second, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(second, 3, false));
    EXPECT_EQ(deadline_us, _socket->_connect_deadline_us);
    std::string packet = MakeV3Packet(refusal);
    ASSERT_TRUE(WriteAll(second, packet.data(), packet.size()));
    ASSERT_NO_FATAL_FAILURE(ReadAck(second, false));
    ASSERT_NO_FATAL_FAILURE(CompleteRpc(second));
    ASSERT_RDMA_STATE(rdma::RdmaEndpoint::FALLBACK_TCP, RdmaTransportOf(_socket));
    ASSERT_NO_FATAL_FAILURE(ExpectNoConnection());
}

TEST_F(RdmaHandshakeRetryTest, polling_sends_private_hello_when_client_prefers_srq) {
    if (!rdma::FLAGS_rdma_use_polling) {
        GTEST_SKIP() << "Requires polling mode";
    }
    GFLAGS_NAMESPACE::FlagSaver flags;
    rdma::FLAGS_rdma_connect_srq = true;
    ASSERT_NO_FATAL_FAILURE(StartRpc(2000));
    butil::fd_guard peer(AcceptPeer());
    ASSERT_GE(peer, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(peer, 3, false));
    std::string packet = MakeV3Packet(MakeV3Refusal());
    ASSERT_TRUE(WriteAll(peer, packet.data(), packet.size()));
    ASSERT_NO_FATAL_FAILURE(ReadAck(peer, false));
    ASSERT_NO_FATAL_FAILURE(CompleteRpc(peer));
    ASSERT_NO_FATAL_FAILURE(ExpectNoConnection());
}

TEST_F(RdmaHandshakeRetryTest, private_allocation_failure_keeps_acknowledged_tcp_connection) {
    if (!rdma::g_skip_rdma_init || rdma::FLAGS_rdma_use_polling) {
        GTEST_SKIP() << "Requires a simulated event-mode SRQ";
    }
    GFLAGS_NAMESPACE::FlagSaver flags;
    rdma::FLAGS_rdma_connect_srq = true;
    ASSERT_NO_FATAL_FAILURE(StartRpc(2000));
    butil::fd_guard peer(AcceptPeer());
    ASSERT_GE(peer, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(peer, 3, true));

    bool saved = rdma::g_fail_resource_alloc_for_test.exchange(true);
    auto restore = butil::MakeScopeGuard([saved] {
        rdma::g_fail_resource_alloc_for_test = saved;
    });
    std::string packet = MakeV3Packet(MakeV3Refusal());
    ASSERT_TRUE(WriteAll(peer, packet.data(), packet.size()));
    ASSERT_NO_FATAL_FAILURE(ReadAck(peer, false));
    ASSERT_NO_FATAL_FAILURE(CompleteRpc(peer));
    ASSERT_NO_FATAL_FAILURE(ExpectNoConnection());
}

TEST_F(RdmaHandshakeRetryTest, private_retry_eof_after_srq_bringup_failure_finishes_rpc) {
    if (!rdma::g_skip_rdma_init || rdma::FLAGS_rdma_use_polling) {
        GTEST_SKIP() << "Requires a simulated event-mode SRQ";
    }
    GFLAGS_NAMESPACE::FlagSaver flags;
    rdma::FLAGS_rdma_connect_srq = true;
    bool saved = rdma::g_fail_srq_bringup_for_test.exchange(true);
    auto restore = butil::MakeScopeGuard([saved] {
        rdma::g_fail_srq_bringup_for_test = saved;
    });
    ASSERT_NO_FATAL_FAILURE(StartRpc(2000));
    butil::fd_guard first(AcceptPeer());
    ASSERT_GE(first, 0);
    auto hello = MakeValidV3Hello();
    hello.set_srq_protocol(1);
    hello.set_rq_size(0);
    hello.set_fc_window(32);
    ASSERT_NO_FATAL_FAILURE(ExchangeSrqHello(hello, first));

    butil::fd_guard second(AcceptPeer());
    ASSERT_GE(second, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(second, 3, false));
    second.reset(-1);
    bthread_id_join(_cntl.call_id());
    EXPECT_EQ(EEOF, _cntl.ErrorCode());
    EXPECT_EQ(0, _cntl.retried_count());
    ASSERT_NO_FATAL_FAILURE(ExpectNoConnection());
}

TEST_F(RdmaHandshakeRetryTest, malformed_v3_reply_is_not_retried) {
    ASSERT_NO_FATAL_FAILURE(StartRpc(2000));
    butil::fd_guard peer(AcceptPeer());
    ASSERT_GE(peer, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(peer, 3, ExpectSrqOnFirstHello()));
    ASSERT_TRUE(WriteAll(peer, "RDM3\0\0\0\0", 8));
    bthread_id_join(_cntl.call_id());
    EXPECT_EQ(EPROTO, _cntl.ErrorCode());
    ASSERT_NO_FATAL_FAILURE(ExpectNoConnection());
}

TEST_F(RdmaHandshakeRetryTest, truncated_v3_reply_is_not_retried) {
    ASSERT_NO_FATAL_FAILURE(StartRpc(2000));
    butil::fd_guard peer(AcceptPeer());
    ASSERT_GE(peer, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(peer, 3, ExpectSrqOnFirstHello()));
    ASSERT_TRUE(WriteAll(peer, "RDM3", 4));
    peer.reset(-1);
    bthread_id_join(_cntl.call_id());
    EXPECT_EQ(EEOF, _cntl.ErrorCode());
    ASSERT_NO_FATAL_FAILURE(ExpectNoConnection());
}

TEST_F(RdmaHandshakeRetryTest, reconnect_failure_finishes_rpc) {
    ASSERT_NO_FATAL_FAILURE(StartRpc(2000));
    butil::fd_guard peer(AcceptPeer());
    ASSERT_GE(peer, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(peer, 3, ExpectSrqOnFirstHello()));
    _listener.reset(-1);
    peer.reset(-1);
    bthread_id_join(_cntl.call_id());
    EXPECT_EQ(ECONNREFUSED, _cntl.ErrorCode());
    ASSERT_RDMA_STATE(rdma::RdmaEndpoint::FAILED, RdmaTransportOf(_socket));
}

TEST_F(RdmaHandshakeRetryTest, v2_failure_finishes_without_another_retry) {
    ASSERT_NO_FATAL_FAILURE(StartRpc(2000));
    butil::fd_guard first(AcceptPeer());
    ASSERT_GE(first, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(first, 3, ExpectSrqOnFirstHello()));
    first.reset(-1);
    butil::fd_guard second(AcceptPeer());
    ASSERT_GE(second, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(second, 2, false));
    second.reset(-1);
    bthread_id_join(_cntl.call_id());
    EXPECT_EQ(EEOF, _cntl.ErrorCode());
    EXPECT_EQ(0, _cntl.retried_count());
    ASSERT_NO_FATAL_FAILURE(ExpectNoConnection());
}

TEST_F(RdmaHandshakeRetryTest, retry_keeps_original_deadline) {
    ASSERT_NO_FATAL_FAILURE(StartRpc(500));
    butil::fd_guard first(AcceptPeer());
    ASSERT_GE(first, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(first, 3, ExpectSrqOnFirstHello()));
    int64_t deadline_us = _socket->_connect_deadline_us;
    bthread_usleep(100000);
    first.reset(-1);
    butil::fd_guard second(AcceptPeer());
    ASSERT_GE(second, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(second, 2, false));
    EXPECT_EQ(deadline_us, _socket->_connect_deadline_us);
    bthread_id_join(_cntl.call_id());
    EXPECT_EQ(ETIMEDOUT, _cntl.ErrorCode());
    ASSERT_RDMA_STATE(rdma::RdmaEndpoint::FAILED, RdmaTransportOf(_socket));
    ASSERT_NO_FATAL_FAILURE(ExpectNoConnection());
}

TEST_F(RdmaTest, expired_deadline_before_client_allocation_fails_handshake) {
    GFLAGS_NAMESPACE::FlagSaver flags;
    rdma::FLAGS_rdma_connect_srq = false;
    SocketOptions options;
    options.socket_mode = SOCKET_MODE_RDMA;
    SocketId sid;
    ASSERT_EQ(0, Socket::Create(options, &sid));
    SocketUniquePtr socket;
    ASSERT_EQ(0, Socket::Address(sid, &socket));
    BUTIL_SCOPE_EXIT { socket->SetFailed(); };

    socket->_connect_deadline_us = butil::gettimeofday_us() - 1;
    auto* ep = RdmaTransportOf(socket)->GetRdmaEp();
    errno = 0;
    EXPECT_EQ(rdma::RdmaEndpoint::FAILED, ep->NegotiateAtClient());
    EXPECT_EQ(ETIMEDOUT, errno);
}

TEST_F(RdmaTest, expired_deadline_after_terminal_ack_preserves_outcome) {
    if (!rdma::g_skip_rdma_init) {
        GTEST_SKIP() << "Publishing a synthetic RDMA result requires mock QP activation";
    }
    for (auto outcome : {rdma::RdmaEndpoint::ESTABLISHED, rdma::RdmaEndpoint::FALLBACK_TCP}) {
        SocketOptions options;
        options.socket_mode = SOCKET_MODE_RDMA;
        SocketId sid;
        ASSERT_EQ(0, Socket::Create(options, &sid));
        SocketUniquePtr socket;
        ASSERT_EQ(0, Socket::Address(sid, &socket));
        BUTIL_SCOPE_EXIT { socket->SetFailed(); };
        auto* transport = RdmaTransportOf(socket);
        auto* ep = transport->GetRdmaEp();

        // Model a bthread resuming after it wrote the final ACK in time.
        ep->_state = rdma::RdmaEndpoint::C_ACK_SEND;
        socket->_connect_deadline_us = butil::gettimeofday_us() - 1;
        ASSERT_EQ(0, ep->FinishClientHandshake(outcome));
        EXPECT_EQ(outcome, ep->_state.load());
        EXPECT_EQ(outcome == rdma::RdmaEndpoint::ESTABLISHED ?
                      RdmaTransport::RDMA_ON : RdmaTransport::RDMA_OFF,
                  transport->_rdma_state);
    }
}

TEST_F(RdmaHandshakeRetryTest, silent_v3_peer_obeys_connect_timeout) {
    ASSERT_NO_FATAL_FAILURE(StartRpc(200));
    butil::fd_guard peer(AcceptPeer());
    ASSERT_GE(peer, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(peer, 3, ExpectSrqOnFirstHello()));
    bthread_id_join(_cntl.call_id());
    EXPECT_EQ(ETIMEDOUT, _cntl.ErrorCode());
    ASSERT_NO_FATAL_FAILURE(ExpectNoConnection());
}

TEST_F(RdmaHandshakeRetryTest, pooled_handshake_timeout_marks_main_unreachable) {
    ASSERT_NO_FATAL_FAILURE(CheckPooledTimeoutConversion(false));
}

TEST_F(RdmaHandshakeRetryTest, pooled_retry_timeout_marks_main_unreachable) {
    ASSERT_NO_FATAL_FAILURE(CheckPooledTimeoutConversion(true));
}

TEST_F(RdmaHandshakeRetryTest, failed_socket_stops_handshake_without_deadline) {
    ASSERT_NO_FATAL_FAILURE(StartRpc(0));
    butil::fd_guard peer(AcceptPeer());
    ASSERT_GE(peer, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(peer, 3, ExpectSrqOnFirstHello()));
    _socket->SetFailed(ECANCELED, "Cancel during handshake");
    bthread_id_join(_cntl.call_id());
    EXPECT_EQ(ECANCELED, _cntl.ErrorCode());
    ASSERT_RDMA_STATE(rdma::RdmaEndpoint::FAILED, RdmaTransportOf(_socket));
    ASSERT_NO_FATAL_FAILURE(ExpectNoConnection());
}

class RdmaHandshakeFdReplacementTest : public RdmaTest {
protected:
    void SetUp() override {
        int fds[2];
        ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
        butil::fd_guard original(fds[0]);
        _old_peer.reset(fds[1]);
        _old_fd = original;

        ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
        _new_fd.reset(fds[0]);
        _new_peer.reset(fds[1]);

        SocketOptions options;
        options.fd = original.release();
        options.socket_mode = SOCKET_MODE_RDMA;
        // Exercise both removal of the old consumer and registration of the
        // replacement. No peer sends data, so the callback stays idle.
        options.on_edge_triggered_events = [](Socket*) {};
        SocketId id;
        ASSERT_EQ(0, Socket::Create(options, &id));
        ASSERT_EQ(0, Socket::Address(id, &_socket));
    }

    void TearDown() override {
        if (_socket) {
            _socket->SetFailed(ECANCELED, "Replacement test finished");
            _socket.reset();
        }
        RdmaTest::TearDown();
    }

    void CheckRejectedReplacement(int expected_error) {
        int new_fd = _new_fd.release();
        int rc = RdmaTransportOf(_socket)->GetRdmaEp()->ReplaceHandshakeFd(new_fd);
        int error = errno;
        EXPECT_EQ(-1, rc);
        EXPECT_EQ(expected_error, error);
        EXPECT_EQ(_old_fd, _socket->fd());
        EXPECT_NE(-1, fcntl(_old_fd, F_GETFD));
        EXPECT_EQ(-1, fcntl(new_fd, F_GETFD));
        EXPECT_EQ(EBADF, errno);
        char byte;
        EXPECT_EQ(0, recv(_new_peer, &byte, sizeof(byte), MSG_DONTWAIT));

        // A caller may retain the failed Socket; only the replacement must
        // close immediately. Recycling must still close the original fd.
        _socket->SetFailed(ECANCELED, "Replacement test finished");
        _socket.reset();
        EXPECT_EQ(0, recv(_old_peer, &byte, sizeof(byte), MSG_DONTWAIT));
    }

    int _old_fd{-1};
    butil::fd_guard _old_peer;
    butil::fd_guard _new_fd;
    butil::fd_guard _new_peer;
    SocketUniquePtr _socket;
};

TEST_F(RdmaHandshakeFdReplacementTest, failed_socket_rejects_replacement) {
    // Model SetFailed after ReconnectForHandshake's last pre-check and before
    // fd replacement, without relying on thread scheduling to hit the window.
    ASSERT_EQ(0, _socket->SetFailed(ECANCELED, "Cancel before replacement"));
    CheckRejectedReplacement(ECANCELED);
}

TEST_F(RdmaHandshakeFdReplacementTest, expired_deadline_rejects_replacement) {
    // The same window also permits the original connection deadline to expire.
    _socket->_connect_deadline_us = butil::gettimeofday_us() - 1;
    CheckRejectedReplacement(ETIMEDOUT);
}

TEST_F(RdmaTest, v3_mtu_and_srq_wire_fields_are_independent) {
    rdma::RdmaHello msg = MakeValidV3Hello();
    msg.set_qp_num(1);
    std::string wire = msg.SerializeAsString();
    // Field 8 is the upstream MTU field. A legacy v3 hello must not select SRQ.
    wire.append("\x40\x05", 2);
    ASSERT_TRUE(msg.ParseFromString(wire));
    ASSERT_TRUE(rdma::v3_wire::ValidRdmaHello(msg));
    EXPECT_EQ(static_cast<uint32_t>(IBV_MTU_4096), msg.mtu());
    EXPECT_FALSE(msg.has_srq_protocol());
    EXPECT_FALSE(msg.has_fc_window());

    msg.set_rq_size(0);
    wire = msg.SerializeAsString();
    // Fields 9 and 10 select SRQ and its initial window independently of MTU.
    wire.append("\x48\x01\x50\x20", 4);
    ASSERT_TRUE(msg.ParseFromString(wire));
    ASSERT_TRUE(rdma::v3_wire::ValidRdmaHello(msg));
    rdma::ParsedHello parsed{};
    rdma::v3_wire::TranslateHello(msg, &parsed);
    ASSERT_TRUE(parsed.path_mtu.has_value());
    EXPECT_EQ(static_cast<uint32_t>(IBV_MTU_4096), *parsed.path_mtu);
    EXPECT_EQ(1u, parsed.srq_protocol);
    EXPECT_EQ(32u, parsed.fc_window);
    EXPECT_EQ(0u, parsed.rq_size);
}

TEST_F(RdmaTest, v3_recognizes_legacy_refusals) {
    using rdma::v3_wire::IsLegacyDeclinedHello;
    auto refusal = MakeV3Refusal();
    refusal.clear_declined();
    EXPECT_TRUE(IsLegacyDeclinedHello(refusal));
    refusal.set_read_max_size(0);
    EXPECT_FALSE(IsLegacyDeclinedHello(refusal));
    refusal.clear_read_max_size();
    refusal.set_fc_window(0);
    EXPECT_FALSE(IsLegacyDeclinedHello(refusal));
    refusal.clear_fc_window();
    refusal.set_gid("");
    EXPECT_FALSE(IsLegacyDeclinedHello(refusal));
    refusal.set_gid(std::string(sizeof(ibv_gid), '\x01'));
    EXPECT_FALSE(IsLegacyDeclinedHello(refusal));

    auto legacy = MakeValidV3Hello();
    legacy.set_gid(std::string(sizeof(ibv_gid), '\x01'));
    legacy.set_lid(1);
    legacy.set_qp_num(0);
    EXPECT_TRUE(IsLegacyDeclinedHello(legacy));
    legacy.set_qp_num(1);
    EXPECT_FALSE(IsLegacyDeclinedHello(legacy));
    legacy.set_qp_num(0);
    legacy.set_mtu(IBV_MTU_1024);
    EXPECT_FALSE(IsLegacyDeclinedHello(legacy));
    legacy.clear_mtu();
    legacy.set_srq_protocol(0);
    EXPECT_FALSE(IsLegacyDeclinedHello(legacy));
    legacy.clear_srq_protocol();
    auto* ece = legacy.mutable_ece();
    ece->set_vendor_id(1);
    ece->set_options(0);
    ece->set_comp_mask(0);
    EXPECT_FALSE(IsLegacyDeclinedHello(legacy));
    legacy.clear_ece();
    legacy.clear_gid();
    EXPECT_FALSE(IsLegacyDeclinedHello(legacy));
}

TEST_F(RdmaTest, v3_srq_profile_requires_explicit_valid_window_and_zero_rq) {
    rdma::RdmaHello msg = MakeValidV3Hello();
    msg.set_qp_num(1);
    ASSERT_TRUE(rdma::v3_wire::ValidRdmaHello(msg));
    msg.set_srq_protocol(1);
    msg.set_fc_window(32);
    EXPECT_FALSE(rdma::v3_wire::ValidRdmaHello(msg));
    msg.set_rq_size(0);
    ASSERT_TRUE(rdma::v3_wire::ValidRdmaHello(msg));
    rdma::ParsedHello parsed{};
    rdma::v3_wire::TranslateHello(msg, &parsed);
    EXPECT_EQ(1u, parsed.srq_protocol);
    EXPECT_EQ(32u, parsed.fc_window);
    EXPECT_EQ(0u, parsed.rq_size);
    for (uint32_t window : {0u, 1u, 3u, 65536u, UINT32_MAX}) {
        msg.set_fc_window(window);
        EXPECT_FALSE(rdma::v3_wire::ValidRdmaHello(msg));
    }
    for (uint32_t window : {4u, 32u, 65535u}) {
        msg.set_fc_window(window);
        EXPECT_TRUE(rdma::v3_wire::ValidRdmaHello(msg));
    }
    msg.set_srq_protocol(2);
    EXPECT_FALSE(rdma::v3_wire::ValidRdmaHello(msg));
    msg.clear_srq_protocol();
    msg.set_rq_size(16);
    EXPECT_FALSE(rdma::v3_wire::ValidRdmaHello(msg));
    msg.clear_fc_window();
    EXPECT_TRUE(rdma::v3_wire::ValidRdmaHello(msg));
}


TEST_F(RdmaTest, v3_client_hello_bytes_baseline) {
    butil::fd_guard sockfd(butil::tcp_listen(g_ep));
    EXPECT_TRUE(sockfd >= 0);

    Channel channel;
    ChannelOptions chan_options;
    chan_options.socket_mode = SOCKET_MODE_RDMA;
    chan_options.connect_timeout_ms = 500;
    chan_options.timeout_ms = 500;
    chan_options.max_retry = 0;
    ASSERT_EQ(0, channel.Init(g_ep, &chan_options));

    Controller cntl;
    test::EchoRequest req;
    test::EchoResponse res;
    req.set_message(__FUNCTION__);
    google::protobuf::Closure* done = DoNothing();
    ::test::EchoService::Stub(&channel).Echo(&cntl, &req, &res, done);

    butil::fd_guard acc_fd(accept(sockfd, nullptr, nullptr));
    ASSERT_TRUE(acc_fd >= 0);

    // [0..4) magic "RDM3"
    uint8_t magic[4];
    ASSERT_EQ(4, read(acc_fd, magic, 4));
    ASSERT_EQ(0, memcmp(magic, "RDM3", 4));

    // [4..8) `pb_size`, big-endian uint32, must be in (0, 4096]
    uint8_t size_buf[4];
    ASSERT_EQ(4, read(acc_fd, size_buf, 4));
    uint32_t pb_size =
        butil::NetToHost32(*reinterpret_cast<uint32_t*>(size_buf));
    ASSERT_GT(pb_size, 0u);
    ASSERT_LE(pb_size, 4096u);

    // `[8..8+pb_size)` RdmaHello protobuf body.
    std::string body(pb_size, '\0');
    ASSERT_EQ((ssize_t)pb_size, read(acc_fd, &body[0], pb_size));
    rdma::RdmaHello msg;
    ASSERT_TRUE(msg.ParseFromString(body));

    // All 6 required fields must be present (ParseFromString would
    // have already returned false otherwise).
    ASSERT_TRUE(msg.has_block_size());
    ASSERT_TRUE(msg.has_sq_size());
    ASSERT_TRUE(msg.has_rq_size());
    ASSERT_TRUE(msg.has_lid());
    ASSERT_TRUE(msg.has_gid());
    ASSERT_TRUE(msg.has_qp_num());
    // `gid` wire encoding must be exactly 16 bytes (sizeof(ibv_gid)).
    ASSERT_EQ(sizeof(ibv_gid), msg.gid().size());

    // Let the RPC time out and release resources.
    bthread_id_join(cntl.call_id());
}

TEST_F(RdmaTest, v3_server_hello_bytes_baseline) {
    StartServer();

    sockaddr_in addr;
    bzero((char*)&addr, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(RDMA_TEST_PORT);

    butil::fd_guard sockfd(socket(AF_INET, SOCK_STREAM, 0));
    ASSERT_TRUE(sockfd >= 0);
    ASSERT_EQ(0, connect(sockfd, (sockaddr*)&addr, sizeof(sockaddr)));
    SocketUniquePtr s = WaitForServerSocket();
    ASSERT_EQ(rdma::RdmaEndpoint::UNINIT, RdmaTransportOf(s)->_rdma_ep->_state);

    // Send a valid v3 hello.
    std::string packet = MakeV3Packet(MakeValidV3Hello());
    ASSERT_EQ((ssize_t)packet.size(),
              write(sockfd, packet.data(), packet.size()));
    ASSERT_RDMA_STATE(rdma::RdmaEndpoint::S_ACK_WAIT, RdmaTransportOf(s));

    // Read server's reply hello: 4B magic + 4B `pb_size` + body.
    uint8_t reply_magic[4];
    ASSERT_EQ(4, read(sockfd, reply_magic, 4));
    ASSERT_EQ(0, memcmp(reply_magic, "RDM3", 4));

    uint8_t size_buf[4];
    ASSERT_EQ(4, read(sockfd, size_buf, 4));
    uint32_t pb_size =
        butil::NetToHost32(*reinterpret_cast<uint32_t*>(size_buf));
    ASSERT_GT(pb_size, 0u);
    ASSERT_LE(pb_size, 4096u);

    std::string body(pb_size, '\0');
    ASSERT_EQ((ssize_t)pb_size, read(sockfd, &body[0], pb_size));
    rdma::RdmaHello reply;
    ASSERT_TRUE(reply.ParseFromString(body));
    ASSERT_TRUE(reply.has_block_size());
    ASSERT_TRUE(reply.has_sq_size());
    ASSERT_TRUE(reply.has_rq_size());
    ASSERT_TRUE(reply.has_gid());
    ASSERT_EQ(sizeof(ibv_gid), reply.gid().size());

    // Drive the server into FALLBACK_TCP via ACK `flags`=0 so the test ends
    // cleanly without requiring real RDMA hardware.
    uint32_t flags = butil::HostToNet32(0);
    ASSERT_EQ((ssize_t)sizeof(flags),
              write(sockfd, &flags, sizeof(flags)));
    ASSERT_RDMA_STATE(rdma::RdmaEndpoint::FALLBACK_TCP, RdmaTransportOf(s));

    sockfd.reset(-1);
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());

    StopServer();
}

TEST_F(RdmaTest, v3_server_rejects_zero_pb_size) {
    StartServer();

    sockaddr_in addr;
    bzero((char*)&addr, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(RDMA_TEST_PORT);
    butil::fd_guard sockfd(socket(AF_INET, SOCK_STREAM, 0));
    ASSERT_TRUE(sockfd >= 0);
    ASSERT_EQ(0, connect(sockfd, (sockaddr*)&addr, sizeof(sockaddr)));
    SocketUniquePtr s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);

    // "RDM3" + `pb_size` = 0 (4B big-endian zero).
    uint8_t buf[8] = {'R', 'D', 'M', '3', 0, 0, 0, 0};
    ASSERT_EQ(8, write(sockfd, buf, 8));
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());

    sockfd.reset(-1);
    StopServer();
}

TEST_F(RdmaTest, v3_server_rejects_oversized_pb_size) {
    StartServer();

    sockaddr_in addr;
    bzero((char*)&addr, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(RDMA_TEST_PORT);
    butil::fd_guard sockfd(socket(AF_INET, SOCK_STREAM, 0));
    ASSERT_TRUE(sockfd >= 0);
    ASSERT_EQ(0, connect(sockfd, (sockaddr*)&addr, sizeof(sockaddr)));
    SocketUniquePtr s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);

    uint8_t buf[8];
    memcpy(buf, "RDM3", 4);
    // `pb_size` just above the allowed maximum -> rejected.
    uint32_t pb_size_be =
        butil::HostToNet32(static_cast<uint32_t>(rdma::HELLO_V3_MAX_PB_SIZE + 1));
    memcpy(buf + 4, &pb_size_be, 4);
    ASSERT_EQ(8, write(sockfd, buf, 8));
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());

    sockfd.reset(-1);
    StopServer();
}

TEST_F(RdmaTest, v3_server_rejects_invalid_pb_bytes) {
    StartServer();

    sockaddr_in addr;
    bzero((char*)&addr, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(RDMA_TEST_PORT);
    butil::fd_guard sockfd(socket(AF_INET, SOCK_STREAM, 0));
    ASSERT_TRUE(sockfd >= 0);
    ASSERT_EQ(0, connect(sockfd, (sockaddr*)&addr, sizeof(sockaddr)));
    SocketUniquePtr s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);

    // "RDM3" + `pb_size` = 8 + 8 bytes of 0xff (invalid protobuf body).
    uint8_t buf[16];
    memcpy(buf, "RDM3", 4);
    uint32_t pb_size_be = butil::HostToNet32(8);
    memcpy(buf + 4, &pb_size_be, 4);
    memset(buf + 8, 0xff, 8);
    ASSERT_EQ(16, write(sockfd, buf, 16));
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());

    sockfd.reset(-1);
    StopServer();
}

TEST_F(RdmaTest, v3_server_invalid_sq_size_falls_back) {
    StartServer();

    sockaddr_in addr;
    bzero((char*)&addr, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(RDMA_TEST_PORT);
    butil::fd_guard sockfd(socket(AF_INET, SOCK_STREAM, 0));
    ASSERT_TRUE(sockfd >= 0);
    ASSERT_EQ(0, connect(sockfd, (sockaddr*)&addr, sizeof(sockaddr)));
    SocketUniquePtr s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);

    rdma::RdmaHello msg = MakeValidV3Hello();
    msg.set_sq_size(0);  // invalid: < MIN_QP_SIZE (16)
    std::string packet = MakeV3Packet(msg);
    ASSERT_TRUE(WriteAll(sockfd, packet.data(), packet.size()));

    // Server validated the hello as invalid -> `_rdma_state` = RDMA_OFF,
    // but still proceeds to S_ACK_WAIT (sends its own reply hello).
    ASSERT_RDMA_STATE(rdma::RdmaEndpoint::S_ACK_WAIT, RdmaTransportOf(s));
    ASSERT_EQ(RdmaTransport::RDMA_OFF, RdmaTransportOf(s)->_rdma_state);

    // Drain server's reply hello (content not asserted here, covered
    // by v3_server_hello_bytes_baseline).
    uint8_t reply_hdr[8];
    ASSERT_EQ(8, read(sockfd, reply_hdr, 8));
    ASSERT_EQ(0, memcmp(reply_hdr, "RDM3", 4));
    uint32_t reply_pb_size = butil::NetToHost32(
            *reinterpret_cast<uint32_t*>(reply_hdr + 4));
    std::string reply_body(reply_pb_size, '\0');
    ASSERT_EQ((ssize_t)reply_pb_size,
              read(sockfd, &reply_body[0], reply_pb_size));

    // Client ACK `flags`=0 -> server settles into FALLBACK_TCP.
    uint32_t flags = butil::HostToNet32(0);
    ASSERT_EQ((ssize_t)sizeof(flags),
              write(sockfd, &flags, sizeof(flags)));
    ASSERT_RDMA_STATE(rdma::RdmaEndpoint::FALLBACK_TCP, RdmaTransportOf(s));

    sockfd.reset(-1);
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());

    StopServer();
}

// RAII guard to toggle `FLAGS_rdma_ece` for a single test and restore it.
class EceFlagGuard {
public:
    explicit EceFlagGuard(bool v) : _saved(rdma::FLAGS_rdma_ece) {
        rdma::FLAGS_rdma_ece = v;
    }

    ~EceFlagGuard() {
        rdma::FLAGS_rdma_ece = _saved;
    }
private:
    bool _saved;
};

// Build a valid v3 hello that also carries an ECE block.
rdma::RdmaHello MakeValidV3HelloWithEce(uint32_t vendor_id,
                                        uint32_t options,
                                        uint32_t comp_mask) {
    rdma::RdmaHello msg = MakeValidV3Hello();
    rdma::RdmaEce* ece = msg.mutable_ece();
    ece->set_vendor_id(vendor_id);
    ece->set_options(options);
    ece->set_comp_mask(comp_mask);
    return msg;
}

// Read the server's v3 reply hello (4B magic + 4B `pb_size` + body) and parse
// it into `reply`. Asserts the framing along the way.
static void ReadServerV3Reply(int fd, rdma::RdmaHello* reply) {
    uint8_t reply_hdr[8];
    ASSERT_EQ(8, read(fd, reply_hdr, 8));
    ASSERT_EQ(0, memcmp(reply_hdr, "RDM3", 4));
    uint32_t reply_pb_size = butil::NetToHost32(*reinterpret_cast<uint32_t*>(reply_hdr + 4));
    ASSERT_GT(reply_pb_size, 0u);
    ASSERT_LE(reply_pb_size, 4096u);
    std::string reply_body(reply_pb_size, '\0');
    ASSERT_EQ((ssize_t)reply_pb_size,
              read(fd, &reply_body[0], reply_pb_size));
    ASSERT_TRUE(reply->ParseFromString(reply_body));
}

TEST_F(RdmaTest, v3_servers_send_explicit_refusal_with_legacy_zero_fields) {
    GFLAGS_NAMESPACE::FlagSaver flags;
    rdma::FLAGS_rdma_accept_srq = false;
    auto hello = MakeValidV3Hello();
    hello.set_qp_num(1);
    hello.set_srq_protocol(1);
    hello.set_rq_size(0);
    hello.set_fc_window(32);
    std::string packet = MakeV3Packet(hello);
    // Initialize registered IOBuf blocks before either server processes TCP bytes.
    for (auto mode : {SOCKET_MODE_RDMA, SOCKET_MODE_TCP}) {
        SCOPED_TRACE(mode);
        ServerOptions options;
        options.socket_mode = mode;
        Server server;
        ASSERT_EQ(0, server.Start(g_ep.port, &options));
        butil::fd_guard fd;
        ASSERT_NO_FATAL_FAILURE(ConnectToServer(&fd));
        ASSERT_TRUE(WriteAll(fd, packet.data(), packet.size()));
        rdma::RdmaHello reply;
        ASSERT_NO_FATAL_FAILURE(ReadServerV3Reply(fd, &reply));
        EXPECT_EQ(MakeV3Refusal().SerializeAsString(), reply.SerializeAsString());
        uint32_t ack = 0;
        ASSERT_TRUE(WriteAll(fd, &ack, sizeof(ack)));
    }
}

class RdmaServerQueueModeTest : public RdmaTest {
protected:
    void SetUp() override {
        if (!rdma::g_skip_rdma_init) {
            GTEST_SKIP() << "Synthetic hello has no peer QP for a hardware handshake";
        }
    }

    void CheckReply(bool request_srq, bool expect_rdma) {
        SCOPED_TRACE(::testing::Message() << "server_prefers_srq=" << rdma::FLAGS_rdma_connect_srq
                                          << ", request_srq=" << request_srq);
        butil::fd_guard fd;
        ASSERT_NO_FATAL_FAILURE(ConnectToServer(&fd));
        SocketUniquePtr server_socket = WaitForServerSocket();
        ASSERT_NE(nullptr, server_socket);
        auto hello = MakeValidV3Hello();
        if (request_srq) {
            hello.set_srq_protocol(1);
            hello.set_rq_size(0);
            hello.set_fc_window(32);
        }
        const std::string packet = MakeV3Packet(hello);
        ASSERT_TRUE(WriteAll(fd, packet.data(), packet.size()));
        rdma::RdmaHello reply;
        ASSERT_NO_FATAL_FAILURE(ReadServerV3Reply(fd, &reply));
        ASSERT_EQ(expect_rdma, rdma::v3_wire::ValidRdmaHello(reply));
        if (expect_rdma) {
            EXPECT_FALSE(reply.has_declined());
            EXPECT_EQ(request_srq ? 1u : 0u, reply.srq_protocol());
            if (request_srq) {
                EXPECT_EQ(static_cast<uint32_t>(rdma::FLAGS_rdma_srq_window), reply.fc_window());
            }
        } else {
            EXPECT_EQ(MakeV3Refusal().SerializeAsString(), reply.SerializeAsString());
        }
        uint32_t ack = butil::HostToNet32(expect_rdma ? rdma::HELLO_ACK_RDMA_OK : 0);
        ASSERT_TRUE(WriteAll(fd, &ack, sizeof(ack)));
        auto* transport = RdmaTransportOf(server_socket);
        if (expect_rdma) {
            ASSERT_RDMA_STATE(rdma::RdmaEndpoint::ESTABLISHED, transport);
            auto mode = request_srq ? rdma::RdmaQueueMode::SHARED_RQ
                                    : rdma::RdmaQueueMode::PRIVATE_RQ;
            EXPECT_EQ(mode, transport->_rdma_ep->_queue_mode);
        } else {
            ASSERT_RDMA_STATE(rdma::RdmaEndpoint::FALLBACK_TCP, transport);
        }
        fd.reset(-1);
        server_socket.reset();
        ASSERT_TRUE(WaitForServerSocketGone());
    }
};

TEST_F(RdmaServerQueueModeTest, honors_client_queue_mode_with_either_local_preference) {
    GFLAGS_NAMESPACE::FlagSaver flags;
    rdma::FLAGS_rdma_use_polling = false;
    rdma::FLAGS_rdma_accept_srq = true;
    for (bool server_prefers_srq : {false, true}) {
        rdma::FLAGS_rdma_connect_srq = server_prefers_srq;
        StartServer();
        ASSERT_NO_FATAL_FAILURE(CheckReply(false, true));
        ASSERT_NO_FATAL_FAILURE(CheckReply(true, true));
        StopServer();
    }
}

TEST_F(RdmaServerQueueModeTest, unavailable_srq_declines_then_accepts_private_rq) {
    GFLAGS_NAMESPACE::FlagSaver flags;
    rdma::FLAGS_rdma_use_polling = false;
    rdma::FLAGS_rdma_connect_srq = false;
    rdma::FLAGS_rdma_accept_srq = true;
    rdma::FLAGS_rdma_srq_workers = 0;
    StartServer();
    ASSERT_NO_FATAL_FAILURE(CheckReply(true, false));
    ASSERT_NO_FATAL_FAILURE(CheckReply(false, true));
    StopServer();
}

TEST_F(RdmaServerQueueModeTest, reloading_srq_admission_changes_new_handshakes) {
    GFLAGS_NAMESPACE::FlagSaver flags;
    rdma::FLAGS_rdma_use_polling = false;
    GFLAGS_NAMESPACE::CommandLineFlagInfo info;
    ASSERT_TRUE(GFLAGS_NAMESPACE::GetCommandLineFlagInfo("rdma_accept_srq", &info));
    ASSERT_TRUE(info.has_validator_fn);
    StartServer();
    ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption("rdma_accept_srq", "false").empty());
    ASSERT_NO_FATAL_FAILURE(CheckReply(true, false));
    ASSERT_NO_FATAL_FAILURE(CheckReply(false, true));
    ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption("rdma_accept_srq", "true").empty());
    ASSERT_NO_FATAL_FAILURE(CheckReply(true, true));
    StopServer();
}

// A client hello carrying ECE must not break the server handshake: with ECE
// enabled the server still parses the hello and advances to S_ACK_WAIT.
TEST_F(RdmaTest, v3_server_accepts_client_hello_with_ece) {
    EceFlagGuard ece_flag_guard(true);
    StartServer();

    sockaddr_in addr;
    bzero((char*)&addr, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(RDMA_TEST_PORT);
    butil::fd_guard sockfd(socket(AF_INET, SOCK_STREAM, 0));
    ASSERT_TRUE(sockfd >= 0);
    ASSERT_EQ(0, connect(sockfd, (sockaddr*)&addr, sizeof(sockaddr)));
    SocketUniquePtr s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);

    rdma::RdmaHello msg = MakeValidV3HelloWithEce(0x02c9, 0x1, 0x0);
    std::string packet = MakeV3Packet(msg);
    ASSERT_EQ((ssize_t)packet.size(),
              write(sockfd, packet.data(), packet.size()));
    ASSERT_RDMA_STATE(rdma::RdmaEndpoint::S_ACK_WAIT, RdmaTransportOf(s));

    rdma::RdmaHello reply;
    ReadServerV3Reply(sockfd, &reply);

    // ACK `flags`=0 -> clean FALLBACK_TCP so the test ends without hardware.
    uint32_t flags = butil::HostToNet32(0);
    ASSERT_EQ((ssize_t)sizeof(flags), write(sockfd, &flags, sizeof(flags)));
    ASSERT_RDMA_STATE(rdma::RdmaEndpoint::FALLBACK_TCP, RdmaTransportOf(s));

    sockfd.reset(-1);
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());
    StopServer();
}

// When ECE negotiation is disabled, the server reply must NOT advertise ECE,
// even if the client advertised it (FillLocalRdmaHello degrade branch #1).
TEST_F(RdmaTest, v3_server_reply_has_no_ece_when_disabled) {
    EceFlagGuard ece_flag_guard(false);
    StartServer();

    sockaddr_in addr;
    bzero((char*)&addr, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(RDMA_TEST_PORT);
    butil::fd_guard sockfd(socket(AF_INET, SOCK_STREAM, 0));
    ASSERT_TRUE(sockfd >= 0);
    ASSERT_EQ(0, connect(sockfd, (sockaddr*)&addr, sizeof(sockaddr)));
    SocketUniquePtr s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);

    rdma::RdmaHello msg = MakeValidV3HelloWithEce(0x02c9, 0x1, 0x0);
    std::string packet = MakeV3Packet(msg);
    ASSERT_TRUE(WriteAll(sockfd, packet.data(), packet.size()));

    // Reading the reply in full doubles as the synchronization point.
    rdma::RdmaHello reply;
    ReadServerV3Reply(sockfd, &reply);
    EXPECT_FALSE(reply.has_ece());

    uint32_t flags = butil::HostToNet32(0);
    ASSERT_TRUE(WriteAll(sockfd, &flags, sizeof(flags)));
    ASSERT_RDMA_STATE(rdma::RdmaEndpoint::FALLBACK_TCP, RdmaTransportOf(s));

    sockfd.reset(-1);
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());
    StopServer();
}

// When ECE is enabled but there is no negotiated result (UT skips the real QP
// bring-up, so the server never fills `_outgoing_ece`), the server reply must
// still NOT advertise ECE (FillLocalRdmaHello degrade branch #2 ->
// degrade-safe).
TEST_F(RdmaTest, v3_server_reply_has_no_ece_without_hw_negotiation) {
    EceFlagGuard ece_flag_guard(true);
    StartServer();

    sockaddr_in addr;
    bzero((char*)&addr, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(RDMA_TEST_PORT);
    butil::fd_guard sockfd(socket(AF_INET, SOCK_STREAM, 0));
    ASSERT_TRUE(sockfd >= 0);
    ASSERT_EQ(0, connect(sockfd, (sockaddr*)&addr, sizeof(sockaddr)));
    SocketUniquePtr s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);

    rdma::RdmaHello msg = MakeValidV3HelloWithEce(0x02c9, 0x1, 0x0);
    std::string packet = MakeV3Packet(msg);
    ASSERT_TRUE(WriteAll(sockfd, packet.data(), packet.size()));

    // Reading the reply in full doubles as the synchronization point.
    rdma::RdmaHello reply;
    ReadServerV3Reply(sockfd, &reply);
    EXPECT_FALSE(reply.has_ece());

    uint32_t flags = butil::HostToNet32(0);
    ASSERT_TRUE(WriteAll(sockfd, &flags, sizeof(flags)));
    ASSERT_RDMA_STATE(rdma::RdmaEndpoint::FALLBACK_TCP, RdmaTransportOf(s));

    sockfd.reset(-1);
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());
    StopServer();
}

class ResourceAllocFailGuard {
public:
    explicit ResourceAllocFailGuard(bool v)
        : _saved(rdma::g_fail_resource_alloc_for_test) {
        rdma::g_fail_resource_alloc_for_test = v;
    }

    ~ResourceAllocFailGuard() {
        rdma::g_fail_resource_alloc_for_test = _saved;
    }
private:
    bool _saved;
};

TEST_F(RdmaTest, client_alloc_resource_fail_fallback_tcp) {
    StartServer();
    ResourceAllocFailGuard alloc_fail_guard(true);

    Channel channel;
    ChannelOptions chan_options;
    chan_options.socket_mode = SOCKET_MODE_RDMA;
    chan_options.connect_timeout_ms = 500;
    chan_options.timeout_ms = 500;
    chan_options.max_retry = 0;
    ASSERT_EQ(0, channel.Init(g_ep, &chan_options));

    Controller cntl;
    test::EchoRequest req;
    test::EchoResponse res;
    req.set_message(__FUNCTION__);
    req.set_sleep_us(200000);
    google::protobuf::Closure* done = DoNothing();
    ::test::EchoService::Stub(&channel).Echo(&cntl, &req, &res, done);

    SocketUniquePtr s;
    ASSERT_EQ(0, Socket::Address(cntl._single_server_id, &s));
    ASSERT_RDMA_STATE(rdma::RdmaEndpoint::FALLBACK_TCP, RdmaTransportOf(s));
    ASSERT_EQ(RdmaTransport::RDMA_OFF, RdmaTransportOf(s)->_rdma_state);
    // The socket must not be failed, otherwise it can no longer carry TCP.
    ASSERT_FALSE(s->Failed());

    // The RPC still completes over TCP.
    bthread_id_join(cntl.call_id());
    ASSERT_EQ(0, cntl.ErrorCode()) << cntl.ErrorText();

    StopServer();
}

TEST_F(RdmaTest, server_alloc_resource_fail_fallback_tcp) {
    StartServer();
    ResourceAllocFailGuard alloc_fail_guard(true);

    sockaddr_in addr;
    bzero((char*)&addr, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(RDMA_TEST_PORT);
    butil::fd_guard sockfd(socket(AF_INET, SOCK_STREAM, 0));
    ASSERT_TRUE(sockfd >= 0);
    ASSERT_EQ(0, connect(sockfd, (sockaddr*)&addr, sizeof(sockaddr)));
    SocketUniquePtr s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);
    ASSERT_EQ(rdma::RdmaEndpoint::UNINIT, RdmaTransportOf(s)->_rdma_ep->_state);

    // Send a well-formed v2 hello: the negotiation succeeds
    // but the resource allocation does not.
    rdma::v2_wire::HelloMessage msg{};
    msg.msg_len = rdma::HELLO_V2_MSG_LEN_MIN;
    msg.hello_ver = rdma::HELLO_V2_VERSION;
    msg.impl_ver = rdma::IMPL_V2_VERSION;
    msg.sq_size = 16;
    msg.rq_size = 16;
    msg.block_size = 8192;
    msg.qp_num = 0;
    msg.gid = rdma::GetRdmaGid();

    uint8_t data[rdma::HELLO_V2_MSG_LEN_MIN];
    memcpy(data, "RDMA", 4);
    msg.Serialize(data + 4);
    ASSERT_EQ(rdma::HELLO_V2_MSG_LEN_MIN,
              write(sockfd, data, rdma::HELLO_V2_MSG_LEN_MIN));
    ASSERT_RDMA_STATE(rdma::RdmaEndpoint::S_ACK_WAIT, RdmaTransportOf(s));
    ASSERT_EQ(RdmaTransport::RDMA_OFF, RdmaTransportOf(s)->_rdma_state);
    ASSERT_FALSE(s->Failed());

    // Ack without RDMA so that the server finishes the handshake in TCP mode.
    uint32_t flags = butil::HostToNet32(0);
    ASSERT_EQ(sizeof(flags), write(sockfd, &flags, sizeof(flags)));
    ASSERT_RDMA_STATE(rdma::RdmaEndpoint::FALLBACK_TCP, RdmaTransportOf(s));
    ASSERT_FALSE(s->Failed());

    sockfd.reset(-1);
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());

    StopServer();
}

// Build a valid v3 hello that also carries an MTU value.
rdma::RdmaHello MakeValidV3HelloWithMtu(uint32_t mtu) {
    rdma::RdmaHello msg = MakeValidV3Hello();
    msg.set_mtu(mtu);
    return msg;
}

// A client hello carrying MTU must not break the server handshake:
// the server still parses the hello and advances to S_ACK_WAIT.
TEST_F(RdmaTest, v3_server_accepts_client_hello_with_mtu) {
    StartServer();

    sockaddr_in addr;
    bzero((char*)&addr, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(RDMA_TEST_PORT);
    butil::fd_guard sockfd(socket(AF_INET, SOCK_STREAM, 0));
    ASSERT_TRUE(sockfd >= 0);
    ASSERT_EQ(0, connect(sockfd, (sockaddr*)&addr, sizeof(sockaddr)));
    SocketUniquePtr s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);

    rdma::RdmaHello msg = MakeValidV3HelloWithMtu(IBV_MTU_4096);
    std::string packet = MakeV3Packet(msg);
    ASSERT_EQ((ssize_t)packet.size(),
              write(sockfd, packet.data(), packet.size()));

    ASSERT_RDMA_STATE(rdma::RdmaEndpoint::S_ACK_WAIT, RdmaTransportOf(s));

    rdma::RdmaHello reply;
    ReadServerV3Reply(sockfd, &reply);

    // ACK flags=0 -> clean FALLBACK_TCP so the test ends without hardware.
    uint32_t flags = butil::HostToNet32(0);
    ASSERT_EQ((ssize_t)sizeof(flags), write(sockfd, &flags, sizeof(flags)));
    ASSERT_RDMA_STATE(rdma::RdmaEndpoint::FALLBACK_TCP, RdmaTransportOf(s));

    sockfd.reset(-1);
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());
    StopServer();
}

// The server reply must carry a negotiated MTU when the client advertised one.
// The server computes min(local, client) at the start of BringUpQp (before the
// g_skip_rdma_init early-return), so _outgoing_mtu is set even in UT mode;
// FillLocalRdmaHello then includes it in the reply.
TEST_F(RdmaTest, v3_server_reply_has_negotiated_mtu) {
    StartServer();

    sockaddr_in addr;
    bzero((char*)&addr, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(RDMA_TEST_PORT);
    butil::fd_guard sockfd(socket(AF_INET, SOCK_STREAM, 0));
    ASSERT_TRUE(sockfd >= 0);
    ASSERT_EQ(0, connect(sockfd, (sockaddr*)&addr, sizeof(sockaddr)));
    SocketUniquePtr s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);

    // Advertise a non-default MTU so we can verify negotiation.
    rdma::RdmaHello msg = MakeValidV3HelloWithMtu(IBV_MTU_4096);
    std::string packet = MakeV3Packet(msg);
    ASSERT_EQ((ssize_t)packet.size(),
              write(sockfd, packet.data(), packet.size()));

    rdma::RdmaHello reply;
    ReadServerV3Reply(sockfd, &reply);

    // The server should advertise a negotiated MTU in its reply.
    EXPECT_TRUE(reply.has_mtu());
    // Negotiated MTU = min(local_active_mtu, client_mtu). In UT mode
    // (g_skip_rdma_init=true) GetRdmaActiveMtu() returns the default
    // IBV_MTU_1024, so negotiated = min(1024, 4096) = 1024. With real
    // hardware (FLAGS_rdma_test_enable=true) the local active MTU may be
    // larger (e.g. 4096), so compare against min(local, advertised)
    // instead of a hard-coded value.
    uint32_t expected_mtu = std::min(rdma::GetRdmaActiveMtu(),
                                     static_cast<uint32_t>(IBV_MTU_4096));
    EXPECT_EQ(expected_mtu, reply.mtu());

    uint32_t flags = butil::HostToNet32(0);
    ASSERT_EQ((ssize_t)sizeof(flags), write(sockfd, &flags, sizeof(flags)));

    sockfd.reset(-1);
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());
    StopServer();
}

// When the client does NOT advertise an MTU (e.g., v2 peer or older v3 peer),
// the server must NOT include an MTU in its reply (backward-compatible
// degradation to legacy IBV_MTU_1024 default).
TEST_F(RdmaTest, v3_server_reply_has_no_mtu_without_client_mtu) {
    StartServer();

    sockaddr_in addr;
    bzero((char*)&addr, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(RDMA_TEST_PORT);
    butil::fd_guard sockfd(socket(AF_INET, SOCK_STREAM, 0));
    ASSERT_TRUE(sockfd >= 0);
    ASSERT_EQ(0, connect(sockfd, (sockaddr*)&addr, sizeof(sockaddr)));
    SocketUniquePtr s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);

    // Client hello without MTU field.
    rdma::RdmaHello msg = MakeValidV3Hello();
    std::string packet = MakeV3Packet(msg);
    ASSERT_EQ((ssize_t)packet.size(),
              write(sockfd, packet.data(), packet.size()));

    rdma::RdmaHello reply;
    ReadServerV3Reply(sockfd, &reply);

    // Server must not advertise MTU when client didn't.
    EXPECT_FALSE(reply.has_mtu());

    uint32_t flags = butil::HostToNet32(0);
    ASSERT_EQ((ssize_t)sizeof(flags), write(sockfd, &flags, sizeof(flags)));

    sockfd.reset(-1);
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());
    StopServer();
}

// A client hello with an out-of-range MTU (e.g., 0 or > IBV_MTU_4096) must be
// rejected by ValidRdmaHello. Per the handshake-fallback design, the server
// does NOT close the connection; instead it degrades to TCP fallback: the
// endpoint enters S_ACK_WAIT with RDMA_OFF, the reply carries no MTU, and a
// subsequent ACK-without-RDMA finalizes FALLBACK_TCP.
TEST_F(RdmaTest, v3_server_rejects_invalid_mtu) {
    StartServer();

    sockaddr_in addr;
    bzero((char*)&addr, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(RDMA_TEST_PORT);

    // Test with MTU = 0 (below IBV_MTU_256).
    butil::fd_guard sockfd1(socket(AF_INET, SOCK_STREAM, 0));
    ASSERT_TRUE(sockfd1 >= 0);
    ASSERT_EQ(0, connect(sockfd1, (sockaddr*)&addr, sizeof(sockaddr)));
    SocketUniquePtr s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);

    rdma::RdmaHello msg = MakeValidV3HelloWithMtu(0);
    std::string packet = MakeV3Packet(msg);
    ASSERT_EQ((ssize_t)packet.size(),
              write(sockfd1, packet.data(), packet.size()));

    // The server rejects the hello but falls back to TCP instead of failing.
    s = GetSocketFromServer(0);
    ASSERT_TRUE(s != nullptr);
    ASSERT_RDMA_STATE(rdma::RdmaEndpoint::S_ACK_WAIT, RdmaTransportOf(s));
    ASSERT_EQ(RdmaTransport::RDMA_OFF, RdmaTransportOf(s)->_rdma_state);
    ASSERT_FALSE(s->Failed());

    // The fallback reply must not carry an MTU.
    rdma::RdmaHello reply;
    ReadServerV3Reply(sockfd1, &reply);
    EXPECT_FALSE(reply.has_mtu());

    // Ack without RDMA so the server finalizes FALLBACK_TCP.
    uint32_t flags = butil::HostToNet32(0);
    ASSERT_EQ(sizeof(flags), write(sockfd1, &flags, sizeof(flags)));
    ASSERT_RDMA_STATE(rdma::RdmaEndpoint::FALLBACK_TCP, RdmaTransportOf(s));
    ASSERT_FALSE(s->Failed());

    sockfd1.reset(-1);
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());

    // Test with MTU = 6 (above IBV_MTU_4096).
    butil::fd_guard sockfd2(socket(AF_INET, SOCK_STREAM, 0));
    ASSERT_TRUE(sockfd2 >= 0);
    ASSERT_EQ(0, connect(sockfd2, (sockaddr*)&addr, sizeof(sockaddr)));
    s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);

    msg = MakeValidV3HelloWithMtu(6);
    packet = MakeV3Packet(msg);
    ASSERT_EQ((ssize_t)packet.size(),
              write(sockfd2, packet.data(), packet.size()));

    s = GetSocketFromServer(0);
    ASSERT_TRUE(s != nullptr);
    ASSERT_RDMA_STATE(rdma::RdmaEndpoint::S_ACK_WAIT, RdmaTransportOf(s));
    ASSERT_EQ(RdmaTransport::RDMA_OFF, RdmaTransportOf(s)->_rdma_state);
    ASSERT_FALSE(s->Failed());

    ReadServerV3Reply(sockfd2, &reply);
    EXPECT_FALSE(reply.has_mtu());

    flags = butil::HostToNet32(0);
    ASSERT_EQ(sizeof(flags), write(sockfd2, &flags, sizeof(flags)));
    ASSERT_RDMA_STATE(rdma::RdmaEndpoint::FALLBACK_TCP, RdmaTransportOf(s));
    ASSERT_FALSE(s->Failed());

    sockfd2.reset(-1);
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());

    StopServer();
}

// Verify the client includes its local MTU in the v3 hello.
TEST_F(RdmaTest, v3_client_hello_includes_mtu) {
    butil::fd_guard sockfd(butil::tcp_listen(g_ep));
    EXPECT_TRUE(sockfd >= 0);

    Channel channel;
    ChannelOptions chan_options;
    chan_options.socket_mode = SOCKET_MODE_RDMA;
    chan_options.connect_timeout_ms = 500;
    chan_options.timeout_ms = 500;
    chan_options.max_retry = 0;
    ASSERT_EQ(0, channel.Init(g_ep, &chan_options));

    Controller cntl;
    test::EchoRequest req;
    test::EchoResponse res;
    req.set_message(__FUNCTION__);
    google::protobuf::Closure* done = DoNothing();
    ::test::EchoService::Stub(&channel).Echo(&cntl, &req, &res, done);

    butil::fd_guard acc_fd(accept(sockfd, NULL, NULL));
    ASSERT_TRUE(acc_fd >= 0);

    // Read 4B magic + 4B pb_size + body from the client hello.
    uint8_t hdr[8];
    ASSERT_EQ(8, read(acc_fd, hdr, 8));
    ASSERT_EQ(0, memcmp(hdr, "RDM3", 4));
    uint32_t pb_size = butil::NetToHost32(*reinterpret_cast<uint32_t*>(hdr + 4));
    ASSERT_GT(pb_size, 0u);
    ASSERT_LE(pb_size, 4096u);
    std::string body(pb_size, '\0');
    ASSERT_EQ((ssize_t)pb_size, read(acc_fd, &body[0], pb_size));

    rdma::RdmaHello hello;
    ASSERT_TRUE(hello.ParseFromString(body));

    // The client hello must carry the locally queried active MTU.
    // In UT mode (g_skip_rdma_init=true), OpenDevice is never called so
    // GetRdmaActiveMtu() returns the default IBV_MTU_1024; with real
    // hardware (FLAGS_rdma_test_enable=true) it returns the port's actual
    // active MTU, so compare against it instead of a hard-coded value.
    EXPECT_TRUE(hello.has_mtu());
    EXPECT_EQ(rdma::GetRdmaActiveMtu(), hello.mtu());

    bthread_id_join(cntl.call_id());
}

TEST(RdmaReadHandshakeTest, read_capabilities_require_a_compatible_private_rq) {
    // Hardware runs can reuse these IOBuf blocks for a later SEND.
    if (FLAGS_rdma_test_enable) {
        rdma::GlobalRdmaInitializeOrDie();
    }
    auto hello = MakeValidV3Hello();
    hello.set_qp_num(1);
    hello.set_read_frame_version(1);
    hello.set_responder_read_depth(3);
    hello.set_read_min_size(8192);
    hello.set_max_read_segments(7);
    auto check = [&](bool enabled) {
        butil::IOBuf wire;
        wire.append(MakeV3Packet(hello));
        rdma::RdmaHandshakeServerV3 handshake(nullptr, &wire);
        rdma::ParsedHello result{};
        ASSERT_EQ(rdma::RemoteHelloResult::NEGOTIATED, handshake.ReceiveAndParseRemoteHello(&result));
        EXPECT_TRUE(wire.empty());
        EXPECT_EQ(hello.srq_protocol(), result.srq_protocol);
        EXPECT_EQ(hello.fc_window(), result.fc_window);
        EXPECT_EQ(enabled ? 3u : 0u, result.read_depth);
        EXPECT_EQ(enabled ? 8192u : 0u, result.read_min_size);
        EXPECT_EQ(enabled ? hello.read_max_size() : 0u, result.read_max_size);
        EXPECT_EQ(enabled ? 7u : 0u, result.max_read_segments);
    };
    check(true); // Missing maximum allows only inbound READs from our perspective.
    hello.set_read_max_size(0);
    check(true);
    hello.set_read_max_size(2U << 20);
    check(true);
    hello.clear_read_frame_version();
    check(false);
    hello.set_read_frame_version(rdma::RDMA_READ_FRAME_VERSION + 1);
    check(false);
    hello.set_read_frame_version(rdma::RDMA_READ_FRAME_VERSION);
    hello.clear_read_min_size();
    check(false);
    hello.set_read_min_size(8192);
    hello.clear_max_read_segments();
    check(false);
    hello.set_max_read_segments(7);
    hello.set_responder_read_depth(256);
    check(false);
    hello.set_responder_read_depth(0);
    check(false);

    hello.set_responder_read_depth(3);
    hello.set_rq_size(0);
    hello.set_srq_protocol(1);
    hello.set_fc_window(32);
    check(false);
}

#endif  // BRPC_WITH_RDMA
