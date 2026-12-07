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
#include <atomic>
#include <cstdlib>
#include <memory>
#include <sstream>
#include <vector>
#include <gflags/gflags.h>
#include "bthread/bthread.h"
#include "butil/memory/scope_guard.h"
#include "brpc/parallel_channel.h"
#include "brpc/selective_channel.h"
#include "brpc/rdma/rdma_helper.h"
#include "brpc/rdma/rq_connection.h"
#include "brpc/rdma/srq_worker.h"
#include "rdma_read_test_helper.h"
#include "rdma_test_helper.h"

namespace brpc {
DECLARE_bool(rdma_test_enable);
namespace rdma {
DECLARE_bool(rdma_connect_srq);
DECLARE_bool(rdma_accept_srq);
extern int (*IbvQueryQp)(ibv_qp*, ibv_qp_attr*, ibv_qp_attr_mask, ibv_qp_init_attr*);
extern ibv_mr* (*IbvRegMr)(ibv_pd*, void*, size_t, int);
extern int (*IbvDeregMr)(ibv_mr*);

}  // namespace rdma
}  // namespace brpc

using namespace brpc;
using namespace brpc::rdma_test;

// RPC tests use the same automatic handshake selection as production.
class RdmaRpcTest : public RdmaTest {};

// Rounds, per-round RPC count and attachment sizes shared by the end-to-end
// tests below. One RPC per test leaves everything that only shows up on the
// second message untouched -- buffer reuse, an EOF read racing another writer
// of the same input stream, resource recycling.
static const int E2E_ROUND_NUM = 3;
static const int E2E_RPC_NUM = 32;
static const size_t E2E_ATTACH_SIZE[] = { 0, 4096, 128 * 1024 };

static void ShutdownClientConnection(Controller& cntl) {
    SocketUniquePtr s;
    if (Socket::Address(cntl._single_server_id, &s) == 0) {
        ::shutdown(s->fd(), SHUT_WR);
    }
}

static void SendEchoRpcsInRounds(Channel& channel) {
    for (int round = 0; round < E2E_ROUND_NUM; ++round) {
        for (size_t i = 0; i < arraysize(E2E_ATTACH_SIZE); ++i) {
            ASSERT_EQ(E2E_RPC_NUM,
                      SendEchoRpcs(channel, E2E_RPC_NUM, E2E_ATTACH_SIZE[i]))
                    << "round=" << round
                    << " attach_size=" << E2E_ATTACH_SIZE[i];
        }
    }
}

TEST_F(RdmaRpcTest, rdma_client_to_rdma_server) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Enable RDMA hardware tests with --rdma_test_enable";
    }

    StartServer();

    Channel channel;
    ChannelOptions chan_options;
    chan_options.socket_mode = SOCKET_MODE_RDMA;
    chan_options.connect_timeout_ms = 500;
    chan_options.timeout_ms = 5000;
    chan_options.max_retry = 0;
    ASSERT_EQ(0, channel.Init(g_ep, &chan_options));
    ASSERT_NO_FATAL_FAILURE(SendEchoRpcsInRounds(channel));

    // Check the negotiated v3 data path on both ends of the connection.
    SocketUniquePtr client_socket;
    ASSERT_EQ(0, Socket::Address(channel._server_id, &client_socket));
    SocketUniquePtr server_socket = GetSocketFromServer(0);
    ASSERT_NE(nullptr, server_socket);
    for (Socket* socket : {client_socket.get(), server_socket.get()}) {
        auto* transport = RdmaTransportOf(socket);
        ASSERT_RDMA_STATE(rdma::RdmaEndpoint::ESTABLISHED, transport);
        ASSERT_EQ(RdmaTransport::RDMA_ON, transport->_rdma_state);
        EXPECT_EQ(3, transport->_rdma_ep->_handshake_version);
        const auto& connection = transport->_rdma_ep->_connection;
        ASSERT_TRUE(connection);
        ibv_qp* qp = nullptr;
        rdma::RdmaLocalInfo info;
        connection->GetLocalInfo(&info);
        if (ExpectSrqOnFirstHello() && rdma::FLAGS_rdma_accept_srq) {
            auto srq = std::dynamic_pointer_cast<rdma::SrqConnection>(connection);
            ASSERT_NE(nullptr, srq);
            qp = srq->qp();
            EXPECT_EQ(1u, info.srq_protocol);
            EXPECT_EQ(0u, info.rq_size);
            EXPECT_EQ(static_cast<uint32_t>(rdma::FLAGS_rdma_srq_window),
                      info.fc_window);
        } else {
            auto rq = std::dynamic_pointer_cast<rdma::RqConnection>(connection);
            ASSERT_NE(nullptr, rq);
            qp = rq->_resource->qp;
            EXPECT_EQ(0u, info.srq_protocol);
            EXPECT_GT(info.rq_size, 0u);
            EXPECT_EQ(0u, info.fc_window);
        }
        ibv_qp_attr attr{};
        ibv_qp_init_attr init{};
        ASSERT_EQ(0, rdma::IbvQueryQp(qp, &attr, IBV_QP_PATH_MTU, &init));
        EXPECT_EQ(rdma::GetRdmaActiveMtu(), static_cast<uint32_t>(attr.path_mtu));
    }

    server_socket.reset();
    StopServer();
}

TEST_F(RdmaRpcTest, tcp_client_to_tcp_server) {
    StartServer(false);

    Channel channel;
    ChannelOptions chan_options;
    chan_options.connect_timeout_ms = 500;
    chan_options.timeout_ms = 5000;
    chan_options.max_retry = 0;
    ASSERT_EQ(0, channel.Init(g_ep, &chan_options));
    ASSERT_NO_FATAL_FAILURE(SendEchoRpcsInRounds(channel));

    StopServer();
}

TEST_F(RdmaRpcTest, tcp_client_to_rdma_server) {
    StartServer();

    Channel channel;
    ChannelOptions chan_options;
    chan_options.connect_timeout_ms = 500;
    chan_options.timeout_ms = 5000;
    chan_options.max_retry = 0;
    ASSERT_EQ(0, channel.Init(g_ep, &chan_options));
    ASSERT_NO_FATAL_FAILURE(SendEchoRpcsInRounds(channel));

    StopServer();
}

TEST_F(RdmaRpcTest, rdma_client_to_tcp_server) {
    StartServer(false);

    Channel channel;
    ChannelOptions chan_options;
    chan_options.socket_mode = SOCKET_MODE_RDMA;
    chan_options.connect_timeout_ms = 500;
    chan_options.timeout_ms = 5000;
    chan_options.max_retry = 0;
    ASSERT_EQ(0, channel.Init(g_ep, &chan_options));
    ASSERT_NO_FATAL_FAILURE(SendEchoRpcsInRounds(channel));

    StopServer();
}

TEST_F(RdmaRpcTest, tcp_client_to_rdma_server_short_connection) {
    StartServer();

    Channel channel;
    ChannelOptions chan_options;
    chan_options.connect_timeout_ms = 1000;
    chan_options.timeout_ms = 10000;
    chan_options.max_retry = 0;
    chan_options.connection_type = "short";
    ASSERT_EQ(0, channel.Init(g_ep, &chan_options));
    for (int round = 0; round < 8; ++round) {
        ASSERT_EQ(E2E_RPC_NUM, SendEchoRpcs(channel, E2E_RPC_NUM, 4096))
                << "round=" << round;
    }

    StopServer();
}

