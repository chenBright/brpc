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
#include "bthread/stack.h"

namespace bthread {
struct RejectedStackClass {
    static int* stack_size_flag;
    static const int stacktype = STACK_TYPE_SMALL;
};
static int rejected_stack_size = 8192;
int* RejectedStackClass::stack_size_flag = &rejected_stack_size;
}  // namespace bthread

namespace butil {
// A failed stack allocation makes the validator reject a newly constructed
// wrapper. Force the same get_object() failure without exhausting mmap limits.
template <> struct ObjectPoolValidator<
    bthread::StackFactory<bthread::RejectedStackClass>::Wrapper> {
    static bool validate(
        const bthread::StackFactory<bthread::RejectedStackClass>::Wrapper*) {
        return false;
    }
};
}  // namespace butil

namespace {
void unused_entry(intptr_t) {}

TEST(BthreadStackTest, failed_stack_returns_null) {
    EXPECT_EQ(nullptr, bthread::StackFactory<
        bthread::RejectedStackClass>::get_stack(unused_entry));
}
}  // namespace
