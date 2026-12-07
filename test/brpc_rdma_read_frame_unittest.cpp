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

#include <errno.h>
#include <gtest/gtest.h>

#include "brpc/rdma/rdma_read_frame.h"
#include "butil/iobuf.h"
#include "butil/raw_pack.h"

namespace brpc {
namespace rdma {
namespace {

butil::IOBuf RpcHeader(const char (&magic)[5], uint32_t body, uint32_t meta) {
    uint32_t header[3];
    memcpy(header, magic, 4);
    butil::RawPacker(header + 1).pack32(body).pack32(meta);
    butil::IOBuf rpc;
    rpc.append(header, sizeof(header));
    return rpc;
}

void Ignore(void*) {}

void Set32(size_t offset, uint32_t value, std::string* bytes) {
    uint32_t net_value = butil::HostToNet32(value);
    bytes->replace(offset, sizeof(net_value), reinterpret_cast<char*>(&net_value), sizeof(net_value));
}

TEST(RdmaReadFrameTest, select_only_the_registered_attachment) {
    // The inline message ends inside the first of two adjacent registered blocks.
    char data[36] = {};
    butil::IOBuf rpc;
    ASSERT_EQ(0, rpc.append_user_data_with_rdma_keys(data, 18, Ignore, {17, 0}));
    ASSERT_EQ(0, rpc.append_user_data_with_rdma_keys(data + 18, 18, Ignore, {17, 0}));
    ReadFrame frame;
    ASSERT_TRUE(SelectReadSuffix(rpc, 32, 32, 32, 32, 1, &frame));
    ASSERT_EQ(1u, frame.segments.size());
    EXPECT_EQ(reinterpret_cast<uintptr_t>(data + 4), frame.segments[0].address);
    EXPECT_EQ(0u, frame.segments[0].rkey);
    EXPECT_EQ(32u, frame.segments[0].length);
    EXPECT_EQ(4u, frame.inline_size);
    EXPECT_EQ(32u, frame.attachment_size);

    for (size_t hint : {size_t{0}, rpc.size(), SIZE_MAX}) {
        SCOPED_TRACE(hint);
        EXPECT_FALSE(SelectReadSuffix(rpc, hint, 1, INT32_MAX, 1, 1, &frame));
        EXPECT_EQ(rpc.size(), frame.inline_size);
        EXPECT_TRUE(frame.segments.empty());
    }
    EXPECT_FALSE(SelectReadSuffix(rpc, 32, 33, INT32_MAX, 1, 1, &frame));
    EXPECT_FALSE(SelectReadSuffix(rpc, 32, 1, 31, 1, 1, &frame));
}

TEST(RdmaReadFrameTest, fragmented_attachment_must_qualify_in_full) {
    constexpr uint32_t count = 32;
    char data[count * 2] = {};
    butil::IOBuf rpc;
    rpc.append("inline");
    for (uint32_t i = 0; i < count; ++i) {
        ASSERT_EQ(0, rpc.append_user_data_with_rdma_keys(data + 2 * i, 2, Ignore, {17, i}));
    }
    ReadFrame frame;
    ASSERT_TRUE(SelectReadSuffix(rpc, sizeof(data), 1, INT32_MAX, 2, count, &frame));
    ASSERT_EQ(count, frame.segments.size());
    for (uint32_t i = 0; i < count; ++i) {
        EXPECT_EQ(i, frame.segments[i].rkey);
    }
    EXPECT_FALSE(SelectReadSuffix(rpc, sizeof(data), 1, INT32_MAX, 2, 16, &frame));
    // Clipping one byte leaves all descriptors but drops the average below two.
    EXPECT_FALSE(SelectReadSuffix(rpc, sizeof(data) - 1, 1, INT32_MAX, 2, count, &frame));

    butil::IOBuf mixed;
    mixed.append("inline");
    ASSERT_EQ(0, mixed.append_user_data_with_rdma_keys(
            data, 1, Ignore, {17, 1}, butil::IOBuf::RdmaAccess::LOCAL_ONLY));
    ASSERT_EQ(0, mixed.append_user_data_with_rdma_keys(data + 1, sizeof(data) - 1, Ignore, {17, 2}));
    EXPECT_FALSE(SelectReadSuffix(mixed, sizeof(data), 1, INT32_MAX, 1, count, &frame));
    EXPECT_EQ(mixed.size(), frame.inline_size);
    EXPECT_TRUE(frame.segments.empty());
}

TEST(RdmaReadFrameTest, admit_on_rpc_header_across_receive_boundaries) {
    // Admission needs the descriptors and inner RPC header, even when each
    // byte arrives in a separate block. It need not wait for metadata or body.
    constexpr uint32_t meta_size = 2, inline_payload = 8, attachment_size = 16;
    constexpr uint32_t body_size = meta_size + inline_payload + attachment_size;
    ReadFrame frame;
    frame.transfer_id = UINT64_C(0x123456789abcdef0);
    frame.inline_size = policy::RpcHeader::SIZE + meta_size + inline_payload;
    frame.attachment_size = attachment_size;
    frame.segments.push_back({123, attachment_size, 0});
    butil::IOBuf outer;
    ASSERT_EQ(0, AppendReadFrameHeader(frame, &outer));
    const char protocols[][5] = {"PRPC", "FRPC"};
    for (const auto& magic : protocols) {
        SCOPED_TRACE(magic);
        butil::IOBuf wire = outer;
        wire.append(RpcHeader(magic, body_size, meta_size));
        std::string bytes = wire.to_string();
        EXPECT_EQ(1, bytes[2]);  // READ frame version on the wire.
        ReadFrame decoded;
        butil::IOBuf fragments;
        for (char& byte : bytes) {
            ASSERT_EQ(EAGAIN, ParseReadFrameHeader(fragments, 1, body_size, &decoded));
            ASSERT_EQ(0, fragments.append_user_data(&byte, 1, Ignore));
        }
        bool is_prpc = strcmp(magic, "PRPC") == 0;
#if !BRPC_WITH_FLATBUFFERS
        if (!is_prpc) {
            EXPECT_EQ(EPROTO, ParseReadFrameHeader(fragments, 1, body_size, &decoded));
            continue;
        }
#endif
        ASSERT_EQ(0, ParseReadFrameHeader(fragments, 1, body_size, &decoded));
        EXPECT_EQ(is_prpc ? PROTOCOL_BAIDU_STD : PROTOCOL_FLATBUFFERS_RPC, decoded.rpc_header.protocol);
        EXPECT_EQ(body_size, decoded.rpc_header.body_size);
        EXPECT_EQ(meta_size, decoded.rpc_header.meta_size);
        EXPECT_EQ(outer.size(), decoded.header_size);
        EXPECT_EQ(frame.transfer_id, decoded.transfer_id);
        EXPECT_EQ(frame.attachment_size, decoded.attachment_size);
        ASSERT_EQ(1u, decoded.segments.size());
        EXPECT_EQ(123u, decoded.segments[0].address);
        EXPECT_EQ(attachment_size, decoded.segments[0].length);
        EXPECT_EQ(0u, decoded.segments[0].rkey);
        EXPECT_EQ(EMSGSIZE, ParseReadFrameHeader(fragments, 1, body_size - 1, &decoded));
    }
}

TEST(RdmaReadFrameTest, ordinary_send_is_framed_by_its_native_rpc_header) {
    ReadFrame decoded;
    auto check = [&](const char (&magic)[5], ProtocolType protocol) {
        auto header = RpcHeader(magic, 4, 1);
        butil::IOBuf fragments;
        for (size_t i = 0; i < header.size(); ++i) {
            ASSERT_EQ(EAGAIN, ParseReadFrameHeader(fragments, 0, 4, &decoded));
            header.append_to(&fragments, 1, i);
        }
        ASSERT_EQ(0, ParseReadFrameHeader(fragments, 0, 4, &decoded));
        EXPECT_EQ(protocol, decoded.rpc_header.protocol);
        EXPECT_EQ(0u, decoded.header_size);
        EXPECT_EQ(header.size() + 4, decoded.inline_size);
        EXPECT_EQ(0u, decoded.transfer_id);
        EXPECT_TRUE(decoded.segments.empty());
        EXPECT_EQ(EMSGSIZE, ParseReadFrameHeader(header, 0, 3, &decoded));
        EXPECT_EQ(EPROTO, ParseReadFrameHeader(RpcHeader(magic, 4, 5), 0, 4, &decoded));
    };
    check("PRPC", PROTOCOL_BAIDU_STD);
#if BRPC_WITH_FLATBUFFERS
    check("FRPC", PROTOCOL_FLATBUFFERS_RPC);
#else
    EXPECT_EQ(EPROTO, ParseReadFrameHeader(RpcHeader("FRPC", 4, 1), 0, 4, &decoded));
#endif
}

TEST(RdmaReadFrameTest, reject_malformed_frames_before_allocation) {
    ReadFrame frame;
    frame.inline_size = 12;
    frame.attachment_size = 1;
    frame.transfer_id = 1;
    frame.segments.push_back({UINT64_MAX, 1, 0});
    butil::IOBuf wire;
    ASSERT_EQ(0, AppendReadFrameHeader(frame, &wire));
    size_t outer = wire.size();
    wire.append(RpcHeader("PRPC", 1, 0));
    ReadFrame decoded;
    ASSERT_EQ(0, ParseReadFrameHeader(wire, 1, 1, &decoded));

    auto check = [&](size_t offset, uint32_t value, int expected) {
        auto corrupted = wire.to_string();
        Set32(offset, value, &corrupted);
        butil::IOBuf input;
        input.append(corrupted);
        EXPECT_EQ(expected, ParseReadFrameHeader(input, 1, 3, &decoded)) << offset;
    };
    check(0, 0x52440201, EPROTO);    // Unsupported frame version.
    check(0, 0x52440100, EPROTO);    // Removed passthrough header.
    check(0, 0x52440102, EPROTO);    // Unknown frame type.
    check(8, 13, EPROTO);            // Wrong inline length.
    check(16, 0, EPROTO);            // Zero transfer ID.
    check(20, 2, EPROTO);            // Descriptors do not sum to att.
    check(24, UINT32_MAX, EPROTO);   // Descriptor count exceeds negotiation.
    check(36, 0, EPROTO);            // Empty descriptor.
    check(outer, 0, EPROTO);         // Unknown inner protocol.
    check(outer + 4, 2, EPROTO);     // Body length disagrees with inline bytes plus attachment.
    check(outer + 8, 2, EPROTO);     // meta > body.
    check(outer + 8, 1, EPROTO);     // READ would overlap metadata.

    // Two bytes starting at the final address overflow the remote range.
    std::string wrapped = wire.to_string();
    Set32(20, 2, &wrapped);
    Set32(36, 2, &wrapped);
    Set32(outer + 4, 2, &wrapped);
    wire.clear();
    wire.append(wrapped);
    EXPECT_EQ(EPROTO, ParseReadFrameHeader(wire, 1, 2, &decoded));
}

TEST(RdmaReadFrameTest, shared_logical_body_bounds) {
    uint32_t large = uint32_t{INT_MAX} + 8;

    // A 12B PRPC header declares a payload over INT_MAX. Reject it without
    // receiving the multi-gigabyte inline portion or posting a READ.
    ReadFrame frame;
    frame.inline_size = uint64_t{large} + 11;
    frame.attachment_size = 1;
    frame.transfer_id = 1;
    frame.segments.push_back({3, 1, 0});
    butil::IOBuf wire;
    ASSERT_EQ(0, AppendReadFrameHeader(frame, &wire));
    wire.append(RpcHeader("PRPC", large, 7));
    ReadFrame parsed;
    EXPECT_EQ(EMSGSIZE, ParseReadFrameHeader(wire, 1, UINT32_MAX, &parsed));

    // The payload fits in an int, but the metadata takes the complete FRPC
    // body over its signed 32-bit limit.
    wire.clear();
    ASSERT_EQ(0, AppendReadFrameHeader(frame, &wire));
    wire.append(RpcHeader("FRPC", large, 8));
#if BRPC_WITH_FLATBUFFERS
    EXPECT_EQ(EMSGSIZE, ParseReadFrameHeader(wire, 1, UINT32_MAX, &parsed));
#else
    EXPECT_EQ(EPROTO, ParseReadFrameHeader(wire, 1, UINT32_MAX, &parsed));
#endif
    wire.clear();
    ASSERT_EQ(0, AppendReadFrameHeader(frame, &wire));
    wire.append(RpcHeader("PRPC", large, 8));
    EXPECT_EQ(0, ParseReadFrameHeader(wire, 1, UINT32_MAX, &parsed));
}

}  // namespace
}  // namespace rdma
}  // namespace brpc
