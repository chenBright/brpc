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

#ifndef BRPC_POLICY_RPC_MESSAGE_WITH_ATTACHMENT_H
#define BRPC_POLICY_RPC_MESSAGE_WITH_ATTACHMENT_H

#if BRPC_WITH_RDMA
#include <memory>
#endif
#include "brpc/input_message_base.h"
#include "brpc/options.pb.h"
#include "butil/iobuf.h"
#include "butil/object_pool.h"

namespace brpc {
class Controller;
#if BRPC_WITH_RDMA
namespace rdma {
class ReadAttachmentReady;
}
#endif
namespace policy {

// The fixed header shared by baidu_std and fb_rpc.
struct RpcHeader {
    static constexpr size_t SIZE{12};
    ProtocolType protocol{PROTOCOL_UNKNOWN};
    uint32_t body_size{0};
    uint32_t meta_size{0};
};

// Decode network-order header words without consuming input. PROTOCOL_UNKNOWN
// accepts either supported format. Return EAGAIN for a matching partial header
// or EPROTO for an unrecognized magic. The caller checks the decoded lengths.
int DecodeRpcHeader(const uint32_t* words, size_t available, ProtocolType expected,
                    RpcHeader* out);

// Parsed baidu_std or fb_rpc message. Only the trailing attachment can arrive by RDMA READ.
struct BAIDU_CACHELINE_ALIGNMENT RpcMessageWithAttachment final : public InputMessageBase {
    butil::IOBuf meta;
    butil::IOBuf payload;
    // Attachment length advertised by a READ frame. Zero for ordinary messages.
    uint32_t rdma_read_attachment_size{0};
    // A refused Host READ carries only inline bytes and the allocator's errno.
    int rdma_read_allocation_error{0};
    // Report a request allocation refusal as a server error on the RPC.
    void FailReadRequest(Controller* cntl) const;

#if BRPC_WITH_RDMA
    // The SEND prefix can be parsed while allocation or DMA is pending.
    // The message's worker appends a deferred target to payload after completion.
    std::shared_ptr<rdma::ReadAttachmentReady> attachment_ready;

    bool WaitForAttachment(Socket* socket);
#else
    bool WaitForAttachment(Socket*) { return true; }
#endif

    static RpcMessageWithAttachment* Get() { return butil::get_object<RpcMessageWithAttachment>(); }

private:
    void DestroyImpl() override {
        meta.clear();
        payload.clear();
        rdma_read_attachment_size = 0;
        rdma_read_allocation_error = 0;
#if BRPC_WITH_RDMA
        attachment_ready.reset();
#endif
        butil::return_object(this);
    }
};

}  // namespace policy
}  // namespace brpc

#endif  // BRPC_POLICY_RPC_MESSAGE_WITH_ATTACHMENT_H