// Rounds of connection churn: a race needs attempts, not one well-timed shot.
static const int CHURN_ROUND_NUM = 16;
static const int CHURN_RPC_NUM = 64;
static const size_t CHURN_ATTACH_SIZE = 32 * 1024;

TEST_F(RdmaRpcTest, rdma_server_survives_connection_churn) {
    StartServer();

    ChannelOptions chan_options;
    chan_options.connect_timeout_ms = 1000;
    chan_options.timeout_ms = 3000;
    chan_options.max_retry = 0;
    const int served_before = g_echo_served.load(butil::memory_order_relaxed);
    int succeeded = 0;
    for (int round = 0; round < CHURN_ROUND_NUM; ++round) {
        // A fresh Channel per round so the Socket is dropped from the socket
        // map when the Channel dies, instead of the next round inheriting it.
        Channel channel;
        ASSERT_EQ(0, channel.Init(g_ep, &chan_options));
        // Warm up before cutting. Without this the cut of round 0 lands on a
        // connection that has not finished connecting yet, where fd() is still
        // -1 and shutdown() is a silent no-op.
        ASSERT_EQ(1, SendEchoRpcs(channel, 1, 0)) << "round=" << round;
        succeeded += SendEchoRpcs(channel, CHURN_RPC_NUM, CHURN_ATTACH_SIZE,
                                  ShutdownClientConnection,
                                  round * CHURN_RPC_NUM / CHURN_ROUND_NUM);
        ASSERT_FALSE(HasFailure()) << "round=" << round;
    }

    const int served = g_echo_served.load(butil::memory_order_relaxed) -
                       served_before - CHURN_ROUND_NUM;
    LOG(INFO) << "server served " << served << " of "
              << CHURN_ROUND_NUM * CHURN_RPC_NUM << " requests during the churn, "
              << succeeded << " replies made it back";
    ASSERT_GT(served, 0);

    // The churn must leave the server able to serve a fresh connection, and
    // serve it correctly.
    Channel channel;
    ASSERT_EQ(0, channel.Init(g_ep, &chan_options));
    ASSERT_EQ(CHURN_RPC_NUM, SendEchoRpcs(channel, CHURN_RPC_NUM, CHURN_ATTACH_SIZE));

    StopServer();
}

static const int RPC_NUM = 1024;

void DumpRdmaEndpointInfo(Socket* client, Socket* server) {
    std::cout << std::endl << "client:";
    static_cast<RdmaTransport*>(client->_transport.get())->_rdma_ep->DebugInfo(std::cout);
    std::cout << std::endl << "server:";
    static_cast<RdmaTransport*>(server->_transport.get())->_rdma_ep->DebugInfo(std::cout);
}

TEST_F(RdmaRpcTest, send_rpcs_in_one_qp) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Enable RDMA hardware tests with --rdma_test_enable";
    }

    StartServer();

    Channel channel;
    ChannelOptions chan_options;
    chan_options.socket_mode = SOCKET_MODE_RDMA;
    chan_options.connect_timeout_ms = 500;
    chan_options.timeout_ms = 50000;
    chan_options.max_retry = 0;
    ASSERT_EQ(0, channel.Init(g_ep, &chan_options));
    Controller cntl[RPC_NUM];
    test::EchoRequest req[RPC_NUM];
    test::EchoResponse res[RPC_NUM];

    LOG(INFO) << "send 0 attachment";
    for (int i = 0; i < RPC_NUM; ++i) {
        req[i].set_message(__FUNCTION__);
        google::protobuf::Closure* done = DoNothing();
        ::test::EchoService::Stub(&channel).Echo(&cntl[i], &req[i], &res[i], done);
    }
    for (int i = 0; i < RPC_NUM; ++i) {
        bthread_id_join(cntl[i].call_id());
        if (cntl[i].ErrorCode() == ERPCTIMEDOUT) {
            SocketUniquePtr s;
            ASSERT_EQ(0, Socket::Address(cntl[i]._single_server_id, &s));
            SocketUniquePtr m = GetSocketFromServer(0);
            DumpRdmaEndpointInfo(s.get(), m.get());
        }
        ASSERT_EQ(0, cntl[i].ErrorCode()) << "req[" << i << "]";
    }

    LOG(INFO) << "send 4KB attachment";
    butil::IOBuf attach;
    attach.resize(4096);
    for (int i = 0; i < RPC_NUM; ++i) {
        cntl[i].Reset();
        cntl[i].request_attachment().append(attach);
        google::protobuf::Closure* done = DoNothing();
        ::test::EchoService::Stub(&channel).Echo(&cntl[i], &req[i], &res[i], done);
    }
    for (int i = 0; i < RPC_NUM; ++i) {
        bthread_id_join(cntl[i].call_id());
        if (cntl[i].ErrorCode() == ERPCTIMEDOUT) {
            SocketUniquePtr s;
            ASSERT_EQ(0, Socket::Address(cntl[i]._single_server_id, &s));
            SocketUniquePtr m = GetSocketFromServer(0);
            DumpRdmaEndpointInfo(s.get(), m.get());
        }
        ASSERT_EQ(0, cntl[i].ErrorCode()) << "req[" << i << "]";
    }

    LOG(INFO) << "send 1MB attachment";
    attach.resize(1048576);
    for (int i = 0; i < RPC_NUM; ++i) {
        cntl[i].Reset();
        cntl[i].request_attachment().append(attach);
        google::protobuf::Closure* done = DoNothing();
        ::test::EchoService::Stub(&channel).Echo(&cntl[i], &req[i], &res[i], done);
    }
    for (int i = 0; i < RPC_NUM; ++i) {
        bthread_id_join(cntl[i].call_id());
        if (cntl[i].ErrorCode() == ERPCTIMEDOUT) {
            SocketUniquePtr s;
            ASSERT_EQ(0, Socket::Address(cntl[i]._single_server_id, &s));
            SocketUniquePtr m = GetSocketFromServer(0);
            DumpRdmaEndpointInfo(s.get(), m.get());
        }
        ASSERT_TRUE(0 == cntl[i].ErrorCode() ||
                    EOVERCROWDED == cntl[i].ErrorCode()) << "req[" << i << "] " << berror(cntl[i].ErrorCode());
    }

    SocketUniquePtr s;
    ASSERT_EQ(0, Socket::Address(cntl[0]._single_server_id, &s));
    SocketUniquePtr m = GetSocketFromServer(0);
    DumpRdmaEndpointInfo(s.get(), m.get());

    m.reset();
    StopServer();
}

