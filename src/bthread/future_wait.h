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

#ifndef BTHREAD_FUTURE_WAIT_H
#define BTHREAD_FUTURE_WAIT_H

#include "bthread/butex.h"
#include "butil/atomicops.h"
#include "butil/logging.h"
#include "butil/macros.h"

namespace bthread {
namespace future_detail {

// Owned butex word used by FutureContext for both bthread and pthread waiters.
class FutureWait {
public:
    explicit FutureWait(int initial)
        : _word(butex_create_checked<butil::atomic<int>>()) {
        CHECK(_word != nullptr) << "Failed to allocate a future butex";
        _word->store(initial, butil::memory_order_relaxed);
    }
    DISALLOW_COPY_AND_ASSIGN(FutureWait);
    ~FutureWait() { butex_destroy(_word); }

    butil::atomic<int>& value() { return *_word; }
    const butil::atomic<int>& value() const { return *_word; }

    int wait(int expected, const timespec* deadline) const {
        return butex_wait(_word, expected, deadline);
    }
    // Schedule all waiters without yielding the completing CQ to a waiter.
    void wake_all() const { butex_wake_except(_word, INVALID_BTHREAD); }

private:
    butil::atomic<int>* const _word;
};

}  // namespace future_detail
}  // namespace bthread

#endif  // BTHREAD_FUTURE_WAIT_H
