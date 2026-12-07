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
#ifndef BTHREAD_FUTURE_INL_H
#define BTHREAD_FUTURE_INL_H

#include <cassert>
#include <cerrno>
#include <cstddef>
#include <functional>
#include <new>
#include <type_traits>
#include <utility>

#include "butil/compiler_specific.h"
#include "butil/memory/aligned_memory.h"

namespace bthread {

namespace internal {
namespace future {

// Use an empty value for void so it can share the same result storage.
template <typename T>
struct NonVoid {
  struct S {};
  typedef
      typename ::std::conditional<::std::is_void<T>::value, S, T>::type type;
};

// Local C++14 equivalents of the Babylon callable traits.
template <typename C, typename... Args>
struct IsInvocable {
  template <typename F>
  static auto test(int) -> decltype(
      static_cast<void>(::std::declval<F&>()(::std::declval<Args>()...)),
      ::std::true_type{});
  template <typename>
  static ::std::false_type test(...);
  static constexpr bool value{decltype(test<C>(0))::value};
};

// C++14 global new does not guarantee extended alignment.
template <typename Derived>
struct AlignedNew {
  static void* operator new(size_t n) {
    if (alignof(Derived) > alignof(::std::max_align_t)) {
      return butil::AlignedAlloc(n, alignof(Derived));
    }
    return ::operator new(n);
  }
  static void operator delete(void* ptr) noexcept {
    if (alignof(Derived) > alignof(::std::max_align_t)) {
      butil::AlignedFree(ptr);
    } else {
      ::operator delete(ptr);
    }
  }
};

// Invoke the callback with an rvalue if possible, then an lvalue, then no arguments.
template <
    typename C, typename T,
    typename ::std::enable_if<IsInvocable<C, T&&>::value, int32_t>::type = 0>
inline auto run_callback(C& callback, T& value) noexcept
    -> decltype(callback(::std::move(value))) {
  return callback(::std::move(value));
}
template <typename C, typename T,
          typename ::std::enable_if<!IsInvocable<C, T&&>::value &&
                                        IsInvocable<C, T&>::value,
                                    int32_t>::type = 0>
inline auto run_callback(C& callback, T& value) noexcept
    -> decltype(callback(value)) {
  return callback(value);
}
template <typename C, typename T,
          typename ::std::enable_if<IsInvocable<C>::value && !IsInvocable<C, T&&>::value &&
                                   !IsInvocable<C, T&>::value, int32_t>::type = 0>
inline auto run_callback(C& callback, T&) noexcept -> decltype(callback()) {
  return callback();
}

// The return type of the selected callback overload.
template <typename C, typename T>
struct ResultOfCallback {
  using U = typename NonVoid<T>::type;
  using type = decltype(run_callback(::std::declval<C&>(), ::std::declval<U&>()));
};

// Check whether run_callback can invoke C for a result of type T.
template <typename C, typename T>
struct IsCompatibleCallback {
  static constexpr bool value =
      IsInvocable<C, typename NonVoid<T>::type&&>::value ||
      IsInvocable<C, typename NonVoid<T>::type&>::value ||
      IsInvocable<C>::value;
};

// Publish the callback result to the next promise, including void results.
template <typename T, typename M, typename C, typename U,
          typename ::std::enable_if<
              !::std::is_void<decltype(run_callback(
                  ::std::declval<C&>(), ::std::declval<U&>()))>::value,
              int>::type = 0>
inline void run_callback(C& callback, U& value, Promise<T, M>* promise) noexcept {
  promise->set_value(run_callback<>(callback, value));
}
template <typename T, typename M, typename C, typename U,
          typename ::std::enable_if<
              ::std::is_void<decltype(run_callback(
                  ::std::declval<C&>(), ::std::declval<U&>()))>::value,
              int>::type = 0>
inline void run_callback(C& callback, U& value, Promise<T, M>* promise) noexcept {
  run_callback(callback, value);
  promise->set_value();
}

} // namespace future
} // namespace internal

// State shared by the promise and its futures.
template <typename T, typename M>
class FutureContext : public internal::future::AlignedNew<FutureContext<T, M>> {
 public:
  using ResultType = typename Future<T, M>::ResultType;
  using RemoveReferenceType =
      typename ::std::remove_reference<ResultType>::type;
  using ValueType =
      typename ::std::conditional<::std::is_lvalue_reference<ResultType>::value,
                                  ::std::reference_wrapper<RemoveReferenceType>,
                                  RemoveReferenceType>::type;