TEST_F(RdmaRpcTest, send_rpc_in_many_qp) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Enable RDMA hardware tests with --rdma_test_enable";
    }

    butil::ip_t ip;
    ASSERT_EQ(0, butil::str2ip(g_ip.c_str(), &ip));

    Server server[100];
    MyEchoService svc[100];
    int num = 100;
    butil::EndPoint server_eps[100];
    for (int i = 0; i < num; ++i) {
        ServerOptions options;
        options.socket_mode = SOCKET_MODE_RDMA;
        options.idle_timeout_sec = 1;
        options.max_concurrency = 0;
        options.internal_port = -1;
        server[i].AddService(&svc[i], SERVER_DOESNT_OWN_SERVICE);
        ASSERT_EQ(0, server[i].Start(0, &options));
        server_eps[i] = butil::EndPoint(ip, server[i].listen_address().port);
    }

    int port = 0;
    butil::IOBuf attach;
    attach.resize(4096);
    ChannelOptions chan_options;
    chan_options.socket_mode = SOCKET_MODE_RDMA;
    chan_options.connect_timeout_ms = 500;
    chan_options.timeout_ms = 100000;
    chan_options.max_retry = 0;
    Channel channel[RPC_NUM];
    Server* svr[RPC_NUM];
    Controller cntl[RPC_NUM];
    test::EchoRequest req[RPC_NUM];
    test::EchoResponse res[RPC_NUM];
    for (int i = 0; i < RPC_NUM; ++i) {
        svr[i] = &server[i % num];
        ASSERT_EQ(0, channel[i].Init(server_eps[(port++) % num], &chan_options));
        req[i].set_message(__FUNCTION__);
        cntl[i].request_attachment().append(attach);
        google::protobuf::Closure* done = DoNothing();
        ::test::EchoService::Stub(&channel[i]).Echo(&cntl[i], &req[i], &res[i], done);
    }
    for (int i = 0; i < RPC_NUM; ++i) {
        bthread_id_join(cntl[i].call_id());
        if (cntl[i].ErrorCode() == ERPCTIMEDOUT) {
            SocketUniquePtr s;
            EXPECT_EQ(0, Socket::Address(cntl[i]._single_server_id, &s));
            if (s && svr[i] && svr[i]->_am) {
                std::vector<SocketId> sids;
                svr[i]->_am->ListConnections(&sids);
                for (size_t j = 0; j < sids.size(); ++j) {
                    SocketUniquePtr m;
                    if (Socket::AddressFailedAsWell(sids[j], &m) == 0) {
                        DumpRdmaEndpointInfo(s.get(), m.get());
                    }
                }
            }
        }
        EXPECT_EQ(0, cntl[i].ErrorCode()) << "req[" << i << "]";
    }

    for (int i = 0; i < num; ++i) {
        server[i].Stop(0);
        server[i].Join();
    }
}

TEST_F(RdmaRpcTest, send_rpcs_as_pooled_connection) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Enable RDMA hardware tests with --rdma_test_enable";
    }

    StartServer();

    Channel channel;
    ChannelOptions chan_options;
    chan_options.socket_mode = SOCKET_MODE_RDMA;
    chan_options.connect_timeout_ms = 30000;  // it may very slow
    chan_options.timeout_ms = 30000;
    chan_options.max_retry = 0;
    chan_options.connection_type = "pooled";
    ASSERT_EQ(0, channel.Init(g_ep, &chan_options));
    Controller cntl[RPC_NUM];
    test::EchoRequest req[RPC_NUM];
    test::EchoResponse res[RPC_NUM];

    butil::IOBuf attach;
    attach.resize(4096);
    for (int i = 0; i < RPC_NUM; ++i) {
        req[i].set_message(__FUNCTION__);
        cntl[i].request_attachment().append(attach);
        google::protobuf::Closure* done = DoNothing();
        ::test::EchoService::Stub(&channel).Echo(&cntl[i], &req[i], &res[i], done);
    }
    for (int i = 0; i < RPC_NUM; ++i) {
        bthread_id_join(cntl[i].call_id());
        if (cntl[i].ErrorCode() == ERPCTIMEDOUT) {
            SocketUniquePtr s;
            ASSERT_EQ(0, Socket::Address(cntl[i]._single_server_id, &s));
            SocketUniquePtr m = GetSocketFromServer(0);
            DumpRdmaEndpointInfo(s.get(), m.get());
        }
        ASSERT_EQ(0, cntl[i].ErrorCode()) << "req[" << i << "]";
    }

    StopServer();
}

TEST_F(RdmaRpcTest, send_rpcs_as_short_connection) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Enable RDMA hardware tests with --rdma_test_enable";
    }

    StartServer();

    Channel channel;
    ChannelOptions chan_options;
    chan_options.socket_mode = SOCKET_MODE_RDMA;
    chan_options.connect_timeout_ms = 30000;  // it may very slow
    chan_options.timeout_ms = 30000;
    chan_options.max_retry = 0;
    chan_options.connection_type = "short";
    ASSERT_EQ(0, channel.Init(g_ep, &chan_options));
    Controller cntl[RPC_NUM];
    test::EchoRequest req[RPC_NUM];
    test::EchoResponse res[RPC_NUM];

    butil::IOBuf attach;
    attach.resize(4096);
    for (int i = 0; i < RPC_NUM; ++i) {
        req[i].set_message(__FUNCTION__);
        cntl[i].request_attachment().append(attach);
        google::protobuf::Closure* done = DoNothing();
        ::test::EchoService::Stub(&channel).Echo(&cntl[i], &req[i], &res[i], done);
    }
    for (int i = 0; i < RPC_NUM; ++i) {
        bthread_id_join(cntl[i].call_id());
        if (cntl[i].ErrorCode() == ERPCTIMEDOUT) {
            SocketUniquePtr s;
            ASSERT_EQ(0, Socket::Address(cntl[i]._single_server_id, &s));
            SocketUniquePtr m = GetSocketFromServer(0);
            DumpRdmaEndpointInfo(s.get(), m.get());
        }
        ASSERT_EQ(0, cntl[i].ErrorCode()) << "req[" << i << "]";
    }

    StopServer();
}

TEST_F(RdmaRpcTest, server_stop_during_rpc) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Enable RDMA hardware tests with --rdma_test_enable";
    }

    StartServer();

    Channel channel;
    ChannelOptions chan_options;
    chan_options.socket_mode = SOCKET_MODE_RDMA;
    chan_options.connect_timeout_ms = 500;
    chan_options.timeout_ms = 3000;
    chan_options.max_retry = 0;
    ASSERT_EQ(0, channel.Init(g_ep, &chan_options));
    Controller cntl[RPC_NUM];
    test::EchoRequest req[RPC_NUM];
    test::EchoResponse res[RPC_NUM];

    butil::IOBuf attach;
    attach.resize(4096);
    for (int i = 0; i < RPC_NUM; ++i) {
        req[i].set_message(__FUNCTION__);
        cntl[i].request_attachment().append(attach);
        google::protobuf::Closure* done = DoNothing();
        ::test::EchoService::Stub(&channel).Echo(&cntl[i], &req[i], &res[i], done);
    }

    for (int i = 0; i < RPC_NUM; ++i) {
        bthread_id_join(cntl[i].call_id());
        if (i == 0) StopServer();
        int error_code = cntl[i].ErrorCode();
        ASSERT_TRUE(error_code == 0 ||
                    error_code == EEOF ||
                    error_code == ELOGOFF ||
                    error_code == EHOSTDOWN) << "req[" << i << "]: " << error_code;
    }
}

