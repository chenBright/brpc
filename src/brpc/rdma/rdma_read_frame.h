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

#ifndef BRPC_RDMA_RDMA_READ_FRAME_H
#define BRPC_RDMA_RDMA_READ_FRAME_H

#include <stddef.h>
#include <stdint.h>
#include <vector>
#include "brpc/policy/rpc_message_with_attachment.h"
#if BRPC_WITH_RDMA
#include <memory>
#include "bthread/future.h"
#include "butil/iobuf.h"
#endif

namespace butil { class IOBuf; }

namespace brpc {
namespace rdma {

constexpr uint32_t RDMA_READ_FRAME_VERSION = 1;
constexpr uint32_t RDMA_READ_MAX_SEGMENTS = 1024;

struct RemoteReadSegment {
    uint64_t address;
    uint32_t length;
    uint32_t rkey;
};

struct ReadFrame {
    uint64_t transfer_id{0};
    size_t header_size{0};  // Bytes before the RPC header, zero for ordinary SEND.
    size_t inline_size{0};
    uint32_t attachment_size{0};
    policy::RpcHeader rpc_header;  // Filled on receipt for admission and dispatch.
    std::vector<RemoteReadSegment> segments;
};

// attachment_size is the complete trailing attachment length for this write.
// The bytes before the attachment are opaque to the sender's READ selection.
// The complete attachment must fit the size limits. Adjacent registered ranges
// with the same rkey count as one segment for the count and average length limits.
// Returns true for READ. On false, the entire RPC is sent inline with its original header.
// The caller assigns a nonzero transfer_id before encoding a selected READ.
bool SelectReadSuffix(const butil::IOBuf& rpc, size_t attachment_size,
                      uint32_t min_size, uint32_t max_size, uint32_t min_avg_segment,
                      uint32_t max_segments, ReadFrame* out);

// Append the READ header and descriptors. Returns zero or an errno value.
int AppendReadFrameHeader(const ReadFrame& frame, butil::IOBuf* out);

// At a message boundary, peek at a native RPC header or a READ header and descriptors.
// Both paths determine the inline length as soon as the PRPC or FRPC header is available.
// Returns 0, EAGAIN on partial input, or an errno value on malformed input.
int ParseReadFrameHeader(const butil::IOBuf& wire, uint32_t max_segments,
                         uint64_t max_body_size, ReadFrame* out);

#if BRPC_WITH_RDMA
class ReadAttachmentReady {
public:
    // The session grants a single producer ownership of each receive's completion.
    void Finish(int error) { _completion.set_value(error); }
    bool IsPending() const { return !_ready.ready(); }
    int Wait() const { return _ready.get(); }

    // The CQ sets this before publishing a message that has only inline data.
    // The consumer reads data and allocation_error after Wait succeeds.
    bool deliver_attachment{false};
    butil::IOBuf data;
    int allocation_error{0};

private:
    bthread::Promise<int> _completion;
    bthread::Future<int> _ready{_completion.get_future()};
};

// Adjacent ordinary SEND bytes share a part. Each READ has a separate part.
struct ReadInputPart {
    bool IsRead() const {
        return ready != nullptr || allocation_error != 0;
    }

    // Includes an admitted target; a deferred attachment arrives through ready.
    butil::IOBuf data;
    std::shared_ptr<ReadAttachmentReady> ready;
    uint32_t attachment_size{0};
    // A refused host READ carries the complete inline RPC prefix and declared
    // attachment size. No DMA was posted, so it has no completion to wait on.
    int allocation_error{0};
    policy::RpcHeader rpc_header;
};

// Output of one CQ progress pass, in wire order.
struct ReadInputBatch {
    std::vector<ReadInputPart> parts;
    // Includes this pass's inline bytes even when their READ is incomplete.
    size_t new_bytes{0};
    // A READ header follows the delivered parts. While it waits for admission or
    // inline bytes, check that the preceding RPC is complete, even if parts is empty.
    bool requires_message_boundary_at_end{false};
};
#endif

}  // namespace rdma
}  // namespace brpc

#endif  // BRPC_RDMA_RDMA_READ_FRAME_H