  // Pending callbacks form a singly linked list.
  struct CallbackNode {
    virtual ~CallbackNode() = default;
    virtual void function() noexcept = 0;
    CallbackNode* next;
  };

  // Store move-only callbacks directly in their list nodes.
  template <typename C>
  struct Callback final : CallbackNode, internal::future::AlignedNew<Callback<C>> {
    explicit Callback(C&& c) : callable(::std::move(c)) {}
    void function() noexcept override { callable(); }
    C callable;
  };

  template <typename C>
  using IsCompatibleCallback = internal::future::IsCompatibleCallback<C, T>;

  // The shared context stays at a fixed address for its lifetime.
  inline FutureContext() = default;
  DISALLOW_COPY_AND_ASSIGN(FutureContext);
  DISALLOW_MOVE_AND_ASSIGN(FutureContext);
  inline ~FutureContext() noexcept;

  // Return whether a value has been published.
  inline bool ready(::std::memory_order memory_order) const noexcept;
  // Construct and publish the value once per use of the context.
  template <typename... Args,
            typename = typename ::std::enable_if<
                ::std::is_constructible<ValueType, Args...>::value>::type>
  inline void set_value(Args&&... args);
  // Wait for publication and return a reference to the stored value.
  inline ValueType& get() noexcept;
  inline bool wait_for(const timespec* abstime) noexcept;
  // Run the callback on publication, or immediately if the value is ready.
  template <typename C, typename = typename ::std::enable_if<
                            IsCompatibleCallback<C>::value>::type>
  inline void on_finish(C&& callback) noexcept;
  // Return whether any callbacks are waiting for publication.
  inline bool has_callback(::std::memory_order memory_order) const noexcept;
  // Destroy the current value or pending callbacks and reset for reuse.
  inline void clear() noexcept;

 private:
  static constexpr uintptr_t SEALED_HEAD_VALUE{UINTPTR_MAX};
  // Timeouts can leave this bit set. One wake on an empty queue is harmless.
  static constexpr int HAS_WAITERS{1};
  static constexpr int READY_MASK{2};

  inline static constexpr bool is_sealed(CallbackNode* head) noexcept;

  inline CallbackNode* seal() noexcept;

  inline ValueType& value() noexcept;
  inline ValueType* pointer() noexcept;

  bool wait_for_slow(const timespec* abstime) noexcept;