TEST_F(RdmaRpcTest, server_close_during_rpc) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Enable RDMA hardware tests with --rdma_test_enable";
    }

    StartServer();

    Channel channel;
    ChannelOptions chan_options;
    chan_options.socket_mode = SOCKET_MODE_RDMA;
    chan_options.connect_timeout_ms = 500;
    chan_options.timeout_ms = 3000;
    chan_options.max_retry = 0;
    ASSERT_EQ(0, channel.Init(g_ep, &chan_options));
    Controller cntl[RPC_NUM];
    test::EchoRequest req[RPC_NUM];
    test::EchoResponse res[RPC_NUM];

    butil::IOBuf attach;
    attach.resize(4096);
    for (int i = 0; i < RPC_NUM; ++i) {
        req[i].set_message(__FUNCTION__);
        cntl[i].request_attachment().append(attach);
        if (i == RPC_NUM / 2) {
            req[i].set_close_fd(true);
        }
        google::protobuf::Closure* done = DoNothing();
        ::test::EchoService::Stub(&channel).Echo(&cntl[i], &req[i], &res[i], done);
    }

    for (int i = 0; i < RPC_NUM; ++i) {
        bthread_id_join(cntl[i].call_id());
        int error_code = cntl[i].ErrorCode();
        ASSERT_TRUE(error_code == 0 ||
                    error_code == EEOF ||
                    error_code == EFAILEDSOCKET ||
                    error_code == EHOSTDOWN) << "req[" << i << "]: " << error_code;
    }

    StopServer();
}

TEST_F(RdmaRpcTest, client_close_during_rpc) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Enable RDMA hardware tests with --rdma_test_enable";
    }

    StartServer();

    Channel channel;
    ChannelOptions chan_options;
    chan_options.socket_mode = SOCKET_MODE_RDMA;
    chan_options.connect_timeout_ms = 500;
    chan_options.timeout_ms = 3000;
    chan_options.max_retry = 0;
    ASSERT_EQ(0, channel.Init(g_ep, &chan_options));
    Controller cntl[RPC_NUM];
    test::EchoRequest req[RPC_NUM];
    test::EchoResponse res[RPC_NUM];

    butil::IOBuf attach;
    attach.resize(4096);
    for (int i = 0; i < RPC_NUM; ++i) {
        req[i].set_message(__FUNCTION__);
        cntl[i].request_attachment().append(attach);
        google::protobuf::Closure* done = DoNothing();
        ::test::EchoService::Stub(&channel).Echo(&cntl[i], &req[i], &res[i], done);
    }

    cntl[0].CloseConnection("Close connection");

    for (int i = 0; i < RPC_NUM; ++i) {
        bthread_id_join(cntl[i].call_id());
        int error_code = cntl[i].ErrorCode();
        ASSERT_TRUE(error_code == 0 ||
                    error_code == ECLOSE ||
                    error_code == EHOSTDOWN) << "req[" << i << "]: " << error_code;
    }

    StopServer();
}

TEST_F(RdmaRpcTest, rdma_client_close_during_rpc_repeatedly) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Enable RDMA hardware tests with --rdma_test_enable";
    }

    StartServer();

    ChannelOptions chan_options;
    chan_options.socket_mode = SOCKET_MODE_RDMA;
    chan_options.connect_timeout_ms = 1000;
    chan_options.timeout_ms = 3000;
    chan_options.max_retry = 0;
    const int served_before = g_echo_served.load(butil::memory_order_relaxed);
    int succeeded = 0;
    for (int round = 0; round < CHURN_ROUND_NUM; ++round) {
        Channel channel;
        ASSERT_EQ(0, channel.Init(g_ep, &chan_options));
        // Warm up so the cut lands on an established RDMA connection.
        ASSERT_EQ(1, SendEchoRpcs(channel, 1, 0)) << "round=" << round;
        const int before_round = g_echo_served.load(butil::memory_order_relaxed);
        auto cut = [round, before_round](Controller& cntl) {
            // Earlier rounds race freely with receive/parse. In the final
            // round also cover a cut after the peer has processed data. CPU
            // contention must not decide whether this case is exercised.
            if (round == CHURN_ROUND_NUM - 1) {
                EXPECT_TRUE(WaitUntil([before_round] {
                    return g_echo_served.load(butil::memory_order_relaxed) >
                        before_round;
                }));
            }
            ShutdownClientConnection(cntl);
        };
        succeeded += SendEchoRpcs(channel, CHURN_RPC_NUM, CHURN_ATTACH_SIZE,
                                  cut,
                                  round * CHURN_RPC_NUM / CHURN_ROUND_NUM);
        ASSERT_FALSE(HasFailure()) << "round=" << round;
    }


    const int served = g_echo_served.load(butil::memory_order_relaxed) -
                       served_before - CHURN_ROUND_NUM;
    LOG(INFO) << "server served " << served << " of "
              << CHURN_ROUND_NUM * CHURN_RPC_NUM << " requests during the churn, "
              << succeeded << " replies made it back";
    ASSERT_GT(served, 0);

    Channel channel;
    ASSERT_EQ(0, channel.Init(g_ep, &chan_options));
    ASSERT_EQ(CHURN_RPC_NUM, SendEchoRpcs(channel, CHURN_RPC_NUM, CHURN_ATTACH_SIZE));

    StopServer();
}

TEST_F(RdmaRpcTest, private_rq_verbs_error_handling) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Enable RDMA hardware tests with --rdma_test_enable";
    }

    // An untracked WR is valid only for this private-RQ error test. SRQ tests
    // inject the status of a tracked CQE in
    // `RdmaSrqPostTest.connection_errors_do_not_block_shared_worker`, which also
    // checks that the shared worker survives the connection-local error.
    GFLAGS_NAMESPACE::FlagSaver flags;
    rdma::FLAGS_rdma_connect_srq = false;
    StartServer();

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
    // The QP below only exists once the handshake is over.
    ASSERT_RDMA_STATE(rdma::RdmaEndpoint::ESTABLISHED, RdmaTransportOf(s));
    ibv_send_wr wr;
    memset(&wr, 0, sizeof(wr));
    ibv_sge sge;
    void* buf = malloc(8192);
    sge.addr = (uint64_t)buf;
    sge.length = 8192;
    sge.lkey = 1;  // incorrect lkey
    wr.sg_list = &sge;
    wr.num_sge = 1;
    ibv_send_wr* bad = nullptr;
    auto rdma_transport = RdmaTransportOf(s);
    auto connection = rdma_transport->_rdma_ep->_connection;
    auto rq = std::dynamic_pointer_cast<rdma::RqConnection>(connection);
    ASSERT_TRUE(rq);
    ibv_post_send(rq->_resource->qp, &wr, &bad);
    bthread_id_join(cntl.call_id());
    ASSERT_EQ(ERDMA, cntl.ErrorCode());
    free(buf);

    StopServer();
}

TEST_F(RdmaRpcTest, rdma_use_parallel_channel) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Enable RDMA hardware tests with --rdma_test_enable";
    }

    StartServer();

    const size_t NCHANS = 8;
    Channel subchans[NCHANS];
    ParallelChannel channel;
    ChannelOptions opts;
    opts.socket_mode = SOCKET_MODE_RDMA;
    for (size_t i = 0; i < NCHANS; ++i) {
        ASSERT_EQ(0, subchans[i].Init(_naming_url.c_str(), "rR", &opts));
        ASSERT_EQ(0, channel.AddChannel(
                    &subchans[i], DOESNT_OWN_CHANNEL,
                    nullptr, nullptr));
    }
    ASSERT_EQ(0, channel.Init(nullptr));

    Controller cntl;
    test::EchoRequest req;
    test::EchoResponse res;
    req.set_message(__FUNCTION__);
    ::test::EchoService::Stub(&channel).Echo(&cntl, &req, &res, nullptr);

    ASSERT_EQ(0, cntl.ErrorCode());
    ASSERT_EQ(NCHANS, (size_t)cntl.sub_count());

    StopServer();
}

