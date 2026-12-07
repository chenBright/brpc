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
#include "rdma_test_helper.h"
#include <poll.h>
#include <gflags/gflags.h>
#include "brpc/rdma/rdma_handshake.h"
#include "brpc/rdma/rdma_handshake.pb.h"
#include "brpc/rdma/rdma_handshake_constants.h"
#include "brpc/rdma/rdma_helper.h"
#include "butil/sys_byteorder.h"

namespace brpc {
namespace rdma {
DECLARE_bool(rdma_connect_srq);
}  // namespace rdma
namespace rdma_test {

const std::string g_ip = "127.0.0.1";
butil::EndPoint g_ep;
butil::atomic<int> g_echo_served{0};

// write(2) may transfer less than asked for, so a test that cares about the
// whole buffer reaching the peer has to loop.
bool WriteAll(int fd, const void* buf, size_t len) {
    const uint8_t* p = (const uint8_t*)buf;
    for (size_t done = 0; done < len; ) {
        ssize_t n = write(fd, p + done, len - done);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        done += n;
    }
    return true;
}

// Same for read(2). Returns false on error, on timeout (see ConnectToServer)
// and on EOF before the whole buffer arrived.
bool ReadAll(int fd, size_t len, void* buf) {
    uint8_t* p = (uint8_t*)buf;
    for (size_t done = 0; done < len; ) {
        ssize_t n = read(fd, p + done, len - done);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            return false;
        }
        done += n;
    }
    return true;
}

int AcceptPeer(int listener) {
    pollfd pfd = {listener, POLLIN, 0};
    if (poll(&pfd, 1, WAIT_TIMEOUT_US / 1000) != 1) {
        return -1;
    }
    butil::fd_guard fd(accept(listener, nullptr, nullptr));
    if (fd < 0) {
        return -1;
    }
    timeval tv = {WAIT_TIMEOUT_US / 1000000, 0};
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0) {
        return -1;
    }
    return fd.release();
}

bool ExpectSrqOnFirstHello() {
    return rdma::FLAGS_rdma_connect_srq && rdma::IsSrqAvailable();
}

void ReadHello(int fd, int version, bool expect_srq) {
    char magic[4];
    ASSERT_TRUE(ReadAll(fd, sizeof(magic), magic));
    ASSERT_EQ(0, memcmp(magic, version == 3 ? "RDM3" : "RDMA", 4));
    if (version == 3) {
        uint32_t size_be;
        ASSERT_TRUE(ReadAll(fd, sizeof(size_be), &size_be));
        uint32_t size = butil::NetToHost32(size_be);
        ASSERT_GT(size, 0u);
        ASSERT_LE(size, rdma::HELLO_V3_MAX_PB_SIZE);
        std::string body(size, '\0');
        ASSERT_TRUE(ReadAll(fd, body.size(), &body[0]));
        rdma::RdmaHello hello;
        ASSERT_TRUE(hello.ParseFromString(body));
        ASSERT_FALSE(hello.has_declined());
        ASSERT_EQ(expect_srq ? 1u : 0u, hello.srq_protocol());
        ASSERT_EQ(expect_srq, hello.has_fc_window());
        if (expect_srq) {
            ASSERT_EQ(0u, hello.rq_size());
        } else {
            ASSERT_GE(hello.rq_size(), rdma::MIN_QP_SIZE);
        }
    } else {
        char body[rdma::HELLO_V2_MSG_LEN_MIN - 4];
        ASSERT_TRUE(ReadAll(fd, sizeof(body), body));
        rdma::v2_wire::HelloMessage hello{};
        hello.Deserialize(body);
        ASSERT_EQ(rdma::HELLO_V2_MSG_LEN_MIN, hello.msg_len);
        ASSERT_EQ(rdma::HELLO_V2_VERSION, hello.hello_ver);
        ASSERT_EQ(rdma::IMPL_V2_VERSION, hello.impl_ver);
        ASSERT_GE(hello.rq_size, rdma::MIN_QP_SIZE);
    }
}

// Connect a raw socket to the test server. Note that `sin_addr` is taken from
// `g_ep`: a zeroed one means 0.0.0.0, which only happens to reach the local
// server on some systems. The receive timeout keeps a missing server reply from
// hanging the test forever.
void ConnectToServer(butil::fd_guard* sockfd) {
    sockaddr_in addr;
    bzero((char*)&addr, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(g_ep.port);
    addr.sin_addr = g_ep.ip;
    sockfd->reset(socket(AF_INET, SOCK_STREAM, 0));
    ASSERT_TRUE(*sockfd >= 0);
    timeval tv;
    tv.tv_sec = WAIT_TIMEOUT_US / 1000000;
    tv.tv_usec = WAIT_TIMEOUT_US % 1000000;
    ASSERT_EQ(0, setsockopt(*sockfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)));
    ASSERT_EQ(0, connect(*sockfd, (sockaddr*)&addr, sizeof(addr)));
}

// Polls until the endpoint reaches `expected` and returns the last state seen,
// so that ASSERT_RDMA_STATE() reports what the endpoint actually settled on.
rdma::RdmaEndpoint::State WaitForRdmaState(
        RdmaTransport* transport, rdma::RdmaEndpoint::State expected) {
    rdma::RdmaEndpoint::State state = transport->_rdma_ep->_state;
    WaitUntil([transport, expected, &state] {
        state = transport->_rdma_ep->_state;
        return state == expected;
    });
    return state;
}

// Build a v3 wire packet from an RdmaHello: "RDM3" + `pb_size_be` + body.
std::string MakeV3Packet(const rdma::RdmaHello& msg) {
    std::string body;
    EXPECT_TRUE(msg.SerializeToString(&body));
    std::string packet;
    packet.reserve(4 + 4 + body.size());
    packet.append("RDM3", 4);
    uint32_t pb_size_be =
        butil::HostToNet32(static_cast<uint32_t>(body.size()));
    packet.append(reinterpret_cast<const char*>(&pb_size_be), 4);
    packet.append(body);
    return packet;
}

// Build a fully-valid RdmaHello: all 6 required fields are set, with
// values that pass RdmaHelloV3Wire::RdmaHelloValid().
//   - `block_size` = 8192 (>= MIN_BLOCK_SIZE)
//   - `sq_size` / `rq_size` = 16 (>= MIN_QP_SIZE)
//   - `gid` = exactly 16B (sizeof(ibv_gid))
//   - `qp_num` = 0  (allowed because `g_skip_rdma_init` in UT)
rdma::RdmaHello MakeValidV3Hello() {
    rdma::RdmaHello msg;
    msg.set_block_size(8192);
    msg.set_sq_size(16);
    msg.set_rq_size(16);
    msg.set_lid(0);
    ibv_gid gid = rdma::GetRdmaGid();
    msg.set_gid(std::string(reinterpret_cast<const char*>(gid.raw),
                            sizeof(gid.raw)));
    msg.set_qp_num(0);
    return msg;
}

}  // namespace rdma_test
}  // namespace brpc

#endif  // BRPC_WITH_RDMA
