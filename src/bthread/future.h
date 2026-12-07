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

// Adapted from baidu/babylon v1.4.4 (Apache-2.0), with native bthread butex waiting.
#ifndef BTHREAD_FUTURE_H
#define BTHREAD_FUTURE_H

#include "bthread/future_wait.h"

#include <time.h> // timespec
#include <atomic> // std::atomic
#include <memory> // std::shared_ptr

namespace bthread {

namespace internal {
namespace future {
template <typename T>
struct NonVoid;
template <typename C, typename T>
struct ResultOfCallback;
template <typename C, typename T>
struct IsCompatibleCallback;
} // namespace future
} // namespace internal
template <typename T, typename M>
class FutureContext;
template <typename T, typename M>
class Promise;
template <typename T, typename M = future_detail::FutureWait>
class Future {
 public:
  using ResultType = typename internal::future::NonVoid<T>::type;
  template <typename C>
  using IsCompatibleCallback =
      typename internal::future::IsCompatibleCallback<C, T>;
  template <typename C>
  using ThenType = typename internal::future::ResultOfCallback<C, T>::type;
  template <typename C, typename N>
  using ThenFuture = Future<ThenType<C>, N>;
  template <typename C, typename N>
  using ThenPromise = Promise<ThenType<C>, N>;

  // A default-constructed future has no shared state.
  inline Future() noexcept = default;
  // Copies share the same result.
  inline Future(Future&&) noexcept = default;
  inline Future& operator=(Future&&) noexcept = default;
  inline Future(const Future& other) noexcept = default;
  inline Future& operator=(const Future&) noexcept = default;
  inline ~Future() noexcept = default;

  // Return whether this future holds a shared state.
  inline bool valid() const noexcept;
  inline operator bool() const noexcept;

  // Return whether the producer has published the result.
  inline bool ready() const noexcept;

  // Wait for publication and return a reference to the shared result.
  // For void, use get() to wait for completion.
  inline ResultType& get() const noexcept;

  // Wait until the absolute CLOCK_REALTIME deadline, or indefinitely if null.
  // Return true if the result is ready.
  inline bool wait_for(const timespec* abstime) const noexcept;

  // Register a callback and keep this future valid for further use.
  // The publishing thread runs callbacks registered before publication.
  // A callback registered after publication runs on the registering thread.
  // The callback may take T&&, T&, const T&, or no arguments. Synchronize
  // access when moving from or modifying a result shared with other users.
  // To use the value asynchronously, copy it or ensure its lifetime.
  template <typename C, typename = typename ::std::enable_if<
                            IsCompatibleCallback<C>::value>::type>
  inline void on_finish(C&& callback) noexcept;
  // Register a callback as in on_finish() and return a future for its result.
  template <typename C, typename = typename ::std::enable_if<
                            IsCompatibleCallback<C>::value>::type>
  inline ThenFuture<C, M> then(C&& callback) noexcept;

 private:
  // Share the promise's context with the new future.
  inline Future(::std::shared_ptr<FutureContext<T, M>> const& context) noexcept;

  ::std::shared_ptr<FutureContext<T, M>> _context;

  friend class Promise<T, M>;
};

template <typename T, typename M = future_detail::FutureWait>
class Promise {
 private:
  template <typename C>
  using IsCompatibleCallback =
      typename internal::future::IsCompatibleCallback<C, T>;

 public:
  // Create a pending shared state.
  inline Promise();
  // Moving a promise transfers its shared state.
  inline Promise(Promise&&) noexcept;
  inline Promise& operator=(Promise&&) noexcept;
  // Each shared state has a single producer.
  DISALLOW_COPY_AND_ASSIGN(Promise);
  // Publish before destruction if futures or callbacks still depend on this
  // promise. Debug builds assert this requirement.
  inline ~Promise() noexcept;

  // Return a future sharing this promise's result.
  inline Future<T, M> get_future() const noexcept;

  // Construct the result and publish it to readers and callbacks.
  template <typename... Args>
  inline void set_value(Args&&... args);

  // Return whether the result is ready, without constructing a future.
  inline bool ready() const noexcept;

  // Register a callback as in get_future().on_finish(callback).
  template <typename C, typename = typename ::std::enable_if<
                            IsCompatibleCallback<C>::value>::type>
  inline void on_finish(C&& callback) noexcept;

  // Reset the shared state for reuse by this promise and its futures. First
  // finish all reads, waits, and callbacks that use the previous result.
  inline void clear() noexcept;

 private:
  ::std::shared_ptr<FutureContext<T, M>> _context;
};

template <typename M = future_detail::FutureWait>
class CountDownLatch {
 public:
  // Start with the given count. A zero count makes the latch ready immediately.
  inline CountDownLatch(size_t count);
  // Moving a latch transfers its count and promise.
  inline CountDownLatch(CountDownLatch&&) noexcept;
  inline CountDownLatch& operator=(CountDownLatch&&) noexcept;
  // Each countdown is owned by a single latch.
  DISALLOW_COPY_AND_ASSIGN(CountDownLatch);
  inline ~CountDownLatch() noexcept = default;

  // Return a future that becomes ready when the count reaches zero.
  inline Future<size_t, M> get_future() const noexcept;
  // Subtract down and publish zero when the count reaches zero.
  inline void count_down(size_t down) noexcept;
  inline void count_down() noexcept { count_down(1); }

 private:
  Promise<size_t, M> _promise;
  ::std::atomic<size_t> _count;
};

}  // namespace bthread

#include "bthread/future_inl.h"

#endif  // BTHREAD_FUTURE_H