TEST_F(RdmaRpcTest, rdma_use_selective_channel) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Enable RDMA hardware tests with --rdma_test_enable";
    }

    StartServer();

    const size_t NCHANS = 8;
    SelectiveChannel channel;
    ChannelOptions opts;
    opts.socket_mode = SOCKET_MODE_RDMA;
    ASSERT_EQ(0, channel.Init("rr", &opts));
    for (size_t i = 0; i < NCHANS; ++i) {
        Channel* subchan = new Channel;
        ASSERT_EQ(0, subchan->Init(_naming_url.c_str(), "rR", &opts));
        ASSERT_EQ(0, channel.AddChannel(subchan, nullptr));
    }

    Controller cntl;
    test::EchoRequest req;
    test::EchoResponse res;
    req.set_message(__FUNCTION__);
    ::test::EchoService::Stub(&channel).Echo(&cntl, &req, &res, nullptr);

    ASSERT_EQ(0, cntl.ErrorCode()) << cntl.ErrorText();
    ASSERT_EQ(1, cntl.sub_count());

    StopServer();
}

TEST(RdmaHostMemoryTest, registration_rejects_invalid_range) {
    auto expect_error = [](void* data, size_t len, int expected) {
        int error = 0;
        auto keys = rdma::RegisterMemoryForRdma(data, len, &error);
        EXPECT_EQ(expected, error);
        EXPECT_EQ(0u, keys.lkey);
        EXPECT_EQ(0u, keys.rkey);
    };
    char data = 0;
    auto keys = rdma::RegisterMemoryForRdma(&data, sizeof(data), nullptr);
    EXPECT_EQ(EINVAL, errno);
    EXPECT_EQ(0u, keys.lkey);
    EXPECT_EQ(0u, keys.rkey);
    expect_error(&data, 0, EINVAL);
    expect_error(nullptr, 1, EINVAL);
    expect_error(reinterpret_cast<void*>(UINTPTR_MAX), 2, EINVAL);
    if (!FLAGS_rdma_test_enable) {
        expect_error(&data, 1, ENODEV);
    }
}

TEST(RdmaHostMemoryTest, pool_blocks_store_region_keys) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Enable RDMA hardware tests with --rdma_test_enable";
    }
    rdma::GlobalRdmaInitializeOrDie();
    butil::IOBuf buf;
    // A dedicated block is allocated after RDMA initialization even if the
    // calling thread cached a TLS block before initialization.
    butil::IOBufAsZeroCopyOutputStream stream(&buf, rdma::GetRdmaBlockSize());
    void* data = nullptr;
    int size = 0;
    ASSERT_TRUE(stream.Next(&data, &size));
    ASSERT_GT(size, 0);
    auto block = buf._front_ref().block;
    butil::IOBuf::MemoryRegistration::Rdma keys = {};
    bool allow_read = rdma::RqConnection::CanNegotiateRead();
    uint16_t flags = rdma::GetRegionKeyFlags(data, size, &keys);
    ASSERT_TRUE(flags & butil::IOBUF_BLOCK_FLAGS_LKEY);
    EXPECT_EQ(allow_read, (flags & butil::IOBUF_BLOCK_FLAGS_RKEY) != 0);
    ASSERT_NE(nullptr, block->ext());
    EXPECT_EQ(keys.lkey, block->ext()->rdma.lkey);
    EXPECT_EQ(keys.rkey, block->ext()->rdma.rkey);
    EXPECT_EQ(rdma::GetRdmaBlockSize() - sizeof(*block), static_cast<size_t>(size));
    EXPECT_NE(0, block->flags & butil::IOBUF_BLOCK_FLAGS_LKEY);
    EXPECT_NE(0, block->flags & butil::IOBUF_BLOCK_FLAGS_RDMA_POOL);
    EXPECT_EQ(allow_read, (block->flags & butil::IOBUF_BLOCK_FLAGS_RKEY) != 0);
    butil::IOBuf slice;
    ASSERT_EQ(10u, buf.append_to(&slice, 10, 1));
    butil::StringPiece bytes;
    uint32_t rkey;
    ASSERT_EQ(allow_read, slice.backing_block_with_rkey(0, &bytes, &rkey));
    if (allow_read) {
        EXPECT_EQ(static_cast<char*>(data) + 1, bytes.data());
        EXPECT_EQ(10u, bytes.size());
        EXPECT_EQ(keys.rkey, rkey);
    }
}

TEST(RdmaHostMemoryTest, registration_overloads_share_base_address) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Enable RDMA hardware tests with --rdma_test_enable";
    }
    rdma::GlobalRdmaInitializeOrDie();
    char data[] = "registered memory";
    int error = 0;
    {
        auto lkey = rdma::RegisterMemoryForRdma(data, sizeof(data));
        ASSERT_NE(0u, lkey);
        BRPC_SCOPE_EXIT { rdma::DeregisterMemoryForRdma(data); };
        auto keys = rdma::RegisterMemoryForRdma(data, sizeof(data), &error);
        EXPECT_EQ(EEXIST, error);
        EXPECT_EQ(0u, keys.lkey);
        EXPECT_EQ(0u, keys.rkey);
        EXPECT_EQ(lkey, rdma::GetLKey(data));
    }
    auto keys = rdma::RegisterMemoryForRdma(data, sizeof(data), &error);
    ASSERT_EQ(0, error);
    BRPC_SCOPE_EXIT { rdma::DeregisterMemoryForRdma(data); };
    EXPECT_EQ(0u, rdma::RegisterMemoryForRdma(data, sizeof(data)));
    EXPECT_EQ(EEXIST, errno);
    EXPECT_EQ(keys.lkey, rdma::GetLKey(data));
}

TEST(RdmaHostMemoryTest, zero_lkey_is_usable_only_with_explicit_registration_status) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Requires an initialized RDMA registry";
    }
    rdma::GlobalRdmaInitializeOrDie();
    static ibv_mr target_mr{};
    static auto reg = rdma::IbvRegMr;
    static auto dereg = rdma::IbvDeregMr;
    static thread_local bool mock_target{false};
    static thread_local int expected_access;
    static bool busy_once{false};
    mock_target = true;
    expected_access = IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_READ;
    BRPC_SCOPE_EXIT {
        rdma::IbvRegMr = reg;
        rdma::IbvDeregMr = dereg;
        mock_target = false;
    };
    rdma::IbvRegMr = [](ibv_pd* pd, void* buf, size_t len, int access) {
        if (!mock_target) {
            return reg(pd, buf, len, access);
        }
        EXPECT_EQ(expected_access, access & ~IBV_ACCESS_RELAXED_ORDERING);
        target_mr.addr = buf;
        return &target_mr;
    };
    rdma::IbvDeregMr = [](ibv_mr* mr) {
        if (mr != &target_mr) {
            return dereg(mr);
        }
        if (busy_once) {
            busy_once = false;
            return EBUSY;
        }
        target_mr.addr = nullptr;
        return 0;
    };
    rdma::ReadTargetPoolOptions options;
    options.arena_count = 1;
    options.arena_size = options.page_size;
    std::shared_ptr<rdma::BuddyReadTargetAllocator> allocator;
    ASSERT_EQ(0, rdma::BuddyReadTargetAllocator::Create(options, &allocator));
    rdma::ReadTarget target;
    ASSERT_EQ(0, allocator->Allocate(1, 0).Take(&target));
    ASSERT_EQ(1u, target.backing_block_num());
    EXPECT_EQ(target_mr.addr, target.SegmentAt(0).data);
    EXPECT_EQ(0u, target.SegmentAt(0).lkey);
    EXPECT_NE(0, target._front_ref().block->flags & butil::IOBUF_BLOCK_FLAGS_LKEY);
    target.clear();
    allocator.reset();
    EXPECT_EQ(nullptr, target_mr.addr);

    // The legacy caller may free its buffer as soon as registration returns zero.
    char legacy{};
    expected_access = IBV_ACCESS_LOCAL_WRITE;
    busy_once = true;
    EXPECT_EQ(0u, rdma::RegisterMemoryForRdma(&legacy, sizeof(legacy)));
    EXPECT_EQ(EINVAL, errno);
    EXPECT_EQ(nullptr, target_mr.addr);
    EXPECT_EQ(ENOENT, rdma::TryDeregisterMemoryForRdma(&legacy));
}