  M _futex{0};
  ::std::atomic<CallbackNode*> _head{nullptr};
  // Construct the value at publication so ValueType need not be default-constructible.
  alignas(ValueType) uint8_t _storage[sizeof(ValueType)];
};

///////////////////////////////////////////////////////////////////////////////
// FutureContext begin
template <typename T, typename M>
inline FutureContext<T, M>::~FutureContext() noexcept {
  auto* head = _head.load(::std::memory_order_relaxed);
  if (is_sealed(head)) {
    value().~ValueType();
  } else {
    while (head != nullptr) {
      auto* next_head = head->next;
      delete head;
      head = next_head;
    }
  }
}

template <typename T, typename M>
inline bool FutureContext<T, M>::ready(
    ::std::memory_order memory_order) const noexcept {
  return is_sealed(_head.load(memory_order));
}

template <typename T, typename M>
template <typename... Args, typename>
inline void FutureContext<T, M>::set_value(Args&&... args) {
  // Construct the value before publishing it to readers.
  ::new (static_cast<void*>(_storage)) ValueType(::std::forward<Args>(args)...);
  // Sealing the list publishes the value and detaches all registered callbacks.
  auto head = seal();
  // Wake blocked readers before running callbacks.
  auto old_value =
      _futex.value().exchange(READY_MASK, ::std::memory_order_release);
  if (old_value & HAS_WAITERS) {
    _futex.wake_all();
  }
  // Run callbacks in reverse registration order.
  while (head != nullptr) {
    head->function();
    auto* next_head = head->next;
    delete head;
    head = next_head;
  }
}

template <typename T, typename M>
inline typename FutureContext<T, M>::ValueType&
FutureContext<T, M>::get() noexcept {
  wait_for(nullptr);
  return value();
}

template <typename T, typename M>
inline bool FutureContext<T, M>::wait_for(const timespec* abstime) noexcept {
  auto value = _futex.value().load(::std::memory_order_acquire);
  return (value & READY_MASK) || wait_for_slow(abstime);
}

template <typename T, typename M>
template <typename C, typename>
inline void FutureContext<T, M>::on_finish(C&& callback) noexcept {
  auto head = _head.load(::std::memory_order_acquire);
  if (is_sealed(head)) {
    // The acquire load of the sealed head observes the initialized value.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpragmas"
#pragma GCC diagnostic ignored "-Wunknown-warning-option"
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
    internal::future::run_callback(callback, static_cast<ResultType&>(value()));
#pragma GCC diagnostic pop
    return;
  }

  auto invoke = [this, captured_callback = ::std::forward<C>(callback)]() mutable {
    internal::future::run_callback(captured_callback, static_cast<ResultType&>(value()));
  };
  auto* node = new Callback<decltype(invoke)>(::std::move(invoke));

  while (true) {
    node->next = head;
    if (_head.compare_exchange_weak(head, node, ::std::memory_order_acq_rel)) {
      break;
    }
    if (is_sealed(head)) {
      node->function();
      delete node;
      break;
    }
  }
}

template <typename T, typename M>
inline bool FutureContext<T, M>::has_callback(
    ::std::memory_order memory_order) const noexcept {
  auto head = _head.load(memory_order);
  return !is_sealed(head) && head != nullptr;
}

template <typename T, typename M>
inline void FutureContext<T, M>::clear() noexcept {
  _futex.value().store(0, ::std::memory_order_relaxed);
  auto* head = _head.exchange(nullptr, ::std::memory_order_relaxed);
  if (is_sealed(head)) {
    pointer()->~ValueType();
  } else {
    while (head != nullptr) {
      auto* next_head = head->next;
      delete head;
      head = next_head;
    }
  }
}

template <typename T, typename M>
inline constexpr bool FutureContext<T, M>::is_sealed(
    CallbackNode* head) noexcept {
  return SEALED_HEAD_VALUE == reinterpret_cast<uintptr_t>(head);
}

template <typename T, typename M>
inline typename FutureContext<T, M>::CallbackNode*
FutureContext<T, M>::seal() noexcept {
  return _head.exchange(reinterpret_cast<CallbackNode*>(SEALED_HEAD_VALUE),
                        ::std::memory_order_acq_rel);
}

template <typename T, typename M>
inline typename FutureContext<T, M>::ValueType&
FutureContext<T, M>::value() noexcept {
  assert(ready(::std::memory_order_acquire) &&
         "cannot read value before ready");
  return *pointer();
}

template <typename T, typename M>
inline typename FutureContext<T, M>::ValueType*
FutureContext<T, M>::pointer() noexcept {
  return reinterpret_cast<ValueType*>(_storage);
}

template <typename T, typename M>
NOINLINE bool FutureContext<T, M>::wait_for_slow(const timespec* abstime) noexcept {
  auto value = _futex.value().fetch_or(HAS_WAITERS, ::std::memory_order_acquire) | HAS_WAITERS;
  while (!(value & READY_MASK)) {
    if (_futex.wait(value, abstime) < 0 && abstime &&
        errno != EWOULDBLOCK && errno != EINTR) {
      return ready(::std::memory_order_acquire);
    }
    value = _futex.value().load(::std::memory_order_acquire);
  }
  return true;
}
// FutureContext end
///////////////////////////////////////////////////////////////////////////////

///////////////////////////////////////////////////////////////////////////////
// Future begin
template <typename T, typename M>
inline bool Future<T, M>::valid() const noexcept {
  return static_cast<bool>(_context);
}

template <typename T, typename M>
inline Future<T, M>::operator bool() const noexcept {
  return valid();
}

template <typename T, typename M>
inline bool Future<T, M>::ready() const noexcept {
  return valid() && _context->ready(::std::memory_order_acquire);
}

template <typename T, typename M>
inline typename Future<T, M>::ResultType& Future<T, M>::get() const noexcept {
  assert(valid() && "get value from invalid future");
  return _context->get();
}

template <typename T, typename M>
inline bool Future<T, M>::wait_for(const timespec* abstime) const noexcept {
  if (BAIDU_LIKELY(valid())) {
    return _context->wait_for(abstime);
  }
  assert(false && "wait on invalid future");
  return false;
}

template <typename T, typename M>
template <typename C, typename>
inline void Future<T, M>::on_finish(C&& callback) noexcept {
  assert(valid() && "try watch invalid future");
  // The callback may release the last external handle during inline dispatch.
  auto context = _context;
  context->on_finish(::std::forward<C>(callback));
}

template <typename T, typename M>
template <typename C, typename>
inline typename Future<T, M>::template ThenFuture<C, M> Future<T, M>::then(
    C&& callback) noexcept {
  ThenPromise<C, M> promise;
  auto future = promise.get_future();
  on_finish([captured_promise = ::std::move(promise),
             captured_callback =
                 ::std::forward<C>(callback)](ResultType& value) mutable {
    internal::future::run_callback(captured_callback, value, &captured_promise);
  });
  return future;
}

template <typename T, typename M>
inline Future<T, M>::Future(
    ::std::shared_ptr<FutureContext<T, M>> const& context) noexcept
    : _context(context) {}
// Future end
///////////////////////////////////////////////////////////////////////////////

///////////////////////////////////////////////////////////////////////////////
// Promise begin
template <typename T, typename M>
inline Promise<T, M>::Promise() {
  using Context = FutureContext<T, M>;
  if (alignof(Context) > alignof(::std::max_align_t)) {
    _context.reset(new Context);
  } else {
    _context = ::std::make_shared<Context>();
  }
}

template <typename T, typename M>
inline Promise<T, M>::Promise(Promise&& other) noexcept
    : _context(::std::move(other._context)) {}

template <typename T, typename M>
inline Promise<T, M>& Promise<T, M>::operator=(Promise&& other) noexcept {
  _context = ::std::move(other._context);
  return *this;
}

template <typename T, typename M>
inline Promise<T, M>::~Promise() noexcept {
  // An unfinished promise must have neither live futures nor pending callbacks.
  assert(!_context || _context->ready(::std::memory_order_relaxed) ||
         (_context.use_count() == 1 &&
          !_context->has_callback(::std::memory_order_relaxed)));
}

template <typename T, typename M>
inline Future<T, M> Promise<T, M>::get_future() const noexcept {
  return Future<T, M>(_context);
}

template <typename T, typename M>
template <typename... Args>
inline void Promise<T, M>::set_value(Args&&... args) {
  if (BAIDU_LIKELY(_context &&
                        !_context->ready(::std::memory_order_relaxed))) {
    auto context = _context; // Keep the context alive through callback dispatch.
    context->set_value(::std::forward<Args>(args)...);
    return;
  }

  assert(false && "set value to empty or ready promise");
}

template <typename T, typename M>
inline bool Promise<T, M>::ready() const noexcept {
  return _context->ready(::std::memory_order_acquire);
}

template <typename T, typename M>
template <typename C, typename>
inline void Promise<T, M>::on_finish(C&& callback) noexcept {
  // The callback may release the last external handle during inline dispatch.
  auto context = _context;
  context->on_finish(::std::forward<C>(callback));
}

template <typename T, typename M>
inline void Promise<T, M>::clear() noexcept {
  _context->clear();
}
// Promise end
///////////////////////////////////////////////////////////////////////////////

///////////////////////////////////////////////////////////////////////////////
// CountDownLatch begin
template <typename M>
inline CountDownLatch<M>::CountDownLatch(size_t count)
    : _count(count) {
  if (BAIDU_UNLIKELY(_count == 0)) {
    _promise.set_value(0);
  }
}

template <typename M>
inline CountDownLatch<M>::CountDownLatch(CountDownLatch&& other) noexcept
    : _promise(::std::move(other._promise)),
      _count(other._count.load(::std::memory_order_relaxed)) {}

template <typename M>
inline CountDownLatch<M>& CountDownLatch<M>::operator=(
    CountDownLatch&& other) noexcept {
  auto count = _count.load(::std::memory_order_relaxed);
  _count.store(other._count.load(::std::memory_order_relaxed),
               ::std::memory_order_relaxed);
  other._count.store(count, ::std::memory_order_relaxed);
  Promise<size_t, M> promise = ::std::move(_promise);
  _promise = ::std::move(other._promise);
  other._promise = ::std::move(promise);
  return *this;
}

template <typename M>
inline Future<size_t, M> CountDownLatch<M>::get_future() const noexcept {
  return _promise.get_future();
}

template <typename M>
inline void CountDownLatch<M>::count_down(size_t down) noexcept {
  auto count = _count.fetch_sub(down, ::std::memory_order_acq_rel) - down;
  if (count == 0) {
    _promise.set_value(0);
  }
}
// CountDownLatch end
///////////////////////////////////////////////////////////////////////////////

}  // namespace bthread

#endif  // BTHREAD_FUTURE_INL_H
