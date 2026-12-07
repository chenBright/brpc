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

#include "brpc/policy/rpc_message_with_attachment.h"

#include <algorithm>
#include <errno.h>
#include <string.h>
#include "brpc/controller.h"
#include "butil/config.h"
#include "butil/raw_pack.h"
#if BRPC_WITH_RDMA
#include "brpc/rdma/rdma_read_frame.h"
#include "brpc/socket.h"
#endif

namespace brpc {
namespace policy {

int DecodeRpcHeader(const uint32_t* words, size_t available, ProtocolType expected,
                    RpcHeader* out) {
    size_t magic_size = std::min(available, size_t{4});
    ProtocolType protocol;
    if ((expected == PROTOCOL_UNKNOWN || expected == PROTOCOL_BAIDU_STD) &&
        memcmp(words, "PRPC", magic_size) == 0) {
        protocol = PROTOCOL_BAIDU_STD;
#if BRPC_WITH_FLATBUFFERS
    } else if ((expected == PROTOCOL_UNKNOWN || expected == PROTOCOL_FLATBUFFERS_RPC) &&
               memcmp(words, "FRPC", magic_size) == 0) {
        protocol = PROTOCOL_FLATBUFFERS_RPC;
#endif
    } else {
        return EPROTO;
    }
    if (available < RpcHeader::SIZE) {
        return EAGAIN;
    }
    out->protocol = protocol;
    butil::RawUnpacker(words + 1).unpack32(out->body_size).unpack32(out->meta_size);
    return 0;
}

void RpcMessageWithAttachment::FailReadRequest(Controller* cntl) const {
    int rc = rdma_read_allocation_error;
    cntl->SetFailed(ERDMAREADALLOC, "%s: %s (%d)", berror(ERDMAREADALLOC), berror(rc), rc);
}

#if BRPC_WITH_RDMA
bool RpcMessageWithAttachment::WaitForAttachment(Socket* socket) {
    if (attachment_ready == nullptr) {
        return true;
    }
    if (attachment_ready->Wait() != 0 || socket->Failed()) {
        return false;
    }
    if (attachment_ready->deliver_attachment) {
        rdma_read_allocation_error = attachment_ready->allocation_error;
        if (!rdma_read_allocation_error) {
            payload.append(attachment_ready->data);
        }
    }
    attachment_ready.reset();
    return true;
}
#endif  // BRPC_WITH_RDMA

}  // namespace policy
}  // namespace brpc