TEST(RdmaHostMemoryTest, failed_deregistration_retains_registration_for_retry) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Enable RDMA hardware tests with --rdma_test_enable";
    }
    rdma::GlobalRdmaInitializeOrDie();
    struct Storage {
        char data[4096]{};
        std::atomic<int> returns{0};
        bthread::CountdownEvent released;
    };
    auto storage = std::make_shared<Storage>();
    void* base = storage->data;
    int error;
    auto keys = rdma::RegisterMemoryForRdma(base, sizeof(storage->data), &error);
    ASSERT_EQ(0, error);
    static std::atomic<void*> busy{nullptr};
    static auto deregister = rdma::IbvDeregMr;
    busy = base;
    BRPC_SCOPE_EXIT { busy = nullptr; rdma::IbvDeregMr = deregister; };
    rdma::IbvDeregMr = [](ibv_mr* mr) { return mr->addr == busy.load() ? EBUSY : deregister(mr); };

    EXPECT_EQ(EBUSY, rdma::TryDeregisterMemoryForRdma(base));
    EXPECT_EQ(keys.lkey, rdma::GetLKey(base));
    rdma::ReleaseRegisteredMemory(base, [storage](void* p) {
        EXPECT_EQ(static_cast<void*>(storage->data), p);
        EXPECT_EQ(0u, rdma::GetLKey(p));
        EXPECT_EQ(0, storage->returns.fetch_add(1));
        storage->released.signal();
    });
    rdma::RegisterMemoryForRdma(base, sizeof(storage->data), &error);
    EXPECT_EQ(EEXIST, error);
    EXPECT_EQ(0, storage->returns.load());
    busy = nullptr;
    ASSERT_EQ(0, storage->released.timed_wait(butil::seconds_from_now(3)));
    EXPECT_EQ(ENOENT, rdma::TryDeregisterMemoryForRdma(base));
    // The allocator may now safely reuse the same base address.
    rdma::RegisterMemoryForRdma(base, sizeof(storage->data), &error);
    ASSERT_EQ(0, error);
    rdma::ReleaseRegisteredMemory(base, [storage](void*) { ++storage->returns; });
    EXPECT_EQ(2, storage->returns.load());
}

TEST(RdmaHostMemoryTest, registered_sources_and_targets_can_retire_after_rdma_shutdown) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Requires an initialized RDMA registry";
    }
#ifdef GTEST_FLAG_SET
    GTEST_FLAG_SET(death_test_style, "threadsafe");
#else
    ::testing::GTEST_FLAG(death_test_style) = "threadsafe";
#endif
    ASSERT_EXIT({
        static char target;
        static char source;
        // This callback runs after the RDMA shutdown handler.
        ASSERT_EQ(0, std::atexit([] {
            if (rdma::IsRdmaAvailable() || rdma::TryDeregisterMemoryForRdma(&target) != 0) {
                _exit(1);
            }
            rdma::ReleaseRegisteredMemory(&source, [](void* p) { _exit(p == &source ? 0 : 1); });
            _exit(1);
        }));
        rdma::GlobalRdmaInitializeOrDie();
        for (char* data : {&target, &source}) {
            int error;
            rdma::RegisterMemoryForRdma(data, 1, &error);
            ASSERT_EQ(0, error);
        }
        std::exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST_F(RdmaRpcTest, send_registered_host_slice) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Enable RDMA hardware tests with --rdma_test_enable";
    }
    std::shared_ptr<void> region;
    {
        StartServer();
        BRPC_SCOPE_EXIT { StopServer(); };
        Channel channel;
        ChannelOptions options;
        options.socket_mode = SOCKET_MODE_RDMA;
        options.timeout_ms = 5000;
        options.max_retry = 0;
        ASSERT_EQ(0, channel.Init(g_ep, &options));

        std::string bytes(8192, '\0');
        for (size_t i = 0; i < bytes.size(); ++i) {
            bytes[i] = static_cast<char>(i % 251);
        }
        std::unique_ptr<void, decltype(&free)> data(malloc(bytes.size()), free);
        ASSERT_NE(nullptr, data.get());
        memcpy(data.get(), bytes.data(), bytes.size());
        int error = 0;
        auto keys = rdma::RegisterMemoryForRdma(data.get(), bytes.size(), &error);
        ASSERT_EQ(0, error);
        region.reset(data.release(), [](void* base) {
            rdma::ReleaseRegisteredMemory(base, free);
        });
        auto base = static_cast<char*>(region.get());
        Controller cntl;
        auto& attachment = cntl.request_attachment();
        ASSERT_EQ(0, attachment.append_user_data_with_rdma_keys(
            base + 17, 3000, [region](void*) {}, keys));
        ASSERT_EQ(0, attachment.append_user_data_with_rdma_keys(
            base + 4096, 4000, [region](void*) {}, keys));
        EXPECT_EQ(3, region.use_count());
        test::EchoRequest req;
        test::EchoResponse res;
        req.set_message("registered host slice");
        test::EchoService::Stub(&channel).Echo(&cntl, &req, &res, nullptr);
        ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
        EXPECT_EQ(bytes.substr(17, 3000) + bytes.substr(4096, 4000),
                  cntl.response_attachment().to_string());
        SocketUniquePtr socket = WaitForServerSocket();
        ASSERT_NE(nullptr, socket);
        ASSERT_RDMA_STATE(rdma::RdmaEndpoint::ESTABLISHED, RdmaTransportOf(socket));
    }
    // The two user blocks must be returned before the region deregisters.
    EXPECT_TRUE(WaitUntil([&] { return region.use_count() == 1; }));
}

