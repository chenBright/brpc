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

#include <cerrno>
#include <gtest/gtest.h>
#include "brpc/device_attachment.h"

namespace {
using brpc::DeviceAttachment;

class TestAllocator final : public DeviceAttachment::Allocator {
public:
    int Allocate(size_t, DeviceAttachment::Allocation* out) override {
        ++allocations;
        if (error != 0) {
            return error;
        }
        out->base = address;
        out->capacity = capacity;
        out->cookie = 42;
        return 0;
    }

    void Deallocate(const DeviceAttachment::Allocation& allocation) noexcept override {
        EXPECT_EQ(address, allocation.base);
        EXPECT_EQ(capacity, allocation.capacity);
        EXPECT_EQ(42u, allocation.cookie);
        ++releases;
    }

    int allocations = 0;
    int releases = 0;
    int error = 0;
    void* address = reinterpret_cast<void*>(0x4000);
    size_t capacity = 64;
};

TEST(DeviceAttachmentTest, OpaqueExternalAndAllocatedRanges) {
    DeviceAttachment input;
    int released = 0;
    void* external = reinterpret_cast<void*>(0x1000);
    ASSERT_TRUE(input.append(external, 32, [&](void* base) {
        EXPECT_EQ(external, base);
        ++released;
    }).ok());
    auto pool = std::make_shared<TestAllocator>();
    input.set_allocator(pool);
    void* output = nullptr;
    ASSERT_TRUE(input.allocate(48, &output).ok());
    EXPECT_EQ(pool->address, output);
    ASSERT_EQ(80u, input.size());
    ASSERT_EQ(2u, input.segment_count());
    const void* data = nullptr;
    size_t bytes = 0;
    ASSERT_TRUE(input.get_segment(0, &data, &bytes).ok());
    EXPECT_EQ(external, data);
    EXPECT_EQ(32u, bytes);
    ASSERT_TRUE(input.get_segment(1, &data, &bytes).ok());
    EXPECT_EQ(output, data);
    EXPECT_EQ(48u, bytes);

    auto copy = input;
    input.clear();
    EXPECT_EQ(0, released);
    EXPECT_EQ(0, pool->releases);
    ASSERT_TRUE(input.allocate(8, &output).ok()); // clear retained the allocator
    EXPECT_EQ(8u, input.size());
    EXPECT_EQ(80u, copy.size());
    DeviceAttachment moved(std::move(copy));
    EXPECT_TRUE(copy.empty());
    EXPECT_EQ(EINVAL, copy.allocate(1, &output).error_code());
    moved.set_allocator(nullptr);
    moved.clear();
    EXPECT_EQ(1, released);
    EXPECT_EQ(1, pool->releases);
    input.clear();
    EXPECT_EQ(2, pool->releases);
}

TEST(DeviceAttachmentTest, IndependentAllocatorsAndSnapshots) {
    auto first = std::make_shared<TestAllocator>();
    auto second = std::make_shared<TestAllocator>();
    DeviceAttachment left;
    left.set_allocator(first);
    void* writable = nullptr;
    ASSERT_TRUE(left.allocate(8, &writable).ok());
    DeviceAttachment right = left;
    left.set_allocator(second);
    ASSERT_TRUE(left.allocate(24, &writable).ok());
    ASSERT_TRUE(right.allocate(16, &writable).ok());
    EXPECT_EQ(32u, left.size());
    EXPECT_EQ(24u, right.size());
    EXPECT_EQ(2, first->allocations);
    EXPECT_EQ(1, second->allocations);

    std::weak_ptr<TestAllocator> lifetime = first;
    first.reset();
    right.set_allocator(nullptr);
    right.clear();
    ASSERT_FALSE(lifetime.expired());
    left.clear();
    EXPECT_TRUE(lifetime.expired());
    EXPECT_EQ(1, second->releases);
}

TEST(DeviceAttachmentTest, FailureAndZeroLengthOwnership) {
    DeviceAttachment input;
    int releases = 0;
    auto release = [&](void*) { ++releases; };
    void* address = reinterpret_cast<void*>(1);
    void* output = address;
    ASSERT_EQ(EINVAL, input.allocate(7, &output).error_code());
    EXPECT_EQ(address, output);
    ASSERT_EQ(EINVAL, input.allocate(0, nullptr).error_code());
    ASSERT_TRUE(input.allocate(0, &output).ok());
    EXPECT_EQ(nullptr, output);
    ASSERT_TRUE(input.append(address, 0, release).ok());
    EXPECT_EQ(1, releases);
    ASSERT_EQ(EINVAL, input.append(nullptr, 1, release).error_code());
    ASSERT_EQ(EINVAL, input.append(address, 1, {}).error_code());
    ASSERT_EQ(EINVAL, input.append(reinterpret_cast<void*>(UINTPTR_MAX), 2, release).error_code());
    EXPECT_EQ(1, releases);
    auto pool = std::make_shared<TestAllocator>();
    input.set_allocator(pool);
    pool->error = EAGAIN;
    output = address;
    ASSERT_EQ(EAGAIN, input.allocate(7, &output).error_code());
    EXPECT_EQ(address, output);
    EXPECT_EQ(0, pool->releases);
    pool->error = 0;
    ASSERT_EQ(EINVAL, input.allocate(pool->capacity + 1, &output).error_code());
    EXPECT_EQ(1, pool->releases);
    EXPECT_EQ(address, output);
    EXPECT_TRUE(input.empty());

    ASSERT_TRUE(input.append(address, SIZE_MAX, release).ok());
    ASSERT_EQ(EOVERFLOW, input.allocate(1, &output).error_code());
    EXPECT_EQ(2, pool->allocations);
    ASSERT_EQ(EOVERFLOW, input.append(address, 1, release).error_code());
    EXPECT_EQ(SIZE_MAX, input.size());
    EXPECT_EQ(1u, input.segment_count());
    input.clear();
    EXPECT_EQ(2, releases);
}
}  // namespace