TEST_F(RdmaRpcTest, remote_read_protection_error_skips_service_and_releases_source) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Enable RDMA hardware tests with --rdma_test_enable";
    }
    GFLAGS_NAMESPACE::FlagSaver restore_flags;
    rdma::FLAGS_rdma_read_min_size = 64 * 1024;
    GFLAGS_NAMESPACE::SetCommandLineOption("rdma_read_pool_initial_mb", "2");
    rdma::GlobalRdmaInitializeOrDie();
    ServerOptions server_opts;
    server_opts.socket_mode = SOCKET_MODE_RDMA;
    server_opts.enabled_protocols = "baidu_std";
    ASSERT_EQ(0, _server.Start(0, &server_opts));
    BRPC_SCOPE_EXIT { StopServer(); };
    ChannelOptions channel_opts;
    channel_opts.socket_mode = SOCKET_MODE_RDMA;
    channel_opts.timeout_ms = 5000;
    channel_opts.max_retry = 0;
    Channel channel;
    ASSERT_EQ(0, channel.Init(_server.listen_address(), &channel_opts));
    ASSERT_EQ(1, SendEchoRpcs(channel, 1, 0));
    SocketUniquePtr server_socket = WaitForServerSocket();
    ASSERT_NE(nullptr, server_socket);
    rdma::RdmaLocalInfo info;
    RdmaTransportOf(server_socket)->GetRdmaEp()->GetLocalInfo(&info);
    if (info.read_depth == 0) {
        GTEST_SKIP() << "The QP did not negotiate remote READ";
    }
    int before = g_echo_served.load(butil::memory_order_relaxed);
    std::weak_ptr<void> source_lifetime;
    {
        // The posted descriptor contains this real MR's address and rkey.
        // Its access permission deterministically rejects the incoming READ.
        size_t bytes = 256 * 1024;
        std::unique_ptr<void, decltype(&free)> source(malloc(bytes), free);
        ASSERT_NE(nullptr, source);
        ibv_mr* mr = rdma::IbvRegMr(rdma::GetRdmaPd(), source.get(), bytes, IBV_ACCESS_LOCAL_WRITE);
        ASSERT_NE(nullptr, mr);
        auto owner = std::shared_ptr<void>(source.release(), [mr](void* p) {
            EXPECT_EQ(0, rdma::IbvDeregMr(mr));
            free(p);
        });
        source_lifetime = owner;
        Controller cntl;
        auto& attachment = cntl.request_attachment();
        ASSERT_EQ(0, attachment.append_user_data_with_rdma_keys(
            owner.get(), bytes, [owner](void*) {}, {mr->lkey, mr->rkey}));
        test::EchoRequest req;
        test::EchoResponse res;
        req.set_message("remote READ with local-only MR");
        test::EchoService::Stub(&channel).Echo(&cntl, &req, &res, DoNothing());
        std::string error;
        EXPECT_TRUE(WaitUntil([&] {
            BAIDU_SCOPED_LOCK(server_socket->_id_wait_list_mutex);
            error = server_socket->_error_text;
            return server_socket->_error_code == ERDMA;
        })) << error;
        EXPECT_NE(std::string::npos, error.find("RDMA completion error(" +
                  std::to_string(IBV_WC_REM_ACCESS_ERR) + ")")) << error;
        server_socket.reset();
        bthread_id_join(cntl.call_id());
        EXPECT_TRUE(cntl.Failed());
        EXPECT_NE(ERPCTIMEDOUT, cntl.ErrorCode());
    }
    EXPECT_EQ(before, g_echo_served.load(butil::memory_order_relaxed));
    EXPECT_TRUE(WaitUntil([&] { return source_lifetime.expired(); }));
}

TEST_F(RdmaRpcTest, send_slices_after_manual_registration) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Enable RDMA hardware tests with --rdma_test_enable";
    }
    StartServer();
    BRPC_SCOPE_EXIT { StopServer(); };
    struct Region {
        char data[128];
        uint32_t lkey{0};
    };
    auto region = std::shared_ptr<Region>(new Region, [](Region* r) {
        if (r->lkey != 0) {
            rdma::ReleaseRegisteredMemory(r->data, [r](void*) { delete r; });
        } else {
            delete r;
        }
    });
    for (size_t i = 0; i < sizeof(region->data); ++i) {
        region->data[i] = static_cast<char>(i);
    }
    auto keep_alive = [region](void*) {};
    butil::IOBuf first;
    ASSERT_EQ(0, first.append_user_data(region->data, sizeof(region->data), keep_alive));
    region->lkey = rdma::RegisterMemoryForRdma(region->data, sizeof(region->data));
    ASSERT_NE(0u, region->lkey);
    butil::IOBuf second;
    ASSERT_EQ(0, second.append_user_data(region->data, sizeof(region->data), keep_alive));
    ASSERT_NE(first._front_ref().block, second._front_ref().block);
    EXPECT_EQ(0u, rdma::RegisterMemoryForRdma(region->data, sizeof(region->data)));
    EXPECT_EQ(EEXIST, errno);
    butil::IOBuf attachment;
    ASSERT_EQ(19u, first.append_to(&attachment, 19, 7));
    ASSERT_EQ(31u, second.append_to(&attachment, 31, 23));
    auto expected = std::string(region->data + 7, 19) + std::string(region->data + 23, 31);

    // A user-wrapped pool subrange can also be sent without supplying an lkey.
    std::shared_ptr<void> pool(rdma::AllocBlock(1024), rdma::DeallocBlock);
    ASSERT_NE(nullptr, pool.get());
    auto subrange = static_cast<char*>(pool.get()) + 1;
    memset(subrange, 'p', 1023);
    ASSERT_EQ(0, attachment.append_user_data(subrange, 1023, [pool](void*) {}));
    expected.append(1023, 'p');

    auto send = [&](const char* group, int expected_error) {
        Channel channel;
        ChannelOptions options;
        options.socket_mode = SOCKET_MODE_RDMA;
        options.max_retry = 0;
        options.timeout_ms = 5000;
        options.connection_group = group;  // A failed SEND closes this connection.
        ASSERT_EQ(0, channel.Init(g_ep, &options));
        Controller cntl;
        cntl.request_attachment().append(attachment);
        test::EchoRequest req;
        test::EchoResponse res;
        req.set_message(group);
        test::EchoService::Stub(&channel).Echo(&cntl, &req, &res, nullptr);
        ASSERT_EQ(expected_error, cntl.ErrorCode()) << cntl.ErrorText();
        if (expected_error == 0) {
            EXPECT_EQ(expected, cntl.response_attachment().to_string());
            SocketUniquePtr socket;
            ASSERT_EQ(0, Socket::Address(cntl._single_server_id, &socket));
            ASSERT_RDMA_STATE(rdma::RdmaEndpoint::ESTABLISHED, RdmaTransportOf(socket));
        }
        for (auto block : {first._front_ref().block, second._front_ref().block}) {
            ASSERT_NE(nullptr, block->ext());
            EXPECT_EQ(0, block->flags & butil::IOBUF_BLOCK_FLAGS_LKEY);
            EXPECT_EQ(0u, block->ext()->rdma.lkey);
        }
    };

    ASSERT_NO_FATAL_FAILURE(send("initial registration", 0));
    ASSERT_EQ(0, rdma::TryDeregisterMemoryForRdma(region->data));
    region->lkey = 0;
    ASSERT_NO_FATAL_FAILURE(send("after deregistration", ERDMAMEM));
    region->lkey = rdma::RegisterMemoryForRdma(region->data, sizeof(region->data));
    ASSERT_NE(0u, region->lkey);
    ASSERT_NO_FATAL_FAILURE(send("after reregistration", 0));
}

TEST_F(RdmaRpcTest, send_heap_block_across_rdma_initialization) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Enable RDMA hardware tests with --rdma_test_enable";
    }
    if (rdma::IsRdmaAvailable()) {
        GTEST_SKIP() << "Run this cold-start test before RDMA initialization";
    }
    butil::IOBuf heap;
    std::string bytes = "ordinary heap block created before RDMA initialization";
    void* base = nullptr;
    int capacity = 0;
    {
        butil::IOBufAsZeroCopyOutputStream out(&heap, 256);
        ASSERT_TRUE(out.Next(&base, &capacity));
        ASSERT_GE(static_cast<size_t>(capacity), bytes.size());
        memcpy(base, bytes.data(), bytes.size());
        out.BackUp(capacity - static_cast<int>(bytes.size()));
    }
    auto block = heap._front_ref().block;
    ASSERT_EQ(nullptr, block->ext());
    // Arrange for protocol headers created by the RPC to use fresh pool blocks.
    butil::iobuf::remove_tls_block_chain();
    StartServer();
    BRPC_SCOPE_EXIT { StopServer(); };
    ASSERT_NE(0u, rdma::RegisterMemoryForRdma(base, bytes.size()));
    BRPC_SCOPE_EXIT { rdma::DeregisterMemoryForRdma(base); };
    Channel channel;
    ChannelOptions options;
    options.socket_mode = SOCKET_MODE_RDMA;
    options.max_retry = 0;
    options.timeout_ms = 5000;
    ASSERT_EQ(0, channel.Init(g_ep, &options));
    test::EchoRequest req;
    test::EchoResponse res;
    Controller cntl;
    req.set_message("cold heap");
    ASSERT_EQ(12u, heap.append_to(&cntl.request_attachment(), 12, 7));
    test::EchoService::Stub(&channel).Echo(&cntl, &req, &res, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    EXPECT_EQ(bytes.substr(7, 12), cntl.response_attachment().to_string());
    EXPECT_EQ(nullptr, block->ext());
    SocketUniquePtr socket;
    ASSERT_EQ(0, Socket::Address(cntl._single_server_id, &socket));
    ASSERT_RDMA_STATE(rdma::RdmaEndpoint::ESTABLISHED, RdmaTransportOf(socket));
}

TEST_F(RdmaRpcTest, send_rpcs_with_user_defined_iobuf) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Enable RDMA hardware tests with --rdma_test_enable";
    }

    StartServer();

    Channel channel;
    ChannelOptions chan_options;
    chan_options.socket_mode = SOCKET_MODE_RDMA;
    chan_options.connect_timeout_ms = 500;
    chan_options.timeout_ms = 500;
    chan_options.max_retry = 0;
    ASSERT_EQ(0, channel.Init(g_ep, &chan_options));
    Controller cntl[RPC_NUM];
    test::EchoRequest req[RPC_NUM];
    test::EchoResponse res[RPC_NUM];

    butil::IOBuf attach;
    void* data = malloc(4096);
    ASSERT_NE(nullptr, data);
    ASSERT_EQ(0u, rdma::GetLKey(data));
    ASSERT_EQ(0, attach.append_user_data(data, 4096, nullptr));
    req[0].set_message(__FUNCTION__);
    cntl[0].request_attachment().append(attach);
    google::protobuf::Closure* done = DoNothing();
    ::test::EchoService::Stub(&channel).Echo(&cntl[0], &req[0], &res[0], done);
    bthread_id_join(cntl[0].call_id());
    ASSERT_EQ(ERDMAMEM, cntl[0].ErrorCode());
    attach.clear();
    sleep(2);  // wait for client recover from EHOSTDOWN
    cntl[0].Reset();

    char* mr[2 * RPC_NUM];
    uint32_t lkey[2 * RPC_NUM];
    auto released = std::make_shared<butil::atomic<int>>(0);
    for (size_t i = 0; i < RPC_NUM; ++i) {
        for (size_t part = 0; part < 2; ++part) {
            const size_t index = 2 * i + part;
            mr[index] = static_cast<char*>(malloc(4096));
            ASSERT_NE(nullptr, mr[index]);
            memset(mr[index], i % 100, 4096);
            lkey[index] = rdma::RegisterMemoryForRdma(mr[index], 4096);
            ASSERT_NE(0u, lkey[index]);
            char* base = mr[index];
            ASSERT_EQ(0, cntl[i].request_attachment().append_user_data_with_meta(
                base + i, 4096 - i, [base, released](void*) {
                    rdma::ReleaseRegisteredMemory(base, [released](void* p) {
                        free(p);
                        released->fetch_add(1, butil::memory_order_release);
                    });
                }, lkey[index]));
        }
        req[i].set_message(__FUNCTION__);
        google::protobuf::Closure* done = DoNothing();
        ::test::EchoService::Stub(&channel).Echo(&cntl[i], &req[i], &res[i], done);
    }
    for (size_t i = 0; i < RPC_NUM; ++i) {
        bthread_id_join(cntl[i].call_id());
        ASSERT_EQ(0, cntl[i].ErrorCode()) << "req[" << i << "]";
        ASSERT_EQ(2 * (4096 - i), cntl[i].response_attachment().size());
        char tmp[8192];
        cntl[i].response_attachment().copy_to(tmp, 2 * (4096 - i));
        ASSERT_EQ(0, memcmp(mr[2 * i] + i, tmp, 4096 - i));
        ASSERT_EQ(0, memcmp(mr[2 * i + 1] + i, tmp + 4096 - i, 4096 - i));
        cntl[i].request_attachment().clear();
    }

    // The private-RQ implementation can retain an unsignaled tail. Close the
    // connection before requiring every user reference and MR to be released.
    SocketUniquePtr socket;
    if (Socket::Address(cntl[RPC_NUM - 1]._single_server_id, &socket) == 0) {
        socket->SetFailed();
        socket.reset();
    }
    StopServer();
    EXPECT_TRUE(WaitUntil([&] {
        return released->load(butil::memory_order_acquire) == 2 * RPC_NUM;
    }));
    for (char* base : mr) {
        EXPECT_EQ(0u, rdma::GetLKey(base));
    }
}

TEST_F(RdmaRpcTest, try_memory_pool_empty) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Enable RDMA hardware tests with --rdma_test_enable";
    }

    StartServer();

    Channel channel;
    ChannelOptions chan_options;
    chan_options.socket_mode = SOCKET_MODE_RDMA;
    chan_options.connect_timeout_ms = 500;
    chan_options.timeout_ms = 60000;
    chan_options.max_retry = 0;
    ASSERT_EQ(0, channel.Init(g_ep, &chan_options));
    Controller cntl[RPC_NUM];
    test::EchoRequest req[RPC_NUM];
    test::EchoResponse res[RPC_NUM];

    butil::IOBuf iobuf[RPC_NUM];
    for (int i = 0; i < 1024; ++i) {
        if (iobuf[i].resize(1048576 * 8)) {
            // 8MB for each iobuf
            break;
        }
    }

    for (int i = 0; i < RPC_NUM; ++i) {
        req[i].set_message(__FUNCTION__);
        cntl[i].request_attachment().append(iobuf[i]);
        google::protobuf::Closure* done = DoNothing();
        ::test::EchoService::Stub(&channel).Echo(&cntl[i], &req[i], &res[i], done);
    }
    for (int i = 0; i < RPC_NUM; ++i) {
        bthread_id_join(cntl[i].call_id());
    }

    StopServer();
}

#endif  // BRPC_WITH_RDMA
