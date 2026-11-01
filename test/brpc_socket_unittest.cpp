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

// brpc - A framework to host and access services throughout Baidu.

// Date: Sun Jul 13 15:04:18 CST 2014

#include <sys/types.h>
#include <sys/socket.h>
#include <unistd.h>
#include <fcntl.h>  // F_GETFD
#include <pthread.h>
#include <vector>
#include <gtest/gtest.h>
#include <gflags/gflags.h>
#include "gperftools_helper.h"
#include "butil/time.h"
#include "butil/macros.h"
#include "butil/fd_utility.h"
#include "butil/debug/leak_annotations.h"
#include "butil/memory/scope_guard.h"
#include "butil/files/scoped_temp_dir.h"
#include <butil/fd_guard.h>
#include "bthread/countdown_event.h"
#include "bthread/unstable.h"
#include "bthread/task_control.h"
#include "brpc/socket.h"
#include "brpc/describable.h"
#include "brpc/global.h"
#include "brpc/errno.pb.h"
#include "brpc/acceptor.h"
#include "brpc/policy/hulu_pbrpc_protocol.h"
#include "brpc/policy/most_common_message.h"
#include "brpc/policy/http_rpc_protocol.h"
#include "brpc/server.h"
#include "brpc/details/server_private_accessor.h"
#include "brpc/channel.h"
#include "brpc/controller.h"
#include "brpc/stream_creator.h"
#include "brpc/details/controller_private_accessor.h"
#include "health_check.pb.h"
#if defined(OS_MACOSX)
#include <sys/event.h>
#endif
#include <netinet/tcp.h>

#define CONNECT_IN_KEEPWRITE 1;

namespace bthread {
extern TaskControl* g_task_control;
}

namespace brpc {
DECLARE_int32(health_check_interval);
DECLARE_bool(socket_keepalive);
DECLARE_int32(socket_keepalive_idle_s);
DECLARE_int32(socket_keepalive_interval_s);
DECLARE_int32(socket_keepalive_count);
DECLARE_int32(socket_recv_buffer_size);
DECLARE_int32(socket_send_buffer_size);
DECLARE_int32(socket_tcp_user_timeout_ms);
}

void EchoProcessHuluRequest(brpc::InputMessageBase* msg_base);

int main(int argc, char* argv[]) {
    testing::InitGoogleTest(&argc, argv);
    GFLAGS_NAMESPACE::ParseCommandLineFlags(&argc, &argv, true);
    brpc::Protocol dummy_protocol = 
                             { brpc::policy::ParseHuluMessage,
                               brpc::SerializeRequestDefault, 
                               brpc::policy::PackHuluRequest,
                               EchoProcessHuluRequest, EchoProcessHuluRequest,
                               nullptr, nullptr, nullptr,
                               brpc::CONNECTION_TYPE_ALL, "dummy_hulu" };
    EXPECT_EQ(0,  RegisterProtocol((brpc::ProtocolType)30, dummy_protocol));
    return RUN_ALL_TESTS();
}

struct WaitData {
    bthread_id_t id;
    int error_code;
    std::string error_text;

    WaitData() : id(INVALID_BTHREAD_ID), error_code(0) {}
};
int OnWaitIdReset(bthread_id_t id, void* data, int error_code,
                  const std::string& error_text) {
    static_cast<WaitData*>(data)->id = id;
    static_cast<WaitData*>(data)->error_code = error_code;
    static_cast<WaitData*>(data)->error_text = error_text;
    return bthread_id_unlock_and_destroy(id);
}

class SocketTest : public ::testing::Test{
protected:
    SocketTest(){
    };
    virtual ~SocketTest(){};
    virtual void SetUp() {
    };
    virtual void TearDown() {
    };
};

brpc::Socket* global_sock = nullptr;

class CheckRecycle : public brpc::SocketUser {
    void BeforeRecycle(brpc::Socket* s) {
        ASSERT_TRUE(global_sock);
        ASSERT_EQ(global_sock, s);
        global_sock = nullptr;
        delete this;
    }
};

// Acceptor::Join() returns as soon as Acceptor::BeforeRecycle() cleared
// _listened_fd, which Socket::BeforeRecycled() calls several statements before
// it closes the fd, so the fd may still be open when Join() returns.
void WaitForClosedFd(int fd) {
    for (int i = 0; i < 100 && fcntl(fd, F_GETFD) != -1; ++i) {
        bthread_usleep(10000);
    }
    ASSERT_EQ(-1, fcntl(fd, F_GETFD));
    ASSERT_EQ(EBADF, errno);
}

// Never hardcode a port in tests: it may be taken by another process or by
// another test in this binary, making the test fail for unrelated reasons.
// Listen on port 0 and ask the kernel which port it picked instead.
void ListenOnFreePort(butil::EndPoint* point, butil::fd_guard* listening_fd) {
    ASSERT_EQ(0, str2endpoint("127.0.0.1:0", point));
    listening_fd->reset(tcp_listen(*point));
    ASSERT_GT(*listening_fd, 0) << berror();
    ASSERT_EQ(0, butil::get_local_side(*listening_fd, point));
}

// Returns an EndPoint that nobody is listening on, for tests expecting
// ECONNREFUSED or starting to listen later on. The port is allocated by the
// kernel and released before returning.
void PickUnusedEndPoint(butil::EndPoint* point) {
    butil::fd_guard listening_fd;
    ASSERT_NO_FATAL_FAILURE(ListenOnFreePort(point, &listening_fd));
}

TEST_F(SocketTest, not_recycle_until_zero_nref) {
    std::cout << "sizeof(Socket)=" << sizeof(brpc::Socket) << std::endl;
    int fds[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
    brpc::SocketId id = 8888;
    butil::EndPoint dummy;
    ASSERT_EQ(0, str2endpoint("192.168.1.26:8080", &dummy));
    brpc::SocketOptions options;
    options.fd = fds[1];
    options.remote_side = dummy;
    options.user = new CheckRecycle;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    {
        brpc::SocketUniquePtr s;
        ASSERT_EQ(0, brpc::Socket::Address(id, &s));
        global_sock = s.get();
        ASSERT_TRUE(s.get());
        ASSERT_EQ(fds[1], s->fd());
        ASSERT_EQ(dummy, s->remote_side());
        ASSERT_EQ(id, s->id());
        ASSERT_EQ(0, s->SetFailed());
        ASSERT_EQ(s.get(), global_sock);
    }
    ASSERT_EQ((brpc::Socket*)nullptr, global_sock);
    close(fds[0]);

    brpc::SocketUniquePtr ptr;
    ASSERT_EQ(-1, brpc::Socket::Address(id, &ptr));
}

TEST_F(SocketTest, feedback_circuit_breaker) {
    brpc::SocketId id;
    brpc::SocketOptions options;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr s;
    ASSERT_EQ(0, brpc::Socket::Address(id, &s));
    ASSERT_FALSE(s->Failed());

    // First-isolation path: the breaker is not broken yet, so
    // FeedbackCircuitBreaker() runs OnCallEnd() and, once the error window
    // trips, SetFailed()s the socket. Feed a burst of errors until isolated.
    int failed_ec = 131;  // any non-zero, non-ELIMIT error code
    auto token = s->GetFeedbackToken();
    for (int i = 0; i < 4000 && !s->Failed(); ++i) {
        s->FeedbackCircuitBreaker(failed_ec, 1000/*latency_us*/, token);
    }
    ASSERT_TRUE(s->Failed());
    int isolated_before = s->isolated_times();
    ASSERT_GT(isolated_before, 0);

    // The socket is now circuit-broken. Further feedback only reaches it
    // through the load balancer's panic path, and must be a no-op: a
    // successful panic call must NOT resurrect it and a failing one must NOT
    // pile up extra isolations. This is what the broken() early-return in
    // FeedbackCircuitBreaker() guarantees (and it also avoids a SetFailed()
    // that could race with a concurrent Revive).
    auto panic = s->GetFeedbackToken();
    s->FeedbackCircuitBreaker(0, 1000, panic);          // panic-routed success
    s->FeedbackCircuitBreaker(failed_ec, 1000, panic);  // panic-routed failure
    EXPECT_TRUE(s->Failed());
    EXPECT_EQ(isolated_before, s->isolated_times());
}

TEST_F(SocketTest, feedback_admission_and_epoch) {
    brpc::SocketFeedback feedback;
    uint64_t old_epoch = feedback.epoch();
    ASSERT_NE(0u, old_epoch);
    ASSERT_TRUE(feedback.TryEnter(old_epoch));
    feedback.Close();
    EXPECT_EQ(0u, feedback.epoch());
    EXPECT_FALSE(feedback.drained());
    EXPECT_FALSE(feedback.TryEnter(old_epoch));
    EXPECT_FALSE(feedback.TryEnter(0));
    feedback.Leave();
    ASSERT_TRUE(feedback.drained());

    uint64_t next_epoch = feedback.closed_epoch();
    ASSERT_NE(old_epoch, next_epoch);
    ASSERT_TRUE(feedback.Open(next_epoch));
    EXPECT_FALSE(feedback.TryEnter(old_epoch));
    ASSERT_TRUE(feedback.TryEnter(next_epoch));
    feedback.Leave();

    feedback.Close();
    EXPECT_FALSE(feedback.Open(next_epoch));
    feedback.Retire();
    EXPECT_FALSE(feedback.Open(feedback.closed_epoch()));
    EXPECT_EQ(0u, feedback.epoch());
}

struct FeedbackDrainWaiter {
    brpc::SocketFeedback* feedback;
    bthread::CountdownEvent started;
    bthread::CountdownEvent finished;
    bool result{false};

    explicit FeedbackDrainWaiter(brpc::SocketFeedback* f) : feedback(f) {}
};

static void* WaitForFeedbackDrain(void* data) {
    auto* waiter = static_cast<FeedbackDrainWaiter*>(data);
    waiter->started.signal();
    waiter->result = waiter->feedback->WaitForDrain();
    waiter->finished.signal();
    return nullptr;
}

TEST_F(SocketTest, feedback_drain_waits_for_last_completion) {
    brpc::SocketFeedback feedback;
    uint64_t epoch = feedback.epoch();
    ASSERT_TRUE(feedback.TryEnter(epoch));
    ASSERT_TRUE(feedback.TryEnter(epoch));
    feedback.Close();
    int outstanding = 2;
    FeedbackDrainWaiter waiter(&feedback);
    bthread_t waiting;
    ASSERT_EQ(0, bthread_start_background(&waiting, nullptr,
                                          WaitForFeedbackDrain, &waiter));
    auto cleanup = butil::MakeScopeGuard([&] {
        while (outstanding > 0) {
            feedback.Leave();
            --outstanding;
        }
        feedback.Retire();
        // Also interrupt so a missing notification fails instead of hanging.
        bthread_stop(waiting);
        EXPECT_EQ(0, bthread_join(waiting, nullptr));
    });
    ASSERT_EQ(0, waiter.started.timed_wait(butil::seconds_from_now(5)));
    ASSERT_EQ(0, bthread_interrupt(waiting));
    EXPECT_EQ(ETIMEDOUT,
              waiter.finished.timed_wait(butil::milliseconds_from_now(100)));
    feedback.Leave();
    --outstanding;
    EXPECT_EQ(ETIMEDOUT,
              waiter.finished.timed_wait(butil::milliseconds_from_now(100)));
    feedback.Leave();
    --outstanding;
    ASSERT_EQ(0, waiter.finished.timed_wait(butil::seconds_from_now(5)));
    EXPECT_TRUE(waiter.result);
    EXPECT_TRUE(feedback.drained());
    // Draining alone does not publish recovery.
    EXPECT_EQ(0u, feedback.epoch());
}

TEST_F(SocketTest, feedback_retirement_cancels_drain_wait) {
    brpc::SocketFeedback feedback;
    ASSERT_TRUE(feedback.TryEnter(feedback.epoch()));
    feedback.Close();
    bool outstanding = true;
    FeedbackDrainWaiter waiter(&feedback);
    bthread_t waiting;
    ASSERT_EQ(0, bthread_start_background(&waiting, nullptr,
                                          WaitForFeedbackDrain, &waiter));
    auto cleanup = butil::MakeScopeGuard([&] {
        if (outstanding) {
            feedback.Leave();
        }
        feedback.Retire();
        bthread_stop(waiting);
        EXPECT_EQ(0, bthread_join(waiting, nullptr));
    });
    ASSERT_EQ(0, waiter.started.timed_wait(butil::seconds_from_now(5)));
    EXPECT_EQ(ETIMEDOUT,
              waiter.finished.timed_wait(butil::milliseconds_from_now(100)));
    feedback.Retire();
    ASSERT_EQ(0, waiter.finished.timed_wait(butil::seconds_from_now(5)));
    EXPECT_FALSE(waiter.result);
    EXPECT_FALSE(feedback.drained());
    EXPECT_FALSE(feedback.Open(feedback.closed_epoch()));
    feedback.Leave();
    outstanding = false;
}

TEST_F(SocketTest, feedback_drain_notification_races_with_wait_start) {
    for (int round = 0; round < 512; ++round) {
        SCOPED_TRACE(::testing::Message() << "round=" << round);
        brpc::SocketFeedback feedback;
        ASSERT_TRUE(feedback.TryEnter(feedback.epoch()));
        feedback.Close();
        bool outstanding = true;
        if (round % 2 == 0) {
            // A notification before the wait must not cause it to block.
            feedback.Leave();
            outstanding = false;
        }
        FeedbackDrainWaiter waiter(&feedback);
        bthread_t waiting;
        ASSERT_EQ(0, bthread_start_background(&waiting, nullptr,
                                              WaitForFeedbackDrain, &waiter));
        auto cleanup = butil::MakeScopeGuard([&] {
            if (outstanding) {
                feedback.Leave();
            }
            feedback.Retire();
            bthread_stop(waiting);
            EXPECT_EQ(0, bthread_join(waiting, nullptr));
        });
        if (outstanding) {
            feedback.Leave();
            outstanding = false;
        }
        ASSERT_EQ(0, waiter.finished.timed_wait(butil::seconds_from_now(5)));
        EXPECT_TRUE(waiter.result);
        EXPECT_TRUE(feedback.drained());
    }
}

TEST_F(SocketTest, pending_app_health_check_disables_feedback) {
    brpc::SocketOptions options;
    options.main_socket_mode = true;
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr main;
    ASSERT_EQ(0, brpc::Socket::Address(id, &main));
    auto cleanup = butil::MakeScopeGuard([&] { main->SetFailed(); });
    // Not holding an HC reference does not imply routing retirement.
    EXPECT_FALSE(main->HCEnabled());
    main->_ninflight_app_health_check.store(1, butil::memory_order_relaxed);
    EXPECT_FALSE(main->IsAvailable());
    EXPECT_FALSE(main->IsLogOff());
    EXPECT_EQ(0u, main->GetFeedbackToken().epoch);
    main->_ninflight_app_health_check.store(0, butil::memory_order_relaxed);
    EXPECT_NE(0u, main->GetFeedbackToken().epoch);
}

// No fd IO is needed: barriers control the probe and recovery publication.
class MainRecoveryUser : public brpc::SocketUser {
public:
    bthread::CountdownEvent probed;
    bthread::CountdownEvent allow_probe;
    bthread::CountdownEvent revived;
    bthread::CountdownEvent allow_revive;
    bthread::CountdownEvent recycled;
    butil::atomic<int> checks{0};
    bool hold_probe{false};
    bool hold_revive{false};
    bool fail_on_revive{false};
    butil::atomic<bool> probe_released{false};
    butil::atomic<bool> revive_released{false};

    void ReleaseProbe() {
        if (!probe_released.exchange(true)) {
            allow_probe.signal();
        }
    }
    void ReleaseRevive() {
        if (!revive_released.exchange(true)) {
            allow_revive.signal();
        }
    }

    int CheckHealth(brpc::Socket*) override {
        if (checks.fetch_add(1, butil::memory_order_relaxed) == 0) {
            probed.signal();
            if (hold_probe) {
                allow_probe.wait();
            }
            return 0;
        }
        return ESTOP;
    }

    void AfterRevived(brpc::Socket* socket) override {
        if (fail_on_revive) {
            socket->SetFailed();
        }
        revived.signal();
        if (hold_revive) {
            allow_revive.wait();
        }
    }

    void BeforeRecycle(brpc::Socket*) override { recycled.signal(); }
};

TEST_F(SocketTest, main_failure_recycles_without_caller_or_hc_reference) {
    for (int hc_interval : {-1, 1}) {
        SCOPED_TRACE(::testing::Message() << "hc_interval=" << hc_interval);
        MainRecoveryUser user;
        brpc::SocketOptions options;
        options.main_socket_mode = true;
        options.health_check_interval_s = hc_interval;
        options.user = &user;
        brpc::SocketId id;
        ASSERT_EQ(0, brpc::Socket::Create(options, &id));
        brpc::SocketUniquePtr main;
        ASSERT_EQ(0, brpc::Socket::Address(id, &main));
        if (hc_interval > 0) {
            main->ReleaseHCRelatedReference();
        }
        EXPECT_FALSE(main->HCEnabled());

        // Leave only the creation-time additional reference, with HC either
        // disabled from creation or already released by retirement. SetFailed
        // can recycle the Socket before its feedback scope guard calls Leave;
        // that final access must keep SharedPart alive independently.
        brpc::Socket* socket = main.get();
        main.reset();
        EXPECT_EQ(1, socket->nref());
        EXPECT_EQ(0, socket->SetFailed());
        // Do not dereference socket after SetFailed: its slot may be reused.
        EXPECT_EQ(0, user.recycled.timed_wait(butil::seconds_from_now(5)));
        EXPECT_EQ(-1, brpc::Socket::Status(id));
    }
}

static bool WaitForFeedbackEpoch(brpc::Socket* socket) {
    int64_t deadline = butil::cpuwide_time_us() + 2000000;
    while (socket->GetFeedbackToken().epoch == 0) {
        if (butil::cpuwide_time_us() >= deadline) {
            return false;
        }
        bthread_usleep(1000);
    }
    return true;
}

TEST_F(SocketTest, health_state_reset_preserves_recovery_stages) {
    for (bool main_socket_mode : {false, true}) {
        SCOPED_TRACE(::testing::Message()
                     << "main_socket_mode=" << main_socket_mode);
        MainRecoveryUser user;
        user.hold_probe = true;
        brpc::SocketOptions options;
        options.main_socket_mode = main_socket_mode;
        options.health_check_interval_s = 1;
        options.user = &user;
        brpc::SocketId id;
        ASSERT_EQ(0, brpc::Socket::Create(options, &id));
        brpc::SocketUniquePtr socket;
        ASSERT_EQ(0, brpc::Socket::Address(id, &socket));
        auto cleanup = butil::MakeScopeGuard([&] {
            user.ReleaseProbe();
            brpc::SocketUniquePtr retained;
            if (brpc::Socket::AddressFailedAsWell(id, &retained) >= 0) {
                retained->ReleaseHCRelatedReference();
                retained->SetFailed();
            }
            socket.reset();
            retained.reset();
            EXPECT_EQ(0, user.recycled.timed_wait(butil::seconds_from_now(5)));
        });
        ASSERT_NE(0u, socket->GetFeedbackToken().epoch);
        socket->_hc_count.store(5, butil::memory_order_relaxed);
        socket->AddRecentError();
        socket->AddRecentError();
        ASSERT_EQ(2, socket->recent_error_count());
        socket->SetLogOff();
        if (!main_socket_mode) {
            // IO recovery drains business references before resetting fields.
            socket.reset();
        }
        ASSERT_EQ(0, user.probed.timed_wait(butil::seconds_from_now(5)));
        ASSERT_GE(brpc::Socket::AddressFailedAsWell(id, &socket), 0);
        EXPECT_TRUE(socket->Failed());
        EXPECT_EQ(5, socket->health_check_count());
        // IO state was reset before probing. A main agent still exposes the
        // old health state until its probe succeeds and completions drain.
        EXPECT_EQ(main_socket_mode ? 2 : 0, socket->recent_error_count());
        EXPECT_EQ(main_socket_mode, socket->IsLogOff());

        user.ReleaseProbe();
        int64_t deadline = butil::cpuwide_time_us() + 2000000;
        while (socket->Failed() || socket->health_check_count() != 0 ||
               socket->GetFeedbackToken().epoch == 0) {
            ASSERT_LT(butil::cpuwide_time_us(), deadline);
            bthread_usleep(1000);
        }
        EXPECT_EQ(0, socket->recent_error_count());
        EXPECT_FALSE(socket->IsLogOff());
    }
}

TEST_F(SocketTest, old_and_panic_feedback_cannot_fail_revived_main) {
    MainRecoveryUser user;
    user.hold_probe = true;
    brpc::SocketOptions options;
    options.main_socket_mode = true;
    options.health_check_interval_s = 1;
    options.user = &user;
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr main;
    ASSERT_EQ(0, brpc::Socket::Address(id, &main));
    auto cleanup = butil::MakeScopeGuard([&] {
        user.ReleaseProbe();
        main->ReleaseHCRelatedReference();
        main->SetFailed();
        main.reset();
        EXPECT_EQ(0, user.recycled.timed_wait(butil::seconds_from_now(5)));
    });

    brpc::SocketFeedbackToken old = main->GetFeedbackToken();
    ASSERT_NE(0u, old.epoch);
    ASSERT_EQ(0, main->SetFailed());
    ASSERT_EQ(0, user.probed.timed_wait(butil::seconds_from_now(5)));
    brpc::SocketFeedbackToken panic = main->GetFeedbackToken();
    ASSERT_EQ(0u, panic.epoch);
    ASSERT_TRUE(main->Failed());
    // WaitAndReset must not reset the breaker before a successful probe.
    int isolated = main->isolated_times();
    main->FeedbackCircuitBreaker(131, 1000, old);
    EXPECT_EQ(isolated, main->isolated_times());

    user.ReleaseProbe();
    ASSERT_TRUE(WaitForFeedbackEpoch(main.get()));
    ASSERT_FALSE(main->Failed());
    ASSERT_NE(old.epoch, main->GetFeedbackToken().epoch);
    for (int i = 0; i < 4000; ++i) {
        main->FeedbackCircuitBreaker(131, 1000, old);
        main->FeedbackCircuitBreaker(131, 1000, panic);
    }
    EXPECT_FALSE(main->Failed());
    EXPECT_FALSE(main->IsLogOff());
    EXPECT_EQ(isolated, main->isolated_times());

    brpc::SocketFeedbackToken current = main->GetFeedbackToken();
    for (int i = 0; i < 4000 && !main->Failed(); ++i) {
        main->FeedbackCircuitBreaker(131, 1000, current);
    }
    EXPECT_TRUE(main->Failed());
    EXPECT_GT(main->isolated_times(), isolated);
}

static void TestIsolationAcrossRecovery(brpc::ConnectionType type,
                                       int error_code, bool panic,
                                       bool enable_circuit_breaker) {
    SCOPED_TRACE(::testing::Message()
                 << "circuit_breaker=" << enable_circuit_breaker);
    MainRecoveryUser user;
    user.hold_probe = true;
    brpc::SocketOptions options;
    options.main_socket_mode = true;
    options.health_check_interval_s = 1;
    options.user = &user;
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr main;
    ASSERT_EQ(0, brpc::Socket::Address(id, &main));
    auto cleanup = butil::MakeScopeGuard([&] {
        user.ReleaseProbe();
        main->ReleaseHCRelatedReference();
        main->SetFailed();
        main.reset();
        EXPECT_EQ(0, user.recycled.timed_wait(butil::seconds_from_now(5)));
    });

    brpc::SocketFeedbackToken token = main->GetFeedbackToken();
    ASSERT_EQ(0, main->SetFailed());
    ASSERT_EQ(0, user.probed.timed_wait(butil::seconds_from_now(5)));
    if (panic) {
        token = main->GetFeedbackToken();
        ASSERT_EQ(0u, token.epoch);
    }
    user.ReleaseProbe();
    ASSERT_TRUE(WaitForFeedbackEpoch(main.get()));
    ASSERT_NE(token.epoch, main->GetFeedbackToken().epoch);
    int isolated = main->isolated_times();

    // Exercise OnComplete itself: obsolete breaker samples are ignored, but
    // a connection failure or shutdown signal must still isolate the peer.
    // A separate sending socket avoids inheriting the agent's SocketUser.
    brpc::SocketId sending_id;
    brpc::SocketOptions sending_options;
    ASSERT_EQ(0, brpc::Socket::Create(sending_options, &sending_id));
    auto release_sending = butil::MakeScopeGuard([&] {
        brpc::Socket::SetFailed(sending_id);
    });
    brpc::Controller cntl;
    cntl._connection_type = type;
    auto& call = cntl._current_call;
    call.peer_id = id;
    call.feedback_token = enable_circuit_breaker
        ? token : brpc::SocketFeedbackToken();
    call.enable_circuit_breaker = enable_circuit_breaker;
    call.begin_time_us = butil::gettimeofday_us();
    ASSERT_EQ(0, brpc::Socket::Address(sending_id, &call.sending_sock));
    call.sending_sock->ShareStats(main.get());
    call.OnComplete(&cntl, error_code, false, true);
    EXPECT_TRUE(main->Failed());
    EXPECT_EQ(isolated + 1, main->isolated_times());
    EXPECT_EQ(0u, main->GetFeedbackToken().epoch);
    if (error_code == brpc::ELOGOFF) {
        EXPECT_TRUE(main->IsLogOff());
    }
}

TEST_F(SocketTest, connection_errors_and_logoff_isolate_across_recovery) {
    int errors[] = {ECONNREFUSED, brpc::ELOGOFF};
    for (auto type : {brpc::CONNECTION_TYPE_SINGLE,
                      brpc::CONNECTION_TYPE_POOLED,
                      brpc::CONNECTION_TYPE_SHORT}) {
        for (int error_code : errors) {
            for (bool panic : {false, true}) {
                SCOPED_TRACE(::testing::Message()
                             << "type=" << type << " error=" << error_code
                             << " panic=" << panic);
                ASSERT_NO_FATAL_FAILURE(
                    TestIsolationAcrossRecovery(type, error_code, panic, true));
                ASSERT_NO_FATAL_FAILURE(
                    TestIsolationAcrossRecovery(type, error_code, panic, false));
            }
        }
    }
}

class FailingConnection : public brpc::SocketConnection {
public:
    FailingConnection(int error, bool async) : error(error), async(async) {}

    void BeforeRecycle(brpc::Socket* socket) override {
        recycled_error = socket->_error_code;
    }
    int Connect(brpc::Socket*, const timespec*,
                int (*on_connect)(int, int, void*), void* data) override {
        ++connects;
        if (async && on_connect != nullptr) {
            callback = on_connect;
            callback_data = data;
            return 0;
        }
        errno = error;
        return -1;
    }
    void Complete() {
        if (callback != nullptr) {
            auto fn = callback;
            callback = nullptr;
            fn(-1, error, callback_data);
        }
    }
    ssize_t CutMessageIntoFileDescriptor(int, butil::IOBuf**, size_t) override {
        ADD_FAILURE() << "A failed connection must not write";
        return -1;
    }
    ssize_t CutMessageIntoSSLChannel(SSL*, butil::IOBuf**, size_t) override {
        ADD_FAILURE() << "A failed connection must not write";
        return -1;
    }

    const int error;
    const bool async;
    int connects = 0;
    int recycled_error = 0;
    int (*callback)(int, int, void*) = nullptr;
    void* callback_data = nullptr;
};

TEST_F(SocketTest, connect_einval_reports_retryable_connection_error) {
    for (bool async : {false, true}) {
        for (int error : {EINVAL, ECONNREFUSED, ECONNRESET}) {
            SCOPED_TRACE(::testing::Message() << "async=" << async << " error=" << error);
            FailingConnection connection(error, async);
            brpc::SocketOptions options;
            options.conn = &connection;
            brpc::SocketId id;
            ASSERT_EQ(0, brpc::Socket::Create(options, &id));
            brpc::SocketUniquePtr socket;
            ASSERT_EQ(0, brpc::Socket::Address(id, &socket));
            auto cleanup = butil::MakeScopeGuard([&] {
                connection.Complete();
                socket->SetFailed();
            });
            WaitData data;
            bthread_id_t wait_id;
            ASSERT_EQ(0, bthread_id_create2(&wait_id, &data, OnWaitIdReset));
            brpc::Socket::WriteOptions wopt;
            wopt.id_wait = wait_id;
            butil::IOBuf request;
            request.append("request");
            const int expected_error = error == EINVAL ? ECONNREFUSED : error;
            const int rc = socket->Write(&request, &wopt);
            const int write_error = errno;
            EXPECT_EQ(async ? 0 : -1, rc);
            if (async) {
                EXPECT_FALSE(socket->Failed());
                connection.Complete();
            } else {
                EXPECT_EQ(expected_error, write_error);
            }
            ASSERT_EQ(0, bthread_id_join(wait_id));
            EXPECT_TRUE(socket->Failed());
            EXPECT_EQ(expected_error, data.error_code);
            EXPECT_NE(std::string::npos, data.error_text.find(berror(error)));
            // Subsequent writes must conduct the same normalized socket error.
            request.append("another request");
            EXPECT_EQ(-1, socket->Write(&request));
            EXPECT_EQ(expected_error, errno);
            EXPECT_EQ(1, connection.connects);
        }
    }
}

TEST_F(SocketTest, connect_on_create_normalizes_einval) {
    FailingConnection connection(EINVAL, false);
    brpc::SocketOptions options;
    options.conn = &connection;
    options.connect_on_create = true;
    brpc::SocketId id;
    EXPECT_EQ(-1, brpc::Socket::Create(options, &id));
    EXPECT_EQ(ECONNREFUSED, errno);
    EXPECT_EQ(ECONNREFUSED, connection.recycled_error);
}

TEST_F(SocketTest, connect_einval_retries_but_request_einval_does_not) {
    class FailureInjector : public brpc::StreamCreator {
    public:
        FailingConnection connection{EINVAL, false};
        int attempts = 0;
        bool main_failed_on_retry = false;
        brpc::StreamUserData* OnCreatingStream(
                brpc::SocketUniquePtr* main, brpc::Controller* cntl) override {
            if (++attempts > 1) {
                main_failed_on_retry = (*main)->Failed();
            }
            // Seed the main's cached connection; Controller still obtains and
            // owns the sending socket through its normal derivation path.
            brpc::SocketUniquePtr socket;
            if ((*main)->GetSocket(brpc::CONNECTION_TYPE_SINGLE, &socket) != 0) {
                cntl->SetFailed("Fail to create test connection");
                return nullptr;
            }
            socket->set_conn(&connection);
            return nullptr;
        }
        void DestroyStreamCreator(brpc::Controller*) override {}
    };
    for (bool request_error : {false, true}) {
        SCOPED_TRACE(request_error);
        FailureInjector injector;
        brpc::ChannelOptions options;
        options.protocol = "baidu_std";
        options.connection_type = brpc::CONNECTION_TYPE_SINGLE;
        options.enable_circuit_breaker = false;
        options.max_retry = 1;
        options.timeout_ms = 5000;
        brpc::Channel channel;
        ASSERT_EQ(0, channel.Init("127.0.0.1:1", &options));
        brpc::SocketUniquePtr main;
        ASSERT_EQ(0, brpc::Socket::Address(channel._server_id, &main));
        // Retain the actual HC reference while preventing background probes
        // from masking the main socket's isolation or doing real network IO.
        const bool hc_ref_held = main->_is_hc_related_ref_held.exchange(false);
        auto restore_hc = butil::MakeScopeGuard([&] {
            main->_is_hc_related_ref_held.store(hc_ref_held);
        });
        if (request_error) {
            channel._pack_request = [](
                    butil::IOBuf*, brpc::SocketMessage**, uint64_t,
                    const google::protobuf::MethodDescriptor*, brpc::Controller* cntl,
                    const butil::IOBuf&, const brpc::Authenticator*) {
                // Model a connection failing independently before local
                // validation finishes, using the real RPC completion path.
                brpc::ControllerPrivateAccessor(cntl).get_sending_socket()->SetFailed(
                    ECONNRESET, "unrelated connection failure");
                cntl->SetFailed(EINVAL, "invalid local request");
            };
        }
        brpc::Controller cntl;
        cntl.set_stream_creator(&injector);
        test::HealthCheckRequest request;
        test::HealthCheckResponse response;
        test::HealthCheckTestService_Stub stub(&channel);
        stub.default_method(&cntl, &request, &response, nullptr);
        EXPECT_EQ(request_error ? EINVAL : ECONNREFUSED, cntl.ErrorCode())
            << cntl.ErrorText();
        EXPECT_EQ(request_error ? 0 : 1, cntl.retried_count());
        EXPECT_EQ(request_error ? 1 : 2, injector.attempts);
        EXPECT_EQ(request_error ? 0 : 2, injector.connection.connects);
        EXPECT_EQ(!request_error, injector.main_failed_on_retry);
        EXPECT_EQ(!request_error, main->Failed());
    }
}

static void TestLogOffWhileMainFailed(brpc::ConnectionType type,
                                    bool enable_circuit_breaker) {
    MainRecoveryUser user;
    user.hold_probe = true;
    brpc::SocketOptions options;
    options.main_socket_mode = true;
    options.health_check_interval_s = 1;
    options.user = &user;
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr main;
    ASSERT_EQ(0, brpc::Socket::Address(id, &main));
    auto cleanup = butil::MakeScopeGuard([&] {
        user.ReleaseProbe();
        main->ReleaseHCRelatedReference();
        main->SetFailed();
        main.reset();
        EXPECT_EQ(0, user.recycled.timed_wait(butil::seconds_from_now(5)));
    });
    ASSERT_EQ(0, main->SetFailed());
    ASSERT_EQ(0, user.probed.timed_wait(butil::seconds_from_now(5)));
    ASSERT_TRUE(main->Failed());
    ASSERT_FALSE(main->IsLogOff());
    int isolated = main->isolated_times();

    brpc::SocketOptions sending_options;
    brpc::SocketId sending_id;
    ASSERT_EQ(0, brpc::Socket::Create(sending_options, &sending_id));
    auto release_sending = butil::MakeScopeGuard([&] {
        brpc::Socket::SetFailed(sending_id);
    });
    brpc::Controller cntl;
    cntl._connection_type = type;
    auto& call = cntl._current_call;
    call.peer_id = id;
    call.enable_circuit_breaker = enable_circuit_breaker;
    call.feedback_token = main->GetFeedbackToken();
    ASSERT_EQ(0u, call.feedback_token.epoch);
    call.begin_time_us = butil::gettimeofday_us();
    ASSERT_EQ(0, brpc::Socket::Address(sending_id, &call.sending_sock));
    call.sending_sock->ShareStats(main.get());
    call.OnComplete(&cntl, brpc::ELOGOFF, false, true);
    EXPECT_TRUE(main->Failed());
    EXPECT_TRUE(main->IsLogOff());
    EXPECT_EQ(isolated, main->isolated_times());
    EXPECT_EQ(0u, main->GetFeedbackToken().epoch);
}

TEST_F(SocketTest, panic_logoff_is_recorded_while_main_failed) {
    for (auto type : {brpc::CONNECTION_TYPE_SINGLE,
                      brpc::CONNECTION_TYPE_POOLED,
                      brpc::CONNECTION_TYPE_SHORT}) {
        for (bool enable_circuit_breaker : {false, true}) {
            SCOPED_TRACE(::testing::Message()
                         << "type=" << type
                         << " circuit_breaker=" << enable_circuit_breaker);
            ASSERT_NO_FATAL_FAILURE(
                TestLogOffWhileMainFailed(type, enable_circuit_breaker));
        }
    }
}

struct HeldFailureNotification {
    bthread::CountdownEvent entered;
    bthread::CountdownEvent release;
    butil::atomic<bool> released{false};
    void Release() {
        if (!released.exchange(true)) {
            release.signal();
        }
    }
};

static int HoldFailureNotification(bthread_id_t id, void* data, int,
                                   const std::string&) {
    auto held = static_cast<HeldFailureNotification*>(data);
    held->entered.signal();
    held->release.wait();
    return bthread_id_unlock_and_destroy(id);
}

static void* FailMainSocket(void* data) {
    auto socket = static_cast<brpc::Socket*>(data);
    socket->SetFailed();
    return nullptr;
}

TEST_F(SocketTest, recovery_waits_for_failure_notification_not_business_refs) {
    MainRecoveryUser user;
    HeldFailureNotification held;
    brpc::SocketOptions options;
    options.main_socket_mode = true;
    options.health_check_interval_s = 1;
    options.user = &user;
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr main;
    ASSERT_EQ(0, brpc::Socket::Address(id, &main));
    bthread_id_t wait_id;
    ASSERT_EQ(0, bthread_id_create2(&wait_id, &held, HoldFailureNotification));
    main->NotifyOnFailed(wait_id);
    bthread_t failing;
    ASSERT_EQ(0, bthread_start_background(&failing, nullptr,
                                          FailMainSocket, main.get()));
    auto cleanup = butil::MakeScopeGuard([&] {
        held.Release();
        bthread_join(failing, nullptr);
        main->ReleaseHCRelatedReference();
        main->SetFailed();
        main.reset();
        EXPECT_EQ(0, user.recycled.timed_wait(butil::seconds_from_now(5)));
    });
    ASSERT_EQ(0, held.entered.timed_wait(butil::seconds_from_now(5)));
    ASSERT_EQ(0, user.probed.timed_wait(butil::seconds_from_now(5)));
    // HC has already probed successfully while this completion is paused. It
    // must wait for the notification and old additional-ref release to finish.
    EXPECT_EQ(ETIMEDOUT, user.revived.timed_wait(butil::milliseconds_from_now(100)));
    EXPECT_TRUE(main->Failed());
    EXPECT_EQ(0u, main->GetFeedbackToken().epoch);
    held.Release();
    ASSERT_TRUE(WaitForFeedbackEpoch(main.get()));
    EXPECT_FALSE(main->Failed());
    // The test still holds a business reference: recovery did not wait for it.
}

TEST_F(SocketTest, retirement_during_recovery_does_not_reopen_main) {
    MainRecoveryUser user;
    user.hold_revive = true;
    brpc::SocketOptions options;
    options.main_socket_mode = true;
    options.health_check_interval_s = 1;
    options.user = &user;
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr main;
    ASSERT_EQ(0, brpc::Socket::Address(id, &main));
    auto cleanup = butil::MakeScopeGuard([&] {
        user.ReleaseRevive();
        main->ReleaseHCRelatedReference();
        main.reset();
        EXPECT_EQ(0, user.recycled.timed_wait(butil::seconds_from_now(5)));
    });
    ASSERT_EQ(0, main->SetFailed());
    ASSERT_EQ(0, user.revived.timed_wait(butil::seconds_from_now(5)));
    // The version has become alive but the feedback epoch is not published.
    EXPECT_FALSE(main->Failed());
    EXPECT_EQ(0u, main->GetFeedbackToken().epoch);
    main->ReleaseHCRelatedReference();
    // Even if a racing recovery clears the recoverable logoff flag, routing
    // retirement remains permanent and cannot be bypassed by panic.
    main->_logoff_flag.store(false, butil::memory_order_relaxed);
    EXPECT_TRUE(main->IsLogOff());
    user.ReleaseRevive();
    // Once HC exits, only this test's reference should remain. Retirement
    // keeps the revived version alive but must release its additional ref;
    // cleanup below verifies that the socket can still be recycled.
    int64_t deadline = butil::cpuwide_time_us() + 2000000;
    while (main->nref() != 1 && butil::cpuwide_time_us() < deadline) {
        bthread_usleep(1000);
    }
    EXPECT_EQ(1, main->nref());
    EXPECT_FALSE(main->Failed());
    EXPECT_EQ(0u, main->GetFeedbackToken().epoch);
    EXPECT_TRUE(main->IsLogOff());
    EXPECT_FALSE(main->IsAvailable());
}

TEST_F(SocketTest, legacy_removal_during_revival_releases_additional_ref) {
    for (bool remove_before_revive : {true, false}) {
        SCOPED_TRACE(remove_before_revive);
        MainRecoveryUser user;
        user.hold_probe = true;
        user.hold_revive = true;
        brpc::SocketOptions options;
        options.health_check_interval_s = 1;
        options.user = &user;
        brpc::SocketId id;
        ASSERT_EQ(0, brpc::Socket::Create(options, &id));
        brpc::SocketUniquePtr held;
        ASSERT_EQ(0, brpc::Socket::Address(id, &held));
        brpc::Socket* socket = held.get();
        auto cleanup = butil::MakeScopeGuard([&] {
            user.ReleaseProbe();
            user.ReleaseRevive();
            brpc::SocketUniquePtr remaining;
            if (brpc::Socket::AddressFailedAsWell(id, &remaining) >= 0) {
                remaining->ReleaseAdditionalReference();
                remaining->ReleaseHCRelatedReference();
                remaining->SetFailed();
            }
            held.reset();
            remaining.reset();
            EXPECT_EQ(0, user.recycled.timed_wait(butil::seconds_from_now(5)));
        });
        ASSERT_EQ(0, socket->SetFailed());
        held.reset();  // Let legacy WaitAndReset drain to its two HC references.
        ASSERT_EQ(0, user.probed.timed_wait(butil::seconds_from_now(5)));
        ASSERT_EQ(2, socket->nref());
        if (remove_before_revive) {
            EXPECT_EQ(-1, socket->ReleaseAdditionalReference());
            user.ReleaseProbe();
            // Keep the owner's HC reference: the base's permanent removal
            // state, rather than a low refcount, must prevent revival.
            const int64_t deadline = butil::cpuwide_time_us() + 2000000;
            while (socket->nref() != 1 && butil::cpuwide_time_us() < deadline) {
                bthread_usleep(1000);
            }
            EXPECT_EQ(1, socket->nref());
            EXPECT_TRUE(socket->Failed());
            EXPECT_EQ(ETIMEDOUT, user.revived.timed_wait(
                                    butil::milliseconds_from_now(1)));
        } else {
            user.ReleaseProbe();
            ASSERT_EQ(0, user.revived.timed_wait(butil::seconds_from_now(5)));
            EXPECT_EQ(3, socket->nref());
            EXPECT_EQ(0, socket->ReleaseAdditionalReference());
        }
        socket->ReleaseHCRelatedReference();
        user.ReleaseRevive();
        // No business references remain; a leaked additional ref would keep
        // the socket alive even after both HC references have been released.
        EXPECT_EQ(0, user.recycled.timed_wait(butil::seconds_from_now(5)));
        EXPECT_EQ(-1, brpc::Socket::Status(id));
    }
}

TEST_F(SocketTest, interrupted_feedback_drain_does_not_stop_health_check) {
    class InterruptedRecoveryUser : public MainRecoveryUser {
    public:
        bthread_t first_probe = 0;
        int CheckHealth(brpc::Socket*) override {
            if (checks.fetch_add(1, butil::memory_order_relaxed) == 0) {
                first_probe = bthread_self();
                EXPECT_EQ(0, bthread_stop(first_probe));
                probed.signal();
            }
            return 0;
        }
    } user;
    HeldFailureNotification held;
    brpc::SocketOptions options;
    options.main_socket_mode = true;
    options.health_check_interval_s = 1;
    options.user = &user;
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr main;
    ASSERT_EQ(0, brpc::Socket::Address(id, &main));
    bthread_id_t wait_id;
    ASSERT_EQ(0, bthread_id_create2(&wait_id, &held, HoldFailureNotification));
    main->NotifyOnFailed(wait_id);
    bthread_t failing;
    ASSERT_EQ(0, bthread_start_background(&failing, nullptr,
                                          FailMainSocket, main.get()));
    auto cleanup = butil::MakeScopeGuard([&] {
        held.Release();
        bthread_join(failing, nullptr);
        main->ReleaseHCRelatedReference();
        main->SetFailed();
        main.reset();
        EXPECT_EQ(0, user.recycled.timed_wait(butil::seconds_from_now(5)));
    });
    ASSERT_EQ(0, held.entered.timed_wait(butil::seconds_from_now(5)));
    ASSERT_EQ(0, user.probed.timed_wait(butil::seconds_from_now(5)));
    EXPECT_EQ(ETIMEDOUT, user.revived.timed_wait(butil::milliseconds_from_now(100)));
    EXPECT_TRUE(main->Failed());
    held.Release();
    ASSERT_TRUE(WaitForFeedbackEpoch(main.get()));
    ASSERT_EQ(0, bthread_join(user.first_probe, nullptr));
    EXPECT_EQ(1, user.checks.load(butil::memory_order_relaxed));
    EXPECT_FALSE(main->Failed());
}

TEST_F(SocketTest, local_einval_does_not_isolate_main_after_unrelated_failure) {
    for (auto type : {brpc::CONNECTION_TYPE_SINGLE,
                      brpc::CONNECTION_TYPE_POOLED,
                      brpc::CONNECTION_TYPE_SHORT}) {
        for (int socket_error : {0, EINVAL, ECONNRESET}) {
            for (bool responded : {false, true}) {
                SCOPED_TRACE(::testing::Message() << "type=" << type
                             << " socket_error=" << socket_error
                             << " responded=" << responded);
                brpc::SocketOptions options;
                options.main_socket_mode = true;
                brpc::SocketId id;
                ASSERT_EQ(0, brpc::Socket::Create(options, &id));
                brpc::SocketUniquePtr main;
                ASSERT_EQ(0, brpc::Socket::Address(id, &main));
                auto cleanup = butil::MakeScopeGuard([&] { main->SetFailed(); });
                brpc::Controller cntl;
                cntl._connection_type = type;
                auto& call = cntl._current_call;
                call.peer_id = id;
                ASSERT_EQ(0, main->GetSocket(type, &call.sending_sock));
                if (socket_error != 0) {
                    ASSERT_EQ(0, call.sending_sock->SetFailed(socket_error, "test failure"));
                }
                call.OnComplete(&cntl, EINVAL, responded, true);
                EXPECT_FALSE(main->Failed());
            }
        }
    }
}

TEST_F(SocketTest, pooled_socket_cannot_derive_another_sub_socket) {
    brpc::SocketOptions options;
    options.main_socket_mode = true;
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr main;
    brpc::SocketUniquePtr pooled;
    brpc::SocketUniquePtr nested;
    ASSERT_EQ(0, brpc::Socket::Address(id, &main));
    auto cleanup = butil::MakeScopeGuard([&] {
        if (nested) {
            nested->SetFailed();
        }
        if (pooled) {
            pooled->SetFailed();
        }
        main->SetFailed();
    });
    ASSERT_EQ(0, main->GetSocket(brpc::CONNECTION_TYPE_POOLED, &pooled));
    EXPECT_EQ(brpc::CONNECTION_TYPE_POOLED, pooled->connection_type());
    EXPECT_EQ(-1, pooled->GetSocket(brpc::CONNECTION_TYPE_SHORT, &nested));
}

TEST_F(SocketTest, removal_before_probe_success_cannot_restore_additional_ref) {
    MainRecoveryUser user;
    user.hold_probe = true;
    brpc::SocketOptions options;
    options.main_socket_mode = true;
    options.health_check_interval_s = 1;
    options.user = &user;
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr main;
    ASSERT_EQ(0, brpc::Socket::Address(id, &main));
    auto cleanup = butil::MakeScopeGuard([&] {
        user.ReleaseProbe();
        main->ReleaseHCRelatedReference();
        main.reset();
        EXPECT_EQ(0, user.recycled.timed_wait(butil::seconds_from_now(5)));
    });
    ASSERT_EQ(0, main->SetFailed());
    ASSERT_EQ(0, user.probed.timed_wait(butil::seconds_from_now(5)));
    // Match SocketMap's removal order. Even though the previous failure has
    // already released the additional ref, removal must close recovery first.
    EXPECT_EQ(-1, main->ReleaseAdditionalReference());
    // Retirement precedes releasing SocketMap's HC reference. Clearing the
    // recoverable logoff flag must not undo the feedback gate's retirement.
    EXPECT_TRUE(main->HCEnabled());
    main->_logoff_flag.store(false, butil::memory_order_relaxed);
    EXPECT_TRUE(main->IsLogOff());
    EXPECT_FALSE(main->IsAvailable());
    EXPECT_EQ(0u, main->GetFeedbackToken().epoch);
    main->ReleaseHCRelatedReference();
    user.ReleaseProbe();
    EXPECT_EQ(ETIMEDOUT, user.revived.timed_wait(butil::milliseconds_from_now(100)));
    EXPECT_TRUE(main->Failed());
    EXPECT_TRUE(main->IsLogOff());
    EXPECT_EQ(0u, main->GetFeedbackToken().epoch);
}

TEST_F(SocketTest, failure_in_after_revived_does_not_publish_old_epoch) {
    MainRecoveryUser user;
    user.fail_on_revive = true;
    brpc::SocketOptions options;
    options.main_socket_mode = true;
    options.health_check_interval_s = 1;
    options.user = &user;
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr main;
    ASSERT_EQ(0, brpc::Socket::Address(id, &main));
    auto cleanup = butil::MakeScopeGuard([&] {
        main->ReleaseHCRelatedReference();
        main.reset();
        EXPECT_EQ(0, user.recycled.timed_wait(butil::seconds_from_now(5)));
    });
    ASSERT_EQ(0, main->SetFailed());
    ASSERT_EQ(0, user.revived.timed_wait(butil::seconds_from_now(5)));
    EXPECT_TRUE(main->Failed());
    EXPECT_EQ(0u, main->GetFeedbackToken().epoch);
    EXPECT_EQ(2, main->isolated_times());
}

butil::atomic<int> winner_count(0);
const int AUTH_ERR = -9;

void* auth_fighter(void* arg) {
    bthread_usleep(10000);
    int auth_error = 0;
    brpc::Socket* s = (brpc::Socket*)arg;
    if (s->FightAuthentication(&auth_error) == 0) {
        winner_count.fetch_add(1);
        s->SetAuthentication(AUTH_ERR);
    } else {
        EXPECT_EQ(AUTH_ERR, auth_error);        
    }
    return nullptr;
}

TEST_F(SocketTest, authentication) {
    brpc::SocketId id;
    brpc::SocketOptions options;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr s;
    ASSERT_EQ(0, brpc::Socket::Address(id, &s));
    
    bthread_t th[64];
    for (size_t i = 0; i < ARRAY_SIZE(th); ++i) {
        ASSERT_EQ(0, bthread_start_urgent(&th[i], nullptr, auth_fighter, s.get()));
    }
    for (size_t i = 0; i < ARRAY_SIZE(th); ++i) {
        ASSERT_EQ(0, bthread_join(th[i], nullptr));
    }
    // Only one fighter wins
    ASSERT_EQ(1, winner_count.load());

    // Fight after signal is OK
    int auth_error = 0;
    ASSERT_NE(0, s->FightAuthentication(&auth_error));
    ASSERT_EQ(AUTH_ERR, auth_error);
    // Socket has been `SetFailed' when authentication failed
    ASSERT_TRUE(brpc::Socket::Address(s->id(), nullptr));
}

static butil::atomic<int> g_called_seq(1);
class MyMessage : public brpc::SocketMessage {
public:
    MyMessage(const char* str, size_t len, int* called = nullptr)
        : _str(str), _len(len), _called(called) {}
private:
    butil::Status AppendAndDestroySelf(butil::IOBuf* out_buf, brpc::Socket*) {
        out_buf->append(_str, _len);
        if (_called) {
            *_called = g_called_seq.fetch_add(1, butil::memory_order_relaxed);
        }
        delete this;
        return butil::Status::OK();
    };
    const char* _str;
    size_t _len;
    int* _called;
};

class MyErrorMessage : public brpc::SocketMessage {
public:
    explicit MyErrorMessage(const butil::Status& st) : _status(st) {}
private:
    butil::Status AppendAndDestroySelf(butil::IOBuf*, brpc::Socket*) {
        butil::Status st = _status;
        delete this;
        return st;
    };
    butil::Status _status;
};

TEST_F(SocketTest, single_threaded_write) {
    int fds[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
    brpc::SocketId id = 8888;
    butil::EndPoint dummy;
    ASSERT_EQ(0, str2endpoint("192.168.1.26:8080", &dummy));
    brpc::SocketOptions options;
    options.fd = fds[1];
    options.remote_side = dummy;
    options.user = new CheckRecycle;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    {
        brpc::SocketUniquePtr s;
        ASSERT_EQ(0, brpc::Socket::Address(id, &s));
        global_sock = s.get();
        ASSERT_TRUE(s.get());
        ASSERT_EQ(fds[1], s->fd());
        ASSERT_EQ(dummy, s->remote_side());
        ASSERT_EQ(id, s->id());
        const int BATCH = 5;
        for (size_t i = 0; i < 20; ++i) {
            char buf[32 * BATCH];
            size_t len = snprintf(buf, sizeof(buf), "hello world! %lu", i);
            if (i % 4 == 0) {
                brpc::SocketMessagePtr<MyMessage> msg(new MyMessage(buf, len));
                ASSERT_EQ(0, s->Write(msg));
            } else if (i % 4 == 1) {
                brpc::SocketMessagePtr<MyErrorMessage> msg(
                    new MyErrorMessage(butil::Status(EINVAL, "Invalid input")));
                bthread_id_t wait_id;
                WaitData data;
                ASSERT_EQ(0, bthread_id_create2(&wait_id, &data, OnWaitIdReset));
                brpc::Socket::WriteOptions wopt;
                wopt.id_wait = wait_id;
                ASSERT_EQ(0, s->Write(msg, &wopt));
                ASSERT_EQ(0, bthread_id_join(wait_id));
                ASSERT_EQ(wait_id.value, data.id.value);
                ASSERT_EQ(EINVAL, data.error_code);
                ASSERT_EQ("Invalid input", data.error_text);
                continue;
            } else if (i % 4 == 2) {
                int seq[BATCH] = {};
                brpc::SocketMessagePtr<MyMessage> msgs[BATCH];
                // re-print the buffer.
                len = 0;
                for (int j = 0; j < BATCH; ++j) {
                    if (j % 2 == 0) {
                        // Empty message, should be skipped.
                        msgs[j].reset(new MyMessage(buf+len, 0, &seq[j]));
                    } else {
                        size_t sub_len = snprintf(
                            buf+len, sizeof(buf)-len, "hello world! %lu.%d", i, j);
                        msgs[j].reset(new MyMessage(buf+len, sub_len, &seq[j]));
                        len += sub_len;
                    }
                }
                for (size_t i = 0; i < BATCH; ++i) {
                    ASSERT_EQ(0, s->Write(msgs[i]));
                }
                for (int j = 1; j < BATCH; ++j) {
                    ASSERT_LT(seq[j-1], seq[j]) << "j=" << j;
                }
            } else {
                butil::IOBuf src;
                src.append(buf);
                ASSERT_EQ(len, src.length());
                ASSERT_EQ(0, s->Write(&src));
                ASSERT_TRUE(src.empty());
            }
            char dest[sizeof(buf)];
            ASSERT_EQ(len, (size_t)read(fds[0], dest, sizeof(dest)));
            ASSERT_EQ(0, memcmp(buf, dest, len));
        }
        ASSERT_EQ(0, s->SetFailed());
    }
    ASSERT_EQ((brpc::Socket*)nullptr, global_sock);
    close(fds[0]);
}

void EchoProcessHuluRequest(brpc::InputMessageBase* msg_base) {
    brpc::DestroyingPtr<brpc::policy::MostCommonMessage> msg(
        static_cast<brpc::policy::MostCommonMessage*>(msg_base));
    butil::IOBuf buf;
    buf.append(msg->meta);
    buf.append(msg->payload);
    ASSERT_EQ(0, msg->socket()->Write(&buf));
}

class MyConnect : public brpc::AppConnect {
public:
    MyConnect() : _done(nullptr), _data(nullptr), _called_start_connect(false) {}
    void StartConnect(const brpc::Socket*,
                      void (*done)(int err, void* data),
                      void* data) {
        LOG(INFO) << "Start application-level connect";
        _done = done;
        _data = data;
        _called_start_connect = true;
    }
    void StopConnect(brpc::Socket*) {
        LOG(INFO) << "Stop application-level connect";
    }
    void MakeConnectDone() {
        _done(0, _data);
    }
    bool is_start_connect_called() const { return _called_start_connect; }
private:
    void (*_done)(int err, void* data);
    void* _data;
    bool _called_start_connect; 
};

TEST_F(SocketTest, derived_sockets_inherit_only_configured_app_connect) {
    for (bool custom_connect : {false, true}) {
        SCOPED_TRACE(::testing::Message() << "custom_connect=" << custom_connect);
        brpc::SocketOptions options;
        options.main_socket_mode = true;
        if (custom_connect) {
            options.app_connect = std::make_shared<MyConnect>();
        }
        brpc::SocketId id;
        ASSERT_EQ(0, brpc::Socket::Create(options, &id));
        brpc::SocketUniquePtr main;
        ASSERT_EQ(0, brpc::Socket::Address(id, &main));
        auto cleanup = butil::MakeScopeGuard([&] { main->SetFailed(); });
        if (!custom_connect) {
            // Model a connector generated by RDMA/URMA without requiring
            // transport hardware. It is runtime state, absent from options.
            main->_app_connect = std::make_shared<MyConnect>();
        }
        for (brpc::ConnectionType type : {brpc::CONNECTION_TYPE_SINGLE,
                                         brpc::CONNECTION_TYPE_SHORT,
                                         brpc::CONNECTION_TYPE_POOLED,
                                         brpc::CONNECTION_TYPE_UNKNOWN}) {
            SCOPED_TRACE(::testing::Message() << "connection_type=" << type);
            // UNKNOWN exercises the separate cache used by agent sockets.
            auto get_socket = [&](brpc::SocketUniquePtr* out) {
                return type == brpc::CONNECTION_TYPE_UNKNOWN
                        ? main->GetAgentSocket(out, nullptr)
                        : main->GetSocket(type, out);
            };
            brpc::SocketUniquePtr old_socket;
            brpc::SocketUniquePtr new_socket;
            auto cleanup_subs = butil::MakeScopeGuard([&] {
                for (brpc::Socket* sub : {old_socket.get(), new_socket.get()}) {
                    if (sub != nullptr) {
                        sub->SetFailed();
                        if (type == brpc::CONNECTION_TYPE_POOLED) {
                            EXPECT_EQ(0, sub->ReturnToPool());
                        }
                    }
                }
            });
            ASSERT_EQ(0, get_socket(&old_socket));
            EXPECT_EQ(options.app_connect, old_socket->_app_connect);
            ASSERT_EQ(0, old_socket->SetFailed());
            // Keep the old connection alive while its replacement is created,
            // as happens when a failed connection still has a pending handshake.
            ASSERT_EQ(0, get_socket(&new_socket));
            EXPECT_NE(old_socket->id(), new_socket->id());
            EXPECT_EQ(options.app_connect, new_socket->_app_connect);
        }
    }
}

TEST_F(SocketTest, peek_single_socket_does_not_create_or_revive) {
    brpc::SocketOptions options;
    options.main_socket_mode = true;
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr main;
    ASSERT_EQ(0, brpc::Socket::Address(id, &main));
    auto cleanup = butil::MakeScopeGuard([&] { main->SetFailed(); });

    brpc::SocketUniquePtr peek;
    EXPECT_EQ(-1, main->PeekSingleSocket(&peek));
    EXPECT_EQ(brpc::INVALID_SOCKET_ID, main->_single_socket_id.load());
    brpc::SocketUniquePtr first;
    ASSERT_EQ(0, main->GetSocket(brpc::CONNECTION_TYPE_SINGLE, &first));
    ASSERT_EQ(0, main->PeekSingleSocket(&peek));
    EXPECT_EQ(first->id(), peek->id());
    peek.reset();

    ASSERT_EQ(0, first->SetFailed());
    EXPECT_EQ(-1, main->PeekSingleSocket(&peek));
    EXPECT_EQ(first->id(), main->_single_socket_id.load());
    brpc::SocketUniquePtr replacement;
    ASSERT_EQ(0, main->GetSocket(brpc::CONNECTION_TYPE_SINGLE, &replacement));
    EXPECT_NE(first->id(), replacement->id());
    ASSERT_EQ(0, main->PeekSingleSocket(&peek));
    EXPECT_EQ(replacement->id(), peek->id());
}

TEST_F(SocketTest, agent_socket_validation_recycles_rejected_connections) {
    class SocketValidator : public brpc::SocketUser {
    public:
        int checks = 0;
        brpc::SocketId rejected_new_id = brpc::INVALID_SOCKET_ID;

        static bool Check(brpc::Socket* socket) {
            // Derived sockets use InputMessenger as their SocketUser.
            brpc::SocketUniquePtr main;
            if (brpc::Socket::Address(socket->main_socket_id(), &main) != 0) {
                ADD_FAILURE() << "Cannot address the connection's main socket";
                return true;
            }
            auto* validator = static_cast<SocketValidator*>(main->user());
            ++validator->checks;
            if (validator->checks == 2) {
                validator->rejected_new_id = socket->id();
            }
            // Reject the cached connection and the first fresh candidate.
            return validator->checks > 2;
        }
    } validator;
    brpc::SocketOptions options;
    options.main_socket_mode = true;
    options.user = &validator;
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr main;
    ASSERT_EQ(0, brpc::Socket::Address(id, &main));
    auto cleanup = butil::MakeScopeGuard([&] {
        if (main != nullptr) {
            main->SetFailed();
        }
    });

    brpc::SocketUniquePtr single;
    brpc::SocketUniquePtr old_agent;
    brpc::SocketUniquePtr replacement;
    ASSERT_EQ(0, main->GetSocket(brpc::CONNECTION_TYPE_SINGLE, &single));
    ASSERT_EQ(0, main->GetAgentSocket(&old_agent, nullptr));
    brpc::SocketId single_id = single->id();
    brpc::SocketId old_agent_id = old_agent->id();
    ASSERT_NE(single_id, old_agent_id);

    ASSERT_EQ(0, main->GetAgentSocket(&replacement, SocketValidator::Check));
    ASSERT_EQ(3, validator.checks);
    EXPECT_EQ(-1, brpc::Socket::Status(validator.rejected_new_id));
    // Rejecting a cached connection releases cache ownership, but must let
    // an existing caller finish. Its final reference then recycles it.
    EXPECT_FALSE(old_agent->Failed());
    old_agent.reset();
    EXPECT_EQ(-1, brpc::Socket::Status(old_agent_id));

    brpc::SocketId replacement_id = replacement->id();
    ASSERT_EQ(0, main->GetAgentSocket(&replacement, SocketValidator::Check));
    EXPECT_EQ(4, validator.checks);
    EXPECT_EQ(replacement_id, replacement->id());
    ASSERT_EQ(0, main->GetSocket(brpc::CONNECTION_TYPE_SINGLE, &single));
    EXPECT_EQ(single_id, single->id());

    // Recycling the main socket releases both independent cache references.
    single.reset();
    replacement.reset();
    ASSERT_EQ(0, main->SetFailed());
    main.reset();
    EXPECT_EQ(-1, brpc::Socket::Status(single_id));
    EXPECT_EQ(-1, brpc::Socket::Status(replacement_id));
}

TEST_F(SocketTest, single_threaded_connect_and_write) {
    // FIXME(gejun): Messenger has to be new otherwise quitting may crash.
    // It is intentionally never deleted; mark it so it is not a reported leak.
    brpc::Acceptor* messenger = new brpc::Acceptor;
    ANNOTATE_LEAKING_OBJECT_PTR(messenger);
    const brpc::InputMessageHandler pairs[] = {
        { brpc::policy::ParseHuluMessage, 
          EchoProcessHuluRequest, nullptr, nullptr, "dummy_hulu" }
    };

    butil::EndPoint point;
    butil::fd_guard listening_fd_guard;
    ASSERT_NO_FATAL_FAILURE(ListenOnFreePort(&point, &listening_fd_guard));
    // `StartAccept' takes over the fd below.
    const int listening_fd = listening_fd_guard.release();
    ASSERT_EQ(0, butil::make_non_blocking(listening_fd));
    ASSERT_EQ(0, messenger->AddHandler(pairs[0]));
    ASSERT_EQ(0, messenger->StartAccept(listening_fd, -1, nullptr, false));

    brpc::SocketId id = 8888;
    brpc::SocketOptions options;
    options.remote_side = point;
    std::shared_ptr<MyConnect> my_connect = std::make_shared<MyConnect>();
    options.app_connect = my_connect;
    options.user = new CheckRecycle;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    {
        brpc::SocketUniquePtr s;
        ASSERT_EQ(0, brpc::Socket::Address(id, &s));
        global_sock = s.get();
        ASSERT_TRUE(s.get());
        ASSERT_EQ(-1, s->fd());
        ASSERT_EQ(butil::EndPoint(), s->local_side());
        ASSERT_EQ(point, s->remote_side());
        ASSERT_EQ(id, s->id());
        for (size_t i = 0; i < 20; ++i) {
            char buf[64];
            const size_t meta_len = 4;
            *(uint32_t*)(buf + 12) = *(uint32_t*)"Meta";
            const size_t len = snprintf(buf + 12 + meta_len,
                                        sizeof(buf) - 12 - meta_len,
                                        "hello world! %lu", i);
            memcpy(buf, "HULU", 4);
            // HULU uses host byte order directly...
            *(uint32_t*)(buf + 4) = len + meta_len;
            *(uint32_t*)(buf + 8) = meta_len;

            int called = 0;
            if (i % 2 == 0) {
                brpc::SocketMessagePtr<MyMessage> msg(
                    new MyMessage(buf, 12 + meta_len + len, &called));
                ASSERT_EQ(0, s->Write(msg));
            } else {
                butil::IOBuf src;
                src.append(buf, 12 + meta_len + len);
                ASSERT_EQ(12 + meta_len + len, src.length());
                ASSERT_EQ(0, s->Write(&src));
                ASSERT_TRUE(src.empty());
            }
            if (i == 0) {
                // connection needs to be established at first time.
                // Should be intentionally blocked in app_connect.
                bthread_usleep(10000);
                ASSERT_TRUE(my_connect->is_start_connect_called());
                ASSERT_LT(0, s->fd()); // already tcp connected
                ASSERT_EQ(0, called); // request is not serialized yet.
                my_connect->MakeConnectDone();
                ASSERT_LT(0, called); // serialized
            }
            int64_t start_time = butil::cpuwide_time_us();
            while (s->fd() < 0) {
                bthread_usleep(1000);
                ASSERT_LT(butil::cpuwide_time_us(), start_time + 1000000L) << "Too long!";
            }
#if defined(OS_LINUX)
            ASSERT_EQ(0, bthread_fd_wait(s->fd(), EPOLLIN));
#elif defined(OS_MACOSX)
            ASSERT_EQ(0, bthread_fd_wait(s->fd(), EVFILT_READ));
#endif
            char dest[sizeof(buf)];
            ASSERT_EQ(meta_len + len, (size_t)read(s->fd(), dest, sizeof(dest)));
            ASSERT_EQ(0, memcmp(buf + 12, dest, meta_len + len));
        }
        ASSERT_EQ(0, s->SetFailed());
    }
    ASSERT_EQ((brpc::Socket*)nullptr, global_sock);
    // The id is invalid.
    brpc::SocketUniquePtr ptr;
    ASSERT_EQ(-1, brpc::Socket::Address(id, &ptr));

    messenger->StopAccept(0);
    messenger->Join();
    ASSERT_EQ(-1, messenger->listened_fd());
    ASSERT_NO_FATAL_FAILURE(WaitForClosedFd(listening_fd));

    // The socket object is likely to be reused,
    // and the local side should be initialized.
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr s;
    ASSERT_EQ(0, brpc::Socket::Address(id, &s));
    ASSERT_TRUE(s.get());
    ASSERT_EQ(-1, s->fd());
    ASSERT_EQ(butil::EndPoint(), s->local_side());
    ASSERT_EQ(point, s->remote_side());
}

#define NUMBER_WIDTH 16

struct WriterArg {
    size_t times;
    size_t offset;
    brpc::SocketId socket_id;
};

void* FailedWriter(void* void_arg) {
    WriterArg* arg = static_cast<WriterArg*>(void_arg);
    brpc::SocketUniquePtr sock;
    if (brpc::Socket::Address(arg->socket_id, &sock) < 0) {
        printf("Fail to address SocketId=%" PRIu64 "\n", arg->socket_id);
        return nullptr;
    }
    char buf[32];
    for (size_t i = 0; i < arg->times; ++i) {
        bthread_id_t id;
        EXPECT_EQ(0, bthread_id_create(&id, nullptr, nullptr));
        snprintf(buf, sizeof(buf), "%0" BAIDU_SYMBOLSTR(NUMBER_WIDTH) "lu",
                 i + arg->offset);
        butil::IOBuf src;
        src.append(buf);
        brpc::Socket::WriteOptions wopt;
        wopt.id_wait = id;
        sock->Write(&src, &wopt);
        EXPECT_EQ(0, bthread_id_join(id));
        // Only the first connect can see ECONNREFUSED and then
        // calls `SetFailed' making others' error_code=EINVAL
        //EXPECT_EQ(ECONNREFUSED, error_code);
    }
    return nullptr;
}

TEST_F(SocketTest, fail_to_connect) {
    const size_t REP = 10;
    butil::EndPoint point/*not listened*/;
    ASSERT_NO_FATAL_FAILURE(PickUnusedEndPoint(&point));
    brpc::SocketId id = 8888;
    brpc::SocketOptions options;
    options.remote_side = point;
    options.user = new CheckRecycle;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    {
        brpc::SocketUniquePtr s;
        ASSERT_EQ(0, brpc::Socket::Address(id, &s));
        global_sock = s.get();
        ASSERT_TRUE(s.get());
        ASSERT_EQ(-1, s->fd());
        ASSERT_EQ(point, s->remote_side());
        ASSERT_EQ(id, s->id());
        pthread_t th[8];
        WriterArg args[ARRAY_SIZE(th)];
        for (size_t i = 0; i < ARRAY_SIZE(th); ++i) {
            args[i].times = REP;
            args[i].offset = i * REP;
            args[i].socket_id = id;
            ASSERT_EQ(0, pthread_create(&th[i], nullptr, FailedWriter, &args[i]));
        }
        for (size_t i = 0; i < ARRAY_SIZE(th); ++i) {
            ASSERT_EQ(0, pthread_join(th[i], nullptr));
        }
        ASSERT_EQ(-1, s->SetFailed());  // already SetFailed
        ASSERT_EQ(-1, s->fd());
    }
    // KeepWrite is possibly still running.
    int64_t start_time = butil::cpuwide_time_us();
    while (global_sock != nullptr) {
        bthread_usleep(1000);
        ASSERT_LT(butil::cpuwide_time_us(), start_time + 1000000L) << "Too long!";
    }
    ASSERT_EQ(-1, brpc::Socket::Status(id));
    // The id is invalid.
    brpc::SocketUniquePtr ptr;
    ASSERT_EQ(-1, brpc::Socket::Address(id, &ptr));
}

TEST_F(SocketTest, not_health_check_when_nref_hits_0) {
    brpc::SocketId id = 8888;
    butil::EndPoint point/*not listened*/;
    ASSERT_NO_FATAL_FAILURE(PickUnusedEndPoint(&point));
    brpc::SocketOptions options;
    options.remote_side = point;
    options.user = new CheckRecycle;
    options.health_check_interval_s = 1/*s*/;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    {
        brpc::SocketUniquePtr s;
        ASSERT_EQ(0, brpc::Socket::Address(id, &s));
        global_sock = s.get();
        ASSERT_TRUE(s.get());
        ASSERT_EQ(-1, s->fd());
        ASSERT_EQ(point, s->remote_side());
        ASSERT_EQ(id, s->id());

        char buf[64];
        const size_t meta_len = 4;
        *(uint32_t*)(buf + 12) = *(uint32_t*)"Meta";
        const size_t len = snprintf(buf + 12 + meta_len,
                                    sizeof(buf) - 12 - meta_len,
                                    "hello world!");
        memcpy(buf, "HULU", 4);
        // HULU uses host byte order directly...
        *(uint32_t*)(buf + 4) = len + meta_len;
        *(uint32_t*)(buf + 8) = meta_len;
        butil::IOBuf src;
        src.append(buf, 12 + meta_len + len);
        ASSERT_EQ(12 + meta_len + len, src.length());
#ifdef CONNECT_IN_KEEPWRITE
        bthread_id_t wait_id;
        WaitData data;
        ASSERT_EQ(0, bthread_id_create2(&wait_id, &data, OnWaitIdReset));
        brpc::Socket::WriteOptions wopt;
        wopt.id_wait = wait_id;
        ASSERT_EQ(0, s->Write(&src, &wopt));
        ASSERT_EQ(0, bthread_id_join(wait_id));
        ASSERT_EQ(wait_id.value, data.id.value);
        ASSERT_EQ(ECONNREFUSED, data.error_code);
        ASSERT_TRUE(butil::StringPiece(data.error_text).starts_with(
                        "Fail to connect "));
#else
        ASSERT_EQ(-1, s->Write(&src));
        ASSERT_EQ(ECONNREFUSED, errno);
#endif
        ASSERT_TRUE(src.empty());
        ASSERT_EQ(-1, s->fd());
        s->ReleaseHCRelatedReference();
    }
    // StartHealthCheck is possibly still running. Spin until global_sock
    // is nullptr(set in CheckRecycle::BeforeRecycle). Notice that you should
    // not spin until Socket::Status(id) becomes -1 and assert global_sock
    // to be nullptr because invalidating id happens before calling BeforeRecycle.
    const int64_t start_time = butil::cpuwide_time_us();
    while (global_sock != nullptr) {
        bthread_usleep(1000);
        ASSERT_LT(butil::cpuwide_time_us(), start_time + 1000000L);
    }
    ASSERT_EQ(-1, brpc::Socket::Status(id));
}

class HealthCheckTestServiceImpl : public test::HealthCheckTestService {
public:
    HealthCheckTestServiceImpl()
        : _sleep_flag(true) {}
    virtual ~HealthCheckTestServiceImpl() {}

    virtual void default_method(google::protobuf::RpcController* cntl_base,
                                const test::HealthCheckRequest* request,
                                test::HealthCheckResponse* response,
                                google::protobuf::Closure* done) {
        brpc::ClosureGuard done_guard(done);
        brpc::Controller* cntl = (brpc::Controller*)cntl_base;
        if (_sleep_flag) {
            bthread_usleep(510000 /* 510ms, a little bit longer than the default
                                     timeout of health check rpc */);
        }
        cntl->response_attachment().append("OK");
    }

    bool _sleep_flag;
};

TEST_F(SocketTest, app_level_health_check) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    GFLAGS_NAMESPACE::SetCommandLineOption("health_check_path", "/HealthCheckTestService");
    GFLAGS_NAMESPACE::SetCommandLineOption("health_check_interval", "1");

    butil::EndPoint point/*not listened yet*/;
    ASSERT_NO_FATAL_FAILURE(PickUnusedEndPoint(&point));
    brpc::ChannelOptions options;
    options.protocol = "http";
    options.max_retry = 0;
    brpc::Channel channel;
    ASSERT_EQ(0, channel.Init(point, &options));
    {
        brpc::Controller cntl;
        cntl.http_request().uri() = "/";
        channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
        EXPECT_TRUE(cntl.Failed());
        ASSERT_EQ(ECONNREFUSED, cntl.ErrorCode());
    }

    // 2s to make sure remote is connected by HealthCheckTask and enter the
    // sending-rpc state. Because the remote is not down, so hc rpc would keep
    // sending.
    int listening_fd = tcp_listen(point);
    ASSERT_GT(listening_fd, 0) << berror();
    bthread_usleep(2000000);

    // 2s to make sure HealthCheckTask find socket is failed and correct impl
    // should trigger next round of hc
    close(listening_fd);
    bthread_usleep(2000000);
   
    brpc::Server server;
    HealthCheckTestServiceImpl hc_service;
    ASSERT_EQ(0, server.AddService(&hc_service, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(point, nullptr));

    for (int i = 0; i < 4; ++i) {
        // The stalled application probe keeps the endpoint unhealthy, but a
        // single-address channel must still send business requests via panic.
        brpc::Controller cntl;
        cntl.http_request().uri() = "/";
        channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
        ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
        ASSERT_GT(cntl.response_attachment().size(), (size_t)0);
        ASSERT_NE(0, channel.CheckHealth());
        bthread_usleep(1000000 /*1s*/);
    }
    hc_service._sleep_flag = false;
    bthread_usleep(2000000 /* a little bit longer than hc rpc timeout + hc interval */);
    // should recover now
    {
        brpc::Controller cntl;
        cntl.http_request().uri() = "/";
        channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
        ASSERT_FALSE(cntl.Failed());
        ASSERT_GT(cntl.response_attachment().size(), (size_t)0);
        ASSERT_EQ(0, channel.CheckHealth());
    }
}

class UnhealthyAppService : public test::HealthCheckTestService {
public:
    bthread::CountdownEvent requested;
    butil::atomic<int> calls{0};

    void default_method(google::protobuf::RpcController* controller,
                        const test::HealthCheckRequest*,
                        test::HealthCheckResponse*,
                        google::protobuf::Closure* done) override {
        brpc::ClosureGuard guard(done);
        static_cast<brpc::Controller*>(controller)->http_response().set_status_code(503);
        if (calls.fetch_add(1, butil::memory_order_relaxed) == 0) {
            requested.signal();
        }
    }
};

TEST_F(SocketTest, app_health_check_stops_after_main_retirement) {
    UnhealthyAppService service;
    brpc::Server server;
    ASSERT_EQ(0, server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start("127.0.0.1:0", nullptr));
    auto stop_server = butil::MakeScopeGuard([&] { server.Stop(0); server.Join(); });
    brpc::SocketOptions options;
    options.remote_side = server.listen_address();
    options.main_socket_mode = true;
    options.health_check_interval_s = 1;
    options.hc_option.health_check_path = "/HealthCheckTestService";
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr main;
    ASSERT_EQ(0, brpc::Socket::Address(id, &main));
    auto cleanup = butil::MakeScopeGuard([&] {
        main->ReleaseAdditionalReference();
        main->ReleaseHCRelatedReference();
    });
    ASSERT_EQ(0, main->SetFailed());
    ASSERT_EQ(0, service.requested.timed_wait(butil::seconds_from_now(5)));
    // Allow the failed HTTP probe to enter its retry interval. Retirement must
    // also stop a retry that was already sleeping with a main-socket reference.
    bthread_usleep(100000);
    ASSERT_EQ(1, main->_ninflight_app_health_check.load(butil::memory_order_relaxed));
    main->ReleaseAdditionalReference();
    main->ReleaseHCRelatedReference();
    int calls = service.calls.load(butil::memory_order_relaxed);
    int64_t deadline = butil::cpuwide_time_us() + 3000000;
    while (main->_ninflight_app_health_check.load(butil::memory_order_relaxed) != 0 &&
           butil::cpuwide_time_us() < deadline) {
        bthread_usleep(1000);
    }
    EXPECT_EQ(0, main->_ninflight_app_health_check.load(butil::memory_order_relaxed));
    EXPECT_EQ(calls, service.calls.load(butil::memory_order_relaxed));
    EXPECT_TRUE(main->IsLogOff());
    EXPECT_EQ(0u, main->GetFeedbackToken().epoch);
}

void test_health_check(bool use_my_message, bool main_socket_mode) {
    LOG(INFO) << "use_my_message=" << use_my_message
              << ", main_socket_mode=" << main_socket_mode;
    // FIXME(gejun): Messenger has to be new otherwise quitting may crash.
    // It is intentionally never deleted; mark it so it is not a reported leak.
    brpc::Acceptor* messenger = new brpc::Acceptor;
    ANNOTATE_LEAKING_OBJECT_PTR(messenger);

    brpc::SocketId id = 8888;
    butil::EndPoint point;
    ASSERT_NO_FATAL_FAILURE(PickUnusedEndPoint(&point));
    const int kCheckInterval = 1;
    brpc::SocketOptions options;
    options.remote_side = point;
    options.user = new CheckRecycle;
    options.health_check_interval_s = kCheckInterval/*s*/;
    options.main_socket_mode = main_socket_mode;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::Socket* s = nullptr;
    brpc::SocketUniquePtr main_socket_mode_ptr;
    {
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
        s = ptr.get();
        if (main_socket_mode) {
            main_socket_mode_ptr = std::move(ptr);
        }
    }
    global_sock = s;
    ASSERT_NE(nullptr, s);
    ASSERT_EQ(-1, s->fd());
    ASSERT_EQ(point, s->remote_side());
    ASSERT_EQ(id, s->id());
    int32_t nref = -1;
    ASSERT_EQ(0, brpc::Socket::Status(id, &nref));
    // In main socket mode, `nref' can be larger than 2.
    ASSERT_EQ(main_socket_mode ? 3 : 2, nref);

    if (!main_socket_mode) {
        char buf[64];
        size_t meta_len = 4;
        *(uint32_t*)(buf+12) = *(uint32_t*)"Meta";
        size_t len = snprintf(buf+12+meta_len,
            sizeof(buf)-12-meta_len,
            "hello world!");
        memcpy(buf, "HULU", 4);
        // HULU uses host byte order directly...
        *(uint32_t*)(buf+4) = len+meta_len;
        *(uint32_t*)(buf+8) = meta_len;
        brpc::SocketMessagePtr<MyMessage> msg;
        int appended_msg = 0;
        butil::IOBuf src;
        if (use_my_message) {
            LOG(INFO) << "Use MyMessage";
            msg.reset(new MyMessage(buf, 12+meta_len+len, &appended_msg));
        }
        else {
            src.append(buf, 12 + meta_len+len);
            ASSERT_EQ(12 + meta_len+len, src.length());
        }
#ifdef CONNECT_IN_KEEPWRITE
        bthread_id_t wait_id;
        WaitData data;
        ASSERT_EQ(0, bthread_id_create2(&wait_id, &data, OnWaitIdReset));
        brpc::Socket::WriteOptions wopt;
        wopt.id_wait = wait_id;
        if (use_my_message) {
            ASSERT_EQ(0, s->Write(msg, &wopt));
        }
        else {
            ASSERT_EQ(0, s->Write(&src, &wopt));
        }
        ASSERT_EQ(0, bthread_id_join(wait_id));
        ASSERT_EQ(wait_id.value, data.id.value);
        ASSERT_EQ(ECONNREFUSED, data.error_code);
        ASSERT_TRUE(butil::StringPiece(data.error_text).starts_with("Fail to connect "));
        if (use_my_message) {
            ASSERT_TRUE(appended_msg);
        }
#else
        if (use_my_message) {
            ASSERT_EQ(-1, s->Write(msg));
        } else {
            ASSERT_EQ(-1, s->Write(&src));
        }
        ASSERT_EQ(ECONNREFUSED, errno);
#endif
        ASSERT_TRUE(src.empty());
    } else {
        ASSERT_EQ(0, s->SetFailed(ECONNREFUSED, "Fail to connect to %s",
                                  s->description().c_str()));
    }

    ASSERT_EQ(-1, s->fd());
    ASSERT_TRUE(global_sock);
    brpc::SocketUniquePtr invalid_ptr;
    ASSERT_EQ(-1, brpc::Socket::Address(id, &invalid_ptr));
    ASSERT_EQ(1, brpc::Socket::Status(id));

    const brpc::InputMessageHandler pairs[] = {
        { brpc::policy::ParseHuluMessage, 
          EchoProcessHuluRequest, nullptr, nullptr, "dummy_hulu" }
    };

    int listening_fd = tcp_listen(point);
    ASSERT_TRUE(listening_fd > 0);
    butil::make_non_blocking(listening_fd);
    ASSERT_EQ(0, messenger->AddHandler(pairs[0]));
    ASSERT_EQ(0, messenger->StartAccept(listening_fd, -1, nullptr, false));

    int64_t start_time = butil::cpuwide_time_us();
    nref = -1;
    while (brpc::Socket::Status(id, &nref) != 0) {
        bthread_usleep(1000);
        ASSERT_LT(butil::cpuwide_time_us(),
                  start_time + kCheckInterval * 1000000L + 100000L/*100ms*/);
    }
    ASSERT_TRUE(global_sock);

    int fd = 0;
    {
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
        ASSERT_NE(0, ptr->fd());
        fd = ptr->fd();
    }

    // SetFailed again, should reconnect and succeed soon.
    ASSERT_EQ(0, s->SetFailed());
    ASSERT_EQ(fd, s->fd());
    start_time = butil::cpuwide_time_us();
    while (brpc::Socket::Status(id) != 0) {
        bthread_usleep(1000);
        ASSERT_LT(butil::cpuwide_time_us(), start_time + 1200000L);
    }
    ASSERT_TRUE(global_sock);

    {
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
        ASSERT_NE(0, ptr->fd());
    }

    if (main_socket_mode) {
        // Status becomes alive before recovery publishes its feedback epoch.
        // Wait for recovery to finish before retiring health-check ownership.
        ASSERT_TRUE(WaitForFeedbackEpoch(s));
    }
    s->ReleaseHCRelatedReference();

    // Must stop messenger before SetFailed the id otherwise StartHealthCheck
    // still has chance to get reconnected and revive the id.
    messenger->StopAccept(0);
    messenger->Join();
    ASSERT_EQ(-1, messenger->listened_fd());
    ASSERT_NO_FATAL_FAILURE(WaitForClosedFd(listening_fd));

    main_socket_mode_ptr.reset();
    ASSERT_EQ(0, brpc::Socket::SetFailed(id));
    // StartHealthCheck is possibly still addressing the Socket.
    start_time = butil::cpuwide_time_us();
    while (global_sock != nullptr) {
        bthread_usleep(1000);
        ASSERT_LT(butil::cpuwide_time_us(), start_time + 1000000L);
    }
    nref = 0;
    ASSERT_EQ(-1, brpc::Socket::Status(id, &nref)) << "nref=" << nref;
    // The id is invalid.
    brpc::SocketUniquePtr ptr;
    ASSERT_EQ(-1, brpc::Socket::Address(id, &ptr));
}

TEST_F(SocketTest, health_check) {
    for (int i = 0; i < 2; ++i) {
        for (int j = 0; j < 2; ++j) {
            test_health_check(i, j);
        }
    }
}

static void DoNothingOnEdgeTriggeredEvents(brpc::Socket*) {}

// Regression test for https://github.com/apache/brpc/issues/3492
// `CheckHealth` closes the fd that it probed with, thus a Socket revived by
// the health check is addressable again while its fd is still -1, until the
// next write connects it on demand. An input event of the old fd may have
// been fetched by the event dispatcher before `WaitAndReset` closed the fd,
// and get dispatched within that window. `OnInputEvent` must drop such a
// stale event instead of crashing.
TEST_F(SocketTest, input_event_on_revived_socket) {
    const int kCheckInterval = 1;
    butil::EndPoint point;
    butil::fd_guard listening_fd;
    ASSERT_NO_FATAL_FAILURE(ListenOnFreePort(&point, &listening_fd));

    brpc::SocketId id = 8888;
    brpc::SocketOptions options;
    options.remote_side = point;
    options.health_check_interval_s = kCheckInterval;
    // `OnInputEvent` returns early without an edge-triggered handler.
    options.on_edge_triggered_events = DoNothingOnEdgeTriggeredEvents;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));

    brpc::Socket* s = nullptr;
    {
        // `WaitAndReset' inside the health check waits until nref drops back
        // to 2, thus no SocketUniquePtr may be held across `SetFailed'.
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
        s = ptr.get();
    }
    ASSERT_EQ(-1, s->fd());

    // Connect on demand so that the Socket owns a real fd watched by the
    // event dispatcher, just like a Socket serving normal traffic.
    butil::IOBuf src;
    src.append("hello");
    ASSERT_EQ(0, s->Write(&src));
    int64_t start_time = butil::cpuwide_time_us();
    while (s->fd() < 0) {
        bthread_usleep(1000);
        ASSERT_LT(butil::cpuwide_time_us(), start_time + 1000000L);
    }

    // `WaitAndReset` closes the fd and the health check revives the Socket
    // right after a successful probe, leaving it addressable but fd-less.
    ASSERT_EQ(0, s->SetFailed());
    start_time = butil::cpuwide_time_us();
    while (brpc::Socket::Status(id) != 0) {
        bthread_usleep(1000);
        ASSERT_LT(butil::cpuwide_time_us(),
                  start_time + kCheckInterval * 1000000L + 1000000L);
    }
    ASSERT_EQ(-1, s->fd());

    // A stale input event of the closed fd must be dropped silently.
#if defined(OS_LINUX)
    const uint32_t events = EPOLLIN;
#elif defined(OS_MACOSX)
    const uint32_t events = EVFILT_READ;
#endif
#if !BRPC_WITH_GLOG
    // LOG(FATAL) does not abort unless -crash_on_fatal_log is on, catch the
    // logs to tell a silently dropped event from a failed CHECK.
    logging::StringSink log_str;
    logging::LogSink* old_sink = logging::SetLogSink(&log_str);
#endif
    const int rc = brpc::Socket::OnInputEvent(reinterpret_cast<void*>(id),
                                              events, BTHREAD_ATTR_NORMAL);
#if !BRPC_WITH_GLOG
    ASSERT_EQ(&log_str, logging::SetLogSink(old_sink));
    ASSERT_EQ(std::string::npos, log_str.find("Check failed")) << log_str;
#endif
    ASSERT_EQ(-1, rc);
    // The Socket is left intact.
    ASSERT_EQ(0, brpc::Socket::Status(id));

    s->ReleaseHCRelatedReference();
    // Must close the listening fd before SetFailed, otherwise the health
    // check still has chance to get reconnected and revive the id.
    listening_fd.reset(-1);
    ASSERT_EQ(0, brpc::Socket::SetFailed(id));
}

TEST_F(SocketTest, client_binding_endpoint_types) {
    const char* inputs[] = {"127.0.0.1:12345", "[::1]:12345",
                            "unix:client-binding-test.sock"};
    const char* normalized[] = {"127.0.0.1:0", "[::1]:0",
                                "unix:client-binding-test.sock"};
    for (size_t i = 0; i < 3; ++i) {
        SCOPED_TRACE(inputs[i]);
        brpc::SocketOptions options;
        // No connection is made: verify propagation without requiring a real
        // network device or platform support for SO_BINDTODEVICE.
        options.device_name = "test-device";
        ASSERT_EQ(0, butil::str2endpoint(inputs[i], &options.local_side));
        butil::EndPoint expected;
        ASSERT_EQ(0, butil::str2endpoint(normalized[i], &expected));
        brpc::SocketId id;
        ASSERT_EQ(0, brpc::Socket::Create(options, &id));
        BRPC_SCOPE_EXIT { brpc::Socket::SetFailed(id); };
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
        ASSERT_EQ(expected, ptr->_bind_local_side);
        ASSERT_EQ(options.device_name, ptr->_device_name);
        // Normalization must not mutate a shared extended endpoint.
        ASSERT_STREQ(inputs[i], butil::endpoint2str(options.local_side).c_str());

        brpc::SocketUniquePtr short_socket;
        ASSERT_EQ(0, ptr->GetSocket(brpc::CONNECTION_TYPE_SHORT, &short_socket));
        BRPC_SCOPE_EXIT { short_socket->SetFailed(); };
        ASSERT_EQ(expected, short_socket->_bind_local_side);
        ASSERT_EQ(options.device_name, short_socket->_device_name);
        brpc::SocketUniquePtr pooled_socket;
        ASSERT_EQ(0, ptr->GetSocket(brpc::CONNECTION_TYPE_POOLED, &pooled_socket));
        BRPC_SCOPE_EXIT { pooled_socket->SetFailed(); };
        ASSERT_EQ(expected, pooled_socket->_bind_local_side);
        ASSERT_EQ(options.device_name, pooled_socket->_device_name);

        ASSERT_EQ(0, ptr->SetFailed());
        ptr->_is_hc_related_ref_held.store(true, butil::memory_order_relaxed);
        BRPC_SCOPE_EXIT {
            ptr->_is_hc_related_ref_held.store(false, butil::memory_order_relaxed);
        };
        ASSERT_EQ(0, ptr->WaitAndReset(1));
        ASSERT_EQ(butil::EndPoint(), ptr->local_side());
        ASSERT_EQ(expected, ptr->_bind_local_side);
        ASSERT_EQ(options.device_name, ptr->_device_name);
    }
}

TEST_F(SocketTest, derived_socket_options) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    brpc::FLAGS_socket_keepalive = true;
    brpc::FLAGS_socket_keepalive_idle_s = 101;
    brpc::FLAGS_socket_keepalive_interval_s = 102;
    brpc::FLAGS_socket_keepalive_count = 103;
    brpc::FLAGS_socket_tcp_user_timeout_ms = 104;

    brpc::SocketOptions options;
    options.keepalive_options.emplace();
    options.keepalive_options->keepalive_idle_s = 11;
    options.keepalive_options->keepalive_interval_s = 12;
    options.keepalive_options->keepalive_count = 13;
    options.tcp_user_timeout_ms = 1400;
    // No fd is registered in this test, so a non-default tag does not require
    // starting a separate group of bthread workers.
    options.bthread_tag = bthread_self_tag() + 1;
    options.force_ssl = true;
    options.hc_option.health_check_path = "/custom-health";
    options.hc_option.health_check_timeout_ms = 1500;
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    BRPC_SCOPE_EXIT { brpc::Socket::SetFailed(id); };
    brpc::SocketUniquePtr ptr;
    ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));

    // Changing the caller's configuration after creation must not affect the
    // parent or any of its future sub-sockets.
    options.keepalive_options->keepalive_idle_s = 99;
    ASSERT_TRUE(ptr->_keepalive_options.has_value());
    EXPECT_EQ(11, ptr->_keepalive_options->keepalive_idle_s);

    for (auto type : {brpc::CONNECTION_TYPE_SINGLE,
                      brpc::CONNECTION_TYPE_POOLED,
                      brpc::CONNECTION_TYPE_SHORT}) {
        SCOPED_TRACE(brpc::ConnectionTypeToString(type));
        brpc::SocketUniquePtr child;
        ASSERT_EQ(0, ptr->GetSocket(type, &child));
        BRPC_SCOPE_EXIT { child->SetFailed(); };
        ASSERT_TRUE(child->_keepalive_options.has_value());
        EXPECT_EQ(11, child->_keepalive_options->keepalive_idle_s);
        EXPECT_EQ(12, child->_keepalive_options->keepalive_interval_s);
        EXPECT_EQ(13, child->_keepalive_options->keepalive_count);
        EXPECT_EQ(options.tcp_user_timeout_ms, child->_tcp_user_timeout_ms);
        EXPECT_EQ(options.bthread_tag, child->_io_event.bthread_tag());
        EXPECT_FALSE(child->_force_ssl);
        EXPECT_TRUE(child->health_check_path().empty());
        EXPECT_EQ(brpc::HealthCheckOption().health_check_timeout_ms,
                  child->health_check_timeout_ms());
        EXPECT_FALSE(child->HCEnabled());
        EXPECT_EQ(-1, child->fd());
    }
}

TEST_F(SocketTest, derived_socket_keeps_parent_keepalive_options) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    brpc::FLAGS_socket_keepalive = true;
    const int defaults[][3] = {
        {-1, -1, -1}, {101, 102, 103}, {201, 202, 203}
    };

    // Unset fields are filled from gflags when sub-sockets are created.
    brpc::SocketOptions options;
    options.keepalive_options.emplace();
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    BRPC_SCOPE_EXIT { brpc::Socket::SetFailed(id); };
    brpc::SocketUniquePtr ptr;
    ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));

    for (int pooled = 0; pooled < 2; ++pooled) {
        SCOPED_TRACE(pooled);
        brpc::SocketUniquePtr children[3];
        BRPC_SCOPE_EXIT {
            for (auto& child : children) {
                if (child) {
                    child->SetFailed();
                }
            }
        };
        for (size_t i = 0; i < ARRAY_SIZE(children); ++i) {
            SCOPED_TRACE(i);
            brpc::FLAGS_socket_keepalive_idle_s = defaults[i][0];
            brpc::FLAGS_socket_keepalive_interval_s = defaults[i][1];
            brpc::FLAGS_socket_keepalive_count = defaults[i][2];
            // Keep existing children in use so the pool must create a new one.
            ASSERT_EQ(0, pooled ? ptr->GetPooledSocket(&children[i])
                                : ptr->GetShortSocket(&children[i]));
            // Changing defaults for a new child must not change older siblings.
            for (size_t j = 0; j <= i; ++j) {
                ASSERT_TRUE(children[j]->_keepalive_options.has_value());
                EXPECT_EQ(defaults[j][0],
                          children[j]->_keepalive_options->keepalive_idle_s);
                EXPECT_EQ(defaults[j][1],
                          children[j]->_keepalive_options->keepalive_interval_s);
                EXPECT_EQ(defaults[j][2],
                          children[j]->_keepalive_options->keepalive_count);
            }
            // Neither the parent's stored configuration nor the caller's
            // options may be changed while filling defaults for a child.
            ASSERT_TRUE(ptr->_keepalive_options.has_value());
            EXPECT_EQ(-1, ptr->_keepalive_options->keepalive_idle_s);
            EXPECT_EQ(-1, ptr->_keepalive_options->keepalive_interval_s);
            EXPECT_EQ(-1, ptr->_keepalive_options->keepalive_count);
            EXPECT_EQ(-1, options.keepalive_options->keepalive_idle_s);
            EXPECT_EQ(-1, options.keepalive_options->keepalive_interval_s);
            EXPECT_EQ(-1, options.keepalive_options->keepalive_count);
        }
    }
}

class QuietRevival : public brpc::SocketUser {
    void AfterRevived(brpc::Socket*) override {}
};

TEST_F(SocketTest, removal_racing_with_revival) {
    QuietRevival user;
    // Exercise both orderings without depending on the health check timer.
    for (int revive_first = 0; revive_first < 2; ++revive_first) {
        SCOPED_TRACE(revive_first);
        brpc::SocketOptions options;
        options.user = &user;
        brpc::SocketId id;
        ASSERT_EQ(0, brpc::Socket::Create(options, &id));
        BRPC_SCOPE_EXIT { brpc::Socket::SetFailed(id); };
        // These two references stand in for the owner's HC reference and
        // the health check task's reference. The timer itself is disabled.
        brpc::SocketUniquePtr owner;
        brpc::SocketUniquePtr health_check;
        ASSERT_EQ(0, brpc::Socket::Address(id, &owner));
        ASSERT_EQ(0, brpc::Socket::Address(id, &health_check));
        ASSERT_EQ(0, owner->SetFailed());
        ASSERT_EQ(2, owner->nref());

        if (revive_first) {
            health_check->Revive(2);
            EXPECT_FALSE(owner->Failed());
            EXPECT_EQ(3, owner->nref());
            EXPECT_EQ(0, owner->ReleaseAdditionalReference());
        } else {
            EXPECT_EQ(-1, owner->ReleaseAdditionalReference());
            // The owner's HC reference has not been released yet: Revive(2)
            // must still reject this socket after permanent removal.
            health_check->Revive(2);
            EXPECT_TRUE(owner->Failed());
        }
        EXPECT_EQ(2, owner->nref());
        EXPECT_EQ(-1, owner->ReleaseAdditionalReference());
        EXPECT_EQ(2, owner->nref());
        owner.reset();
        health_check.reset();
        EXPECT_EQ(-1, brpc::Socket::Status(id));
    }
}

TEST_F(SocketTest, removal_before_failure_prevents_revival) {
    QuietRevival user;
    brpc::SocketOptions options;
    options.user = &user;
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    BRPC_SCOPE_EXIT { brpc::Socket::SetFailed(id); };
    brpc::SocketUniquePtr ptr;
    ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
    ASSERT_EQ(0, ptr->ReleaseAdditionalReference());
    ASSERT_EQ(0, ptr->SetFailed());
    ptr->Revive(1);
    EXPECT_TRUE(ptr->Failed());
    EXPECT_EQ(1, ptr->nref());
    ptr.reset();
    EXPECT_EQ(-1, brpc::Socket::Status(id));
}

struct RemovalRace {
    explicit RemovalRace(brpc::Socket* s) : socket(s), ready(2) {}
    brpc::Socket* socket;
    bthread::CountdownEvent ready;
};

static void* ReleaseAdditionalReferenceInThread(void* arg) {
    RemovalRace* race = static_cast<RemovalRace*>(arg);
    race->ready.signal();
    race->ready.wait();
    race->socket->ReleaseAdditionalReference();
    return nullptr;
}

TEST_F(SocketTest, concurrent_removal_and_revival) {
    QuietRevival user;
    for (int i = 0; i < 200; ++i) {
        SCOPED_TRACE(i);
        brpc::SocketOptions options;
        options.user = &user;
        brpc::SocketId id;
        ASSERT_EQ(0, brpc::Socket::Create(options, &id));
        BRPC_SCOPE_EXIT { brpc::Socket::SetFailed(id); };
        brpc::SocketUniquePtr owner;
        brpc::SocketUniquePtr health_check;
        ASSERT_EQ(0, brpc::Socket::Address(id, &owner));
        ASSERT_EQ(0, brpc::Socket::Address(id, &health_check));
        ASSERT_EQ(0, owner->SetFailed());
        RemovalRace race(owner.get());
        pthread_t tid;
        ASSERT_EQ(0, pthread_create(&tid, nullptr,
                                    ReleaseAdditionalReferenceInThread,
                                    &race));
        race.ready.signal();
        race.ready.wait();
        health_check->Revive(2);
        ASSERT_EQ(0, pthread_join(tid, nullptr));
        EXPECT_EQ(2, owner->nref());
        owner.reset();
        health_check.reset();
        EXPECT_EQ(-1, brpc::Socket::Status(id));
    }
}

TEST_F(SocketTest, client_binding_ipv6_connect) {
    butil::EndPoint point;
    ASSERT_EQ(0, butil::str2endpoint("[::1]:0", &point));
    butil::fd_guard listening_fd(butil::tcp_listen(point));
    ASSERT_GE(listening_fd, 0) << berror();
    ASSERT_EQ(0, butil::get_local_side(listening_fd, &point));
    brpc::SocketOptions options;
    options.remote_side = point;
    // This port is already occupied by the listener. Binding must use port 0.
    options.local_side = point;
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    BRPC_SCOPE_EXIT { brpc::Socket::SetFailed(id); };
    brpc::SocketUniquePtr ptr;
    ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
    for (int i = 0; i < 2; ++i) {
        const timespec deadline = butil::milliseconds_from_now(1000);
        butil::fd_guard fd(ptr->Connect(&deadline, nullptr, nullptr));
        ASSERT_GE(fd, 0) << berror();
        butil::EndPoint actual;
        ASSERT_EQ(0, butil::get_local_side(fd, &actual));
        sockaddr_storage addr{};
        ASSERT_EQ(0, butil::endpoint2sockaddr(actual, &addr));
        ASSERT_EQ(AF_INET6, addr.ss_family);
        const sockaddr_in6* in6 = reinterpret_cast<const sockaddr_in6*>(&addr);
        ASSERT_TRUE(IN6_IS_ADDR_LOOPBACK(&in6->sin6_addr));
        ASSERT_NE(0, in6->sin6_port);
    }
}

TEST_F(SocketTest, client_binding_uds_connect) {
    butil::ScopedTempDir dir;
    ASSERT_TRUE(dir.CreateUniqueTempDir());
    // Deliberately use different path lengths for bind() and connect().
    const std::string server = "unix:" + dir.path().Append("server-long.sock").value();
    const std::string client = "unix:" + dir.path().Append("c.sock").value();
    brpc::SocketOptions options;
    ASSERT_EQ(0, butil::str2endpoint(server.c_str(), &options.remote_side));
    ASSERT_EQ(0, butil::str2endpoint(client.c_str(), &options.local_side));
    butil::fd_guard listening_fd(butil::tcp_listen(options.remote_side));
    ASSERT_GE(listening_fd, 0) << berror();
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    BRPC_SCOPE_EXIT { brpc::Socket::SetFailed(id); };
    brpc::SocketUniquePtr ptr;
    ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
    const timespec deadline = butil::milliseconds_from_now(1000);
    butil::fd_guard fd(ptr->Connect(&deadline, nullptr, nullptr));
    ASSERT_GE(fd, 0) << berror();
    butil::EndPoint actual;
    ASSERT_EQ(0, butil::get_local_side(fd, &actual));
    ASSERT_EQ(AF_UNIX, butil::get_endpoint_type(actual));
    ASSERT_STREQ(client.c_str(), butil::endpoint2str(actual).c_str());
}

#if defined(OS_LINUX)
TEST_F(SocketTest, keep_client_bind_after_revive) {
    int kCheckInterval = 1;
    butil::EndPoint point;
    butil::fd_guard listening_fd;
    ASSERT_NO_FATAL_FAILURE(ListenOnFreePort(&point, &listening_fd));

    butil::EndPoint bind_point;
    // A distinct loopback source address (127.0.0.2) is used so that
    // getsockname() can tell whether the explicit bind() actually happened: the
    // kernel would pick 127.0.0.1 as the source for a 127.0.0.1 destination when
    // no bind() is performed. This relies on the whole 127/8 being loopback,
    // which is Linux specific.
    ASSERT_EQ(0, str2endpoint("127.0.0.2:0", &bind_point));

    brpc::SocketId id = 8888;
    brpc::SocketOptions options;
    options.remote_side = point;
    // The explicitly configured client source address (ChannelOptions::client_host).
    options.local_side = bind_point;
    options.health_check_interval_s = kCheckInterval;
    options.on_edge_triggered_events = DoNothingOnEdgeTriggeredEvents;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));

    brpc::Socket* s = nullptr;
    {
        // `WaitAndReset' inside the health check waits until nref drops back
        // to 2, thus no SocketUniquePtr may be held across `SetFailed'.
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
        s = ptr.get();
    }
    ASSERT_EQ(-1, s->fd());

    // First connection: must bind to the configured source IP.
    butil::IOBuf src;
    src.append("hello");
    ASSERT_EQ(0, s->Write(&src));
    int64_t start_time = butil::cpuwide_time_us();
    while (s->fd() < 0) {
        bthread_usleep(1000);
        ASSERT_LT(butil::cpuwide_time_us(), start_time + 1000000L);
    }
    ASSERT_EQ(bind_point.ip, s->local_side().ip);

    // Fail the Socket and wait for the health check to revive it. This runs
    // `WaitAndReset` which clears the runtime endpoint, not the binding config.
    ASSERT_EQ(0, s->SetFailed());
    start_time = butil::cpuwide_time_us();
    while (brpc::Socket::Status(id) != 0) {
        bthread_usleep(1000);
        ASSERT_LT(butil::cpuwide_time_us(),
                  start_time + kCheckInterval * 1000000L + 1000000L);
    }

    ASSERT_EQ(butil::EndPoint(), s->local_side());
    ASSERT_EQ(bind_point, s->_bind_local_side);

    // Reconnect on demand and verify the explicit source IP is still bound.
    butil::EndPoint local_after_revive;
    {
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
        butil::IOBuf src2;
        src2.append("world");
        ASSERT_EQ(0, ptr->Write(&src2));
        start_time = butil::cpuwide_time_us();
        while (ptr->fd() < 0) {
            bthread_usleep(1000);
            ASSERT_LT(butil::cpuwide_time_us(), start_time + 1000000L);
        }
        local_after_revive = ptr->local_side();
    }
    ASSERT_EQ(bind_point.ip, local_after_revive.ip);

    s->ReleaseHCRelatedReference();
    // Must close the listening fd before SetFailed, otherwise the health
    // check still has chance to get reconnected and revive the id.
    listening_fd.reset(-1);
    ASSERT_EQ(0, brpc::Socket::SetFailed(id));
}
#endif  // OS_LINUX

// Regression for the panic x WaitAndReset field race. A main_socket_mode socket
// is a pure agent (carries no RPC IO; every RPC derives a sub-socket via
// GetSubSocket). Recovery must preserve the observable agent metadata as well
// as its immutable derivation configuration; authentication belongs to the
// actual data connection. In particular, it must not replace the auth id that
// /connections may concurrently read.
TEST_F(SocketTest, main_socket_mode_keeps_local_side_across_revive) {
    int kCheckInterval = 1;
    butil::EndPoint point;
    butil::fd_guard listening_fd;
    ASSERT_NO_FATAL_FAILURE(ListenOnFreePort(&point, &listening_fd));

    butil::EndPoint local;
    // Client bind ip only; port 0 lets the kernel pick (a fixed port would
    // collide across health-check probes via TIME_WAIT).
    ASSERT_EQ(0, str2endpoint("127.0.0.1:0", &local));

    brpc::SocketId id = 8888;
    brpc::SocketOptions options;
    options.remote_side = point;
    options.local_side = local;
    options.health_check_interval_s = kCheckInterval;
    options.main_socket_mode = true;
    options.user = new CheckRecycle;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));

    brpc::SocketUniquePtr agent;
    ASSERT_EQ(0, brpc::Socket::Address(id, &agent));
    brpc::Socket* s = agent.get();
    global_sock = s;
    ASSERT_EQ(local, s->local_side());
    bthread_id_t auth_id = s->_auth_id;
    brpc::SSLState ssl_state = s->ssl_state();

    // SetFailed drives the health check; a successful probe of listening_fd
    // revives the socket through WaitAndReset.
    ASSERT_EQ(0, s->SetFailed());
    int64_t start_time = butil::cpuwide_time_us();
    while (brpc::Socket::Status(id) != 0) {
        bthread_usleep(1000);
        ASSERT_LT(butil::cpuwide_time_us(),
                  start_time + kCheckInterval * 1000000L + 1000000L);
    }
    // The invariant under test: main_socket_mode preserves _local_side.
    ASSERT_EQ(local, s->local_side());
    ASSERT_EQ(auth_id.value, s->_auth_id.value);
    ASSERT_EQ(ssl_state, s->ssl_state());

    s->ReleaseHCRelatedReference();
    // Close the listener before SetFailed so the health check cannot revive it.
    listening_fd.reset(-1);
    agent.reset();
    ASSERT_EQ(0, brpc::Socket::SetFailed(id));
    start_time = butil::cpuwide_time_us();
    while (global_sock != nullptr) {
        bthread_usleep(1000);
        ASSERT_LT(butil::cpuwide_time_us(), start_time + 1000000L);
    }
}

struct CachedSocketReaderArg {
    brpc::Socket* main;
    bthread::CountdownEvent* start;
    bool agent_cache;
    brpc::SocketId observed_id;
    bool valid;
};

static void* ReadCachedSocket(void* void_arg) {
    auto* arg = static_cast<CachedSocketReaderArg*>(void_arg);
    arg->start->wait();
    arg->valid = true;
    arg->observed_id = brpc::INVALID_SOCKET_ID;
    for (int i = 0; i < 32; ++i) {
        brpc::SocketUniquePtr socket;
        int rc = arg->agent_cache
            ? arg->main->GetAgentSocket(&socket, nullptr)
            : arg->main->GetSocket(brpc::CONNECTION_TYPE_SINGLE, &socket);
        if (rc != 0) {
            arg->valid = false;
            break;
        }
        if (i == 0) {
            arg->observed_id = socket->id();
        }
        if (socket->id() != arg->observed_id ||
            socket->connection_type() != brpc::CONNECTION_TYPE_SINGLE ||
            socket->remote_side() != arg->main->remote_side() ||
            socket->local_side() != arg->main->_bind_local_side) {
            arg->valid = false;
        }
        if (arg->agent_cache) {
            brpc::SocketUniquePtr peek;
            if (arg->main->PeekAgentSocket(&peek) != 0 ||
                peek->id() != socket->id() ||
                peek->connection_type() != brpc::CONNECTION_TYPE_SINGLE) {
                arg->valid = false;
            }
        }
    }
    return nullptr;
}

// Concurrent readers must see one fully initialized connection, both when
// the cache is first populated and when a failed connection is replaced.
TEST_F(SocketTest, cached_sub_sockets_publish_initialized_connections) {
    for (bool agent_cache : {false, true}) {
        SCOPED_TRACE(::testing::Message() << "agent_cache=" << agent_cache);
        brpc::SocketOptions options;
        options.main_socket_mode = true;
        ASSERT_EQ(0, str2endpoint("127.0.0.1:9000", &options.remote_side));
        ASSERT_EQ(0, str2endpoint("127.0.0.1:0", &options.local_side));
        brpc::SocketId id;
        ASSERT_EQ(0, brpc::Socket::Create(options, &id));
        brpc::SocketUniquePtr main;
        ASSERT_EQ(0, brpc::Socket::Address(id, &main));
        auto cleanup = butil::MakeScopeGuard([&] { main->SetFailed(); });
        brpc::SocketId previous_id = brpc::INVALID_SOCKET_ID;
        size_t kThreads = 8;
        for (int round = 0; round < 32; ++round) {
            SCOPED_TRACE(::testing::Message() << "round=" << round);
            bthread::CountdownEvent start;
            std::vector<pthread_t> threads(kThreads);
            std::vector<CachedSocketReaderArg> args(kThreads);
            size_t started = 0;
            for (size_t i = 0; i < kThreads; ++i) {
                args[i].main = main.get();
                args[i].start = &start;
                args[i].agent_cache = agent_cache;
                int rc = pthread_create(&threads[i], nullptr,
                                               ReadCachedSocket, &args[i]);
                if (rc != 0) {
                    ADD_FAILURE() << "pthread_create failed: " << rc;
                    break;
                }
                ++started;
            }
            start.signal();
            for (size_t i = 0; i < started; ++i) {
                EXPECT_EQ(0, pthread_join(threads[i], nullptr));
            }
            ASSERT_EQ(kThreads, started);
            ASSERT_NE(previous_id, args[0].observed_id);
            for (const auto& arg : args) {
                ASSERT_TRUE(arg.valid);
                ASSERT_EQ(args[0].observed_id, arg.observed_id);
            }
            brpc::SocketUniquePtr cached;
            ASSERT_EQ(0, brpc::Socket::Address(args[0].observed_id, &cached));
            ASSERT_EQ(brpc::CONNECTION_TYPE_SINGLE, cached->connection_type());
            ASSERT_EQ(0, cached->SetFailed());
            previous_id = cached->id();
        }
    }
}

struct SubSocketReaderArg {
    brpc::Socket* agent;
    butil::atomic<bool>* stop;
    butil::ip_t expected_ip;
    butil::atomic<int64_t>* success_count;
    butil::atomic<int64_t>* mismatch_count;
};

// Derive sub-sockets from immutable binding configuration while HC changes
// the main agent's recovery state. This is a stress check, not a race detector.
void* sub_socket_reader(void* void_arg) {
    SubSocketReaderArg* arg = static_cast<SubSocketReaderArg*>(void_arg);
    while (!arg->stop->load(butil::memory_order_relaxed)) {
        brpc::SocketUniquePtr sub;
        if (arg->agent->GetSocket(brpc::CONNECTION_TYPE_SHORT, &sub) != 0) {
            continue;
        }
        // GetSubSocket copies _bind_local_side into the new connection.
        if (sub->local_side().ip != arg->expected_ip) {
            arg->mismatch_count->fetch_add(1, butil::memory_order_relaxed);
        }
        arg->success_count->fetch_add(1, butil::memory_order_relaxed);
        sub->SetFailed();
    }
    return nullptr;
}

// Concurrency stress: panic derives sub-sockets from a failed/reviving agent
// while HC repeatedly restores its availability. Kept at socket level, with
// an internal loop; admission and epoch ordering have separate barrier tests.
TEST_F(SocketTest, concurrent_sub_socket_derivation_during_revive) {
    int kCheckInterval = 1;
    butil::EndPoint point;
    butil::fd_guard listening_fd;
    ASSERT_NO_FATAL_FAILURE(ListenOnFreePort(&point, &listening_fd));

    butil::EndPoint local;
    // Client bind ip only; port 0 lets the kernel pick (a fixed port would
    // collide across health-check probes via TIME_WAIT).
    ASSERT_EQ(0, str2endpoint("127.0.0.1:0", &local));

    brpc::SocketId id = 8888;
    brpc::SocketOptions options;
    options.remote_side = point;
    options.local_side = local;
    options.health_check_interval_s = kCheckInterval;
    options.main_socket_mode = true;
    // No user: sub-sockets inherit user() and would trip CheckRecycle.
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));

    brpc::SocketUniquePtr agent;
    ASSERT_EQ(0, brpc::Socket::Address(id, &agent));
    brpc::Socket* s = agent.get();

    butil::atomic<bool> stop(false);
    butil::atomic<int64_t> success_count(0);
    butil::atomic<int64_t> mismatch_count(0);
    int kThreads = 8;
    SubSocketReaderArg arg = { s, &stop, local.ip, &success_count,
                               &mismatch_count };
    std::vector<pthread_t> threads(kThreads);
    for (int i = 0; i < kThreads; ++i) {
        ASSERT_EQ(0, pthread_create(&threads[i], nullptr,
                                    sub_socket_reader, &arg));
    }

    // Driver: repeatedly SetFailed and wait for the health check to revive,
    // forcing many WaitAndReset passes concurrent with the readers.
    const int kRounds = 5;
    for (int r = 0; r < kRounds; ++r) {
        s->SetFailed();  // may be a no-op if a prior revive is still in flight
        int64_t start_time = butil::cpuwide_time_us();
        while (brpc::Socket::Status(id) != 0) {
            bthread_usleep(500);
            if (butil::cpuwide_time_us() > start_time + 2000000L) {
                break;  // safety: don't hang if a probe is slow
            }
        }
    }
    stop.store(true, butil::memory_order_relaxed);
    for (int i = 0; i < kThreads; ++i) {
        pthread_join(threads[i], nullptr);
    }

    // Readers ran, and never observed a wiped/torn local_side.
    ASSERT_GT(success_count.load(), 0);
    ASSERT_EQ(0, mismatch_count.load());

    s->ReleaseHCRelatedReference();
    listening_fd.reset(-1);
    agent.reset();
    // The socket may currently be failed (a revive could be in flight); ignore.
    brpc::Socket::SetFailed(id);
    int64_t start_time = butil::cpuwide_time_us();
    while (brpc::Socket::Status(id) != -1) {
        bthread_usleep(1000);
        if (butil::cpuwide_time_us() > start_time + 2000000L) {
            break;
        }
    }
}

void* Writer(void* void_arg) {
    WriterArg* arg = static_cast<WriterArg*>(void_arg);
    brpc::SocketUniquePtr sock;
    if (brpc::Socket::Address(arg->socket_id, &sock) < 0) {
        printf("Fail to address SocketId=%" PRIu64 "\n", arg->socket_id);
        return nullptr;
    }
    char buf[32];
    for (size_t i = 0; i < arg->times; ++i) {
        snprintf(buf, sizeof(buf), "%0" BAIDU_SYMBOLSTR(NUMBER_WIDTH) "lu",
                 i + arg->offset);
        butil::IOBuf src;
        src.append(buf);
        if (sock->Write(&src) != 0) {
            if (errno == brpc::EOVERCROWDED) {
                // The buf is full, sleep a while and retry.
                bthread_usleep(1000);
                --i;
                continue;
            }
            printf("Fail to write into SocketId=%" PRIu64 ", %s\n",
                   arg->socket_id, berror());
            break;
        }
    }
    return nullptr;
}

TEST_F(SocketTest, multi_threaded_write) {
    const size_t REP = 20000;
    int fds[2];
    for (int k = 0; k < 2; ++k) {
        printf("Round %d\n", k + 1);
        ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
        pthread_t th[8];
        WriterArg args[ARRAY_SIZE(th)];
        std::vector<size_t> result;
        result.reserve(ARRAY_SIZE(th) * REP);

        brpc::SocketId id = 8888;
        butil::EndPoint dummy;
        ASSERT_EQ(0, str2endpoint("192.168.1.26:8080", &dummy));
        brpc::SocketOptions options;
        options.fd = fds[1];
        options.remote_side = dummy;
        options.user = new CheckRecycle;
        ASSERT_EQ(0, brpc::Socket::Create(options, &id));
        brpc::SocketUniquePtr s;
        ASSERT_EQ(0, brpc::Socket::Address(id, &s));    
        s->_ssl_state = brpc::SSL_OFF;
        global_sock = s.get();
        ASSERT_TRUE(s.get());
        ASSERT_EQ(fds[1], s->fd());
        ASSERT_EQ(dummy, s->remote_side());
        ASSERT_EQ(id, s->id());
        butil::make_non_blocking(fds[0]);

        for (size_t i = 0; i < ARRAY_SIZE(th); ++i) {
            args[i].times = REP;
            args[i].offset = i * REP;
            args[i].socket_id = id;
            ASSERT_EQ(0, pthread_create(&th[i], nullptr, Writer, &args[i]));
        }

        if (k == 1) {
            printf("sleep 100ms to block writers\n");
            bthread_usleep(100000);
        }
        
        butil::IOPortal dest;
        const int64_t start_time = butil::cpuwide_time_us();
        for (;;) {
            ssize_t nr = dest.append_from_file_descriptor(fds[0], 32768);
            if (nr < 0) {
                if (errno == EINTR) {
                    continue;
                }
                if (EAGAIN != errno) {
                    ASSERT_EQ(EAGAIN, errno) << berror();
                }
                bthread_usleep(1000);
                if (butil::cpuwide_time_us() >= start_time + 2000000L) {
                    LOG(FATAL) << "Wait too long!";
                    break;
                }
                continue;
            }
            while (dest.length() >= NUMBER_WIDTH) {
                char buf[NUMBER_WIDTH + 1];
                dest.copy_to(buf, NUMBER_WIDTH);
                buf[sizeof(buf)-1] = 0;
                result.push_back(strtol(buf, nullptr, 10));
                dest.pop_front(NUMBER_WIDTH);
            }
            if (result.size() >= REP * ARRAY_SIZE(th)) {
                break;
            }
        }
        for (size_t i = 0; i < ARRAY_SIZE(th); ++i) {
            ASSERT_EQ(0, pthread_join(th[i], nullptr));
        }
        ASSERT_TRUE(dest.empty());
        bthread::g_task_control->print_rq_sizes(std::cout);
        std::cout << std::endl;

        ASSERT_EQ(REP * ARRAY_SIZE(th), result.size()) 
            << "write_head=" << s->_write_head;
        std::sort(result.begin(), result.end());
        result.resize(std::unique(result.begin(),
                                  result.end()) - result.begin());
        ASSERT_EQ(REP * ARRAY_SIZE(th), result.size());
        ASSERT_EQ(0UL, *result.begin());
        ASSERT_EQ(REP * ARRAY_SIZE(th) - 1, *(result.end() - 1));

        ASSERT_EQ(0, s->SetFailed());
        s.release()->Dereference();
        ASSERT_EQ((brpc::Socket*)nullptr, global_sock);
        close(fds[0]);
    }
}

void* FastWriter(void* void_arg) {
    WriterArg* arg = static_cast<WriterArg*>(void_arg);
    brpc::SocketUniquePtr sock;
    if (brpc::Socket::Address(arg->socket_id, &sock) < 0) {
        printf("Fail to address SocketId=%" PRIu64 "\n", arg->socket_id);
        return nullptr;
    }
    char buf[] = "hello reader side!";
    int64_t begin_ts = butil::cpuwide_time_us();
    int64_t nretry = 0;
    size_t c = 0;
    for (; c < arg->times; ++c) {
        butil::IOBuf src;
        src.append(buf, 16);
        if (sock->Write(&src) != 0) {
            if (errno == brpc::EOVERCROWDED) {
                // The buf is full, sleep a while and retry.
                bthread_usleep(1000);
                --c;
                ++nretry;
                continue;
            }
            printf("Fail to write into SocketId=%" PRIu64 ", %s\n",
                   arg->socket_id, berror());
            break;
        }
    }
    int64_t end_ts = butil::cpuwide_time_us();
    int64_t total_time = end_ts - begin_ts;
    printf("total=%ld count=%ld nretry=%ld\n",
           (long)total_time * 1000/ c, (long)c, (long)nretry);
    return nullptr;
}

struct ReaderArg {
    int fd;
    size_t nread;
};

void* reader(void* void_arg) {
    ReaderArg* arg = static_cast<ReaderArg*>(void_arg);
    const size_t LEN = 32768;
    char* buf = (char*)malloc(LEN);
    while (1) {
        ssize_t nr = read(arg->fd, buf, LEN);
        if (nr < 0) {
            printf("Fail to read, %m\n");
            break;
        } else if (nr == 0) {
            printf("Far end closed\n");
            break;
        }
        arg->nread += nr;
    }
    free(buf);
    return nullptr;
}

TEST_F(SocketTest, multi_threaded_write_perf) {
    const size_t REP = 1000000000;
    int fds[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
    bthread_t th[3];
    WriterArg args[ARRAY_SIZE(th)];

    brpc::SocketId id = 8888;
    butil::EndPoint dummy;
    ASSERT_EQ(0, str2endpoint("192.168.1.26:8080", &dummy));
    brpc::SocketOptions options;
    options.fd = fds[1];
    options.remote_side = dummy;
    options.user = new CheckRecycle;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr s;
    ASSERT_EQ(0, brpc::Socket::Address(id, &s));
    s->_ssl_state = brpc::SSL_OFF;
    ASSERT_EQ(2, brpc::NRefOfVRef(s->_versioned_ref));
    global_sock = s.get();
    ASSERT_TRUE(s.get());
    ASSERT_EQ(fds[1], s->fd());
    ASSERT_EQ(dummy, s->remote_side());
    ASSERT_EQ(id, s->id());

    for (size_t i = 0; i < ARRAY_SIZE(th); ++i) {
        args[i].times = REP;
        args[i].offset = i * REP;
        args[i].socket_id = id;
        bthread_start_background(&th[i], nullptr, FastWriter, &args[i]);
    }

    pthread_t rth;
    ReaderArg reader_arg = { fds[0], 0 };
    pthread_create(&rth, nullptr, reader, &reader_arg);

    butil::Timer tm;
    ProfilerStart("write.prof");
    const uint64_t old_nread = reader_arg.nread;
    tm.start();
    sleep(2);
    tm.stop();
    const uint64_t new_nread = reader_arg.nread;
    ProfilerStop();

    printf("tp=%" PRIu64 "M/s\n", (new_nread - old_nread) / tm.u_elapsed());
    
    for (size_t i = 0; i < ARRAY_SIZE(th); ++i) {
        args[i].times = 0;
    }
    for (size_t i = 0; i < ARRAY_SIZE(th); ++i) {
        ASSERT_EQ(0, bthread_join(th[i], nullptr));
    }
    ASSERT_EQ(0, s->SetFailed());
    s.release()->Dereference();
    pthread_join(rth, nullptr);
    ASSERT_EQ((brpc::Socket*)nullptr, global_sock);
    close(fds[0]);
}

void GetKeepaliveValue(int fd,
                       int& keepalive,
                       int& keepalive_idle,
                       int& keepalive_interval,
                       int& keepalive_count) {
    {
        socklen_t len = sizeof(keepalive);
        ASSERT_EQ(0, getsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &keepalive, &len));

    }

    {
        socklen_t len = sizeof(keepalive_idle);
#if defined(OS_MACOSX)
        ASSERT_EQ(0, getsockopt(fd, IPPROTO_TCP, TCP_KEEPALIVE, &keepalive_idle, &len));
#elif defined(OS_LINUX)
        ASSERT_EQ(0, getsockopt(fd, SOL_TCP, TCP_KEEPIDLE, &keepalive_idle, &len));
#endif
    }

    {
        socklen_t len = sizeof(keepalive_interval);
#if defined(OS_MACOSX)
        ASSERT_EQ(0, getsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &keepalive_interval, &len));
#elif defined(OS_LINUX)
        ASSERT_EQ(0, getsockopt(fd, SOL_TCP, TCP_KEEPINTVL, &keepalive_interval, &len));
#endif
    }

    {
        socklen_t len = sizeof(keepalive_count);
#if defined(OS_MACOSX)
        ASSERT_EQ(0, getsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &keepalive_count, &len));
#elif defined(OS_LINUX)
        ASSERT_EQ(0, getsockopt(fd, SOL_TCP, TCP_KEEPCNT, &keepalive_count, &len));
#endif
    }
}

void CheckNoKeepalive(int fd) {
    int keepalive = -1;
    socklen_t len = sizeof(keepalive);
    ASSERT_EQ(0, getsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &keepalive, &len));
    ASSERT_EQ(0, keepalive);
}

void CheckKeepalive(int fd,
                    bool expected_keepalive,
                    int expected_keepalive_idle,
                    int expected_keepalive_interval,
                    int expected_keepalive_count) {

    int keepalive = -1;
    int keepalive_idle = -1;
    int keepalive_interval = -1;
    int keepalive_count = -1;
    GetKeepaliveValue(fd, keepalive, keepalive_idle,
                      keepalive_interval, keepalive_count);
    if (expected_keepalive) {
        ASSERT_LT(0, keepalive);
    } else {
        ASSERT_EQ(0, keepalive);
        return;
    }
    ASSERT_EQ(expected_keepalive_idle, keepalive_idle);
    ASSERT_EQ(expected_keepalive_interval, keepalive_interval);
    ASSERT_EQ(expected_keepalive_count, keepalive_count);
}

TEST_F(SocketTest, derived_socket_connection_options) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    brpc::FLAGS_socket_keepalive = true;
    brpc::FLAGS_socket_keepalive_idle_s = 101;
    brpc::FLAGS_socket_keepalive_interval_s = 102;
    brpc::FLAGS_socket_keepalive_count = 103;
    brpc::FLAGS_socket_tcp_user_timeout_ms = 104;
    brpc::SocketOptions options;
    butil::fd_guard listening_fd;
    ASSERT_NO_FATAL_FAILURE(ListenOnFreePort(&options.remote_side, &listening_fd));
    options.keepalive_options.emplace();
    options.keepalive_options->keepalive_idle_s = 11;
    options.keepalive_options->keepalive_interval_s = 12;
    options.keepalive_options->keepalive_count = 13;
    options.tcp_user_timeout_ms = 1400;
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::get_or_new_client_side_messenger()->Create(options, &id));
    BRPC_SCOPE_EXIT { brpc::Socket::SetFailed(id); };
    brpc::SocketUniquePtr ptr;
    ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
    for (auto type : {brpc::CONNECTION_TYPE_SINGLE,
                      brpc::CONNECTION_TYPE_POOLED,
                      brpc::CONNECTION_TYPE_SHORT}) {
        SCOPED_TRACE(brpc::ConnectionTypeToString(type));
        brpc::SocketUniquePtr child;
        ASSERT_EQ(0, ptr->GetSocket(type, &child));
        BRPC_SCOPE_EXIT { child->SetFailed(); };
        const timespec deadline = butil::milliseconds_from_now(1000);
        butil::fd_guard fd(child->Connect(&deadline, nullptr, nullptr));
        ASSERT_GE(fd, 0) << berror();
        ASSERT_EQ(0, child->ResetFileDescriptor(fd.release()));
        ASSERT_NO_FATAL_FAILURE(CheckKeepalive(child->fd(), true, 11, 12, 13));
#if defined(OS_LINUX)
        int timeout_ms = 0;
        socklen_t len = sizeof(timeout_ms);
        ASSERT_EQ(0, getsockopt(child->fd(), IPPROTO_TCP, TCP_USER_TIMEOUT,
                               &timeout_ms, &len));
        EXPECT_EQ(options.tcp_user_timeout_ms, timeout_ms);
#endif
    }
}

struct SocketBufferValues {
    int recv_buffer;
    int send_buffer;

    SocketBufferValues() : recv_buffer(0), send_buffer(0) {}
};

void GetSocketBufferValues(int fd, SocketBufferValues* values) {
    socklen_t len = sizeof(values->recv_buffer);
    ASSERT_EQ(0, getsockopt(fd, SOL_SOCKET, SO_RCVBUF,
                            &values->recv_buffer, &len));
    len = sizeof(values->send_buffer);
    ASSERT_EQ(0, getsockopt(fd, SOL_SOCKET, SO_SNDBUF,
                            &values->send_buffer, &len));
}

void SetReferenceSocketBufferValues(int fd, int buffer_size) {
    if (buffer_size <= 0) {
        return;
    }
    ASSERT_EQ(0, setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buffer_size,
                            sizeof(buffer_size)));
    ASSERT_EQ(0, setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buffer_size,
                            sizeof(buffer_size)));
}

struct SocketBufferReference {
    SocketBufferValues listener;
    SocketBufferValues client;
    SocketBufferValues accepted;
};

void GetExpectedSocketBufferValues(int listener_buffer_size,
                                   int client_buffer_size,
                                   SocketBufferReference* expected) {
    // Compare sockets at the same TCP lifecycle stage. On macOS, the kernel
    // can adjust buffer sizes when a connection is established, so an unused
    // socket's getsockopt() values are not a valid connected-socket baseline.
    butil::fd_guard listener(socket(AF_INET, SOCK_STREAM, 0));
    ASSERT_GE(listener, 0);
    ASSERT_NO_FATAL_FAILURE(
        SetReferenceSocketBufferValues(listener, listener_buffer_size));
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ASSERT_EQ(0, bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)));
    ASSERT_EQ(0, listen(listener, 1));
    socklen_t addr_len = sizeof(addr);
    ASSERT_EQ(0, getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &addr_len));
    ASSERT_NO_FATAL_FAILURE(GetSocketBufferValues(listener, &expected->listener));

    butil::fd_guard client(socket(AF_INET, SOCK_STREAM, 0));
    ASSERT_GE(client, 0);
    ASSERT_NO_FATAL_FAILURE(
        SetReferenceSocketBufferValues(client, client_buffer_size));
    ASSERT_EQ(0, connect(client, reinterpret_cast<sockaddr*>(&addr), addr_len));
    butil::fd_guard accepted(accept(listener, nullptr, nullptr));
    ASSERT_GE(accepted, 0);
    ASSERT_NO_FATAL_FAILURE(GetSocketBufferValues(client, &expected->client));
    ASSERT_NO_FATAL_FAILURE(GetSocketBufferValues(accepted, &expected->accepted));
}

void CheckSocketBufferValues(int fd, const SocketBufferValues& expected) {
    SocketBufferValues actual;
    GetSocketBufferValues(fd, &actual);
    ASSERT_EQ(expected.recv_buffer, actual.recv_buffer);
    ASSERT_EQ(expected.send_buffer, actual.send_buffer);
}

TEST_F(SocketTest, keepalive) {
    int default_keepalive = 0;
    int default_keepalive_idle = 0;
    int default_keepalive_interval = 0;
    int default_keepalive_count = 0;
    {
        butil::fd_guard sockfd(socket(AF_INET, SOCK_STREAM, 0));
        ASSERT_GT(sockfd, 0);
        GetKeepaliveValue(sockfd, default_keepalive, default_keepalive_idle,
                          default_keepalive_interval, default_keepalive_count);
    }

    // Disable keepalive.
    {
        int sockfd = socket(AF_INET, SOCK_STREAM, 0);
        ASSERT_GT(sockfd, 0);
        brpc::SocketOptions options;
        options.fd = sockfd;
        brpc::SocketId id;
        ASSERT_EQ(0, brpc::Socket::Create(options, &id));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
        CheckNoKeepalive(ptr->fd());
        ASSERT_EQ(0, ptr->SetFailed());
    }

    int keepalive_idle = 1;
    int keepalive_interval = 2;
    int keepalive_count = 2;
    // Enable keepalive.
    {
        int sockfd = socket(AF_INET, SOCK_STREAM, 0);
        ASSERT_GT(sockfd, 0);
        brpc::SocketOptions options;
        options.fd = sockfd;
        options.keepalive_options.emplace();
        brpc::SocketId id;
        ASSERT_EQ(0, brpc::Socket::Create(options, &id));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
        CheckKeepalive(ptr->fd(), true, default_keepalive_idle,
                       default_keepalive_interval, default_keepalive_count);
        ASSERT_EQ(0, ptr->SetFailed());
    }

    // Enable keepalive and set keepalive idle.
    {
        int sockfd = socket(AF_INET, SOCK_STREAM, 0);
        ASSERT_GT(sockfd, 0);
        brpc::SocketOptions options;
        options.fd = sockfd;
        options.keepalive_options.emplace();
        options.keepalive_options->keepalive_idle_s = keepalive_idle;
        brpc::SocketId id;
        ASSERT_EQ(0, brpc::Socket::Create(options, &id));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
        CheckKeepalive(ptr->fd(), true, keepalive_idle,
                       default_keepalive_interval,
                       default_keepalive_count);
        ASSERT_EQ(0, ptr->SetFailed());
    }

    // Enable keepalive and set keepalive interval.
    {
        int sockfd = socket(AF_INET, SOCK_STREAM, 0);
        ASSERT_GT(sockfd, 0);
        brpc::SocketOptions options;
        options.fd = sockfd;
        options.keepalive_options.emplace();
        options.keepalive_options->keepalive_interval_s = keepalive_interval;
        brpc::SocketId id;
        ASSERT_EQ(0, brpc::Socket::Create(options, &id));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
        CheckKeepalive(ptr->fd(), true, default_keepalive_idle,
                       keepalive_interval, default_keepalive_count);
        ASSERT_EQ(0, ptr->SetFailed());
    }

    // Enable keepalive and set keepalive count.
    {
        int sockfd = socket(AF_INET, SOCK_STREAM, 0);
        ASSERT_GT(sockfd, 0);
        brpc::SocketOptions options;
        options.fd = sockfd;
        options.keepalive_options.emplace();
        options.keepalive_options->keepalive_count = keepalive_count;
        brpc::SocketId id;
        ASSERT_EQ(0, brpc::Socket::Create(options, &id));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
        CheckKeepalive(ptr->fd(), true, default_keepalive_idle,
                       default_keepalive_interval, keepalive_count);
        ASSERT_EQ(0, ptr->SetFailed());
    }

    // Enable keepalive and set keepalive idle, interval, count.
    {
        int sockfd = socket(AF_INET, SOCK_STREAM, 0);
        ASSERT_GT(sockfd, 0);
        brpc::SocketOptions options;
        options.fd = sockfd;
        options.keepalive_options.emplace();
        options.keepalive_options->keepalive_idle_s = keepalive_idle;
        options.keepalive_options->keepalive_interval_s = keepalive_interval;
        options.keepalive_options->keepalive_count = keepalive_count;
        brpc::SocketId id;
        ASSERT_EQ(0, brpc::Socket::Create(options, &id));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
        CheckKeepalive(ptr->fd(), true, keepalive_idle,
                       keepalive_interval, keepalive_count);
        ASSERT_EQ(0, ptr->SetFailed());
    }
}

TEST_F(SocketTest, keepalive_input_message) {
    // It is intentionally never deleted; mark it so it is not a reported leak.
    brpc::Acceptor* messenger = new brpc::Acceptor;
    ANNOTATE_LEAKING_OBJECT_PTR(messenger);
    butil::EndPoint point;
    butil::fd_guard listening_fd_guard;
    ASSERT_NO_FATAL_FAILURE(ListenOnFreePort(&point, &listening_fd_guard));
    // `StartAccept' takes over the fd below.
    const int listening_fd = listening_fd_guard.release();
    ASSERT_EQ(0, butil::make_non_blocking(listening_fd));
    ASSERT_EQ(0, messenger->StartAccept(listening_fd, -1, nullptr, false));

    int default_keepalive = 0;
    int default_keepalive_idle = 0;
    int default_keepalive_interval = 0;
    int default_keepalive_count = 0;
    {
        butil::fd_guard sockfd(socket(AF_INET, SOCK_STREAM, 0));
        ASSERT_GT(sockfd, 0);
        GetKeepaliveValue(sockfd, default_keepalive, default_keepalive_idle,
                          default_keepalive_interval, default_keepalive_count);
    }

    // Disable keepalive.
    {
        brpc::SocketOptions options;
        options.remote_side = point;
        options.connect_on_create = true;
        brpc::SocketId id = brpc::INVALID_SOCKET_ID;
        ASSERT_EQ(0, brpc::get_or_new_client_side_messenger()->Create(options, &id));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr)) << "id=" << id;
        ASSERT_GT(ptr->fd(), 0);
        CheckNoKeepalive(ptr->fd());
        ASSERT_EQ(0, ptr->SetFailed());
    }

    // Enable keepalive.
    brpc::FLAGS_socket_keepalive = true;
    {
        brpc::SocketOptions options;
        options.remote_side = point;
        options.connect_on_create = true;
        brpc::SocketId id = brpc::INVALID_SOCKET_ID;
        ASSERT_EQ(0, brpc::get_or_new_client_side_messenger()->Create(options, &id));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr)) << "id=" << id;
        ASSERT_GT(ptr->fd(), 0);
        CheckKeepalive(ptr->fd(), true, default_keepalive_idle,
                       default_keepalive_interval, default_keepalive_count);
        ASSERT_EQ(0, ptr->SetFailed());
    }

    // Enable keepalive and set keepalive idle.
    brpc::FLAGS_socket_keepalive_idle_s = 10;
    {
        brpc::SocketOptions options;
        options.remote_side = point;
        options.connect_on_create = true;
        brpc::SocketId id = brpc::INVALID_SOCKET_ID;
        ASSERT_EQ(0, brpc::get_or_new_client_side_messenger()->Create(options, &id));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr)) << "id=" << id;
        ASSERT_GT(ptr->fd(), 0);
        CheckKeepalive(ptr->fd(), true, brpc::FLAGS_socket_keepalive_idle_s,
                       default_keepalive_interval, default_keepalive_count);
        ASSERT_EQ(0, ptr->SetFailed());
    }

    // Enable keepalive and set keepalive idle, interval.
    brpc::FLAGS_socket_keepalive_interval_s = 10;
    {
        brpc::SocketOptions options;
        options.remote_side = point;
        options.connect_on_create = true;
        brpc::SocketId id = brpc::INVALID_SOCKET_ID;
        ASSERT_EQ(0, brpc::get_or_new_client_side_messenger()->Create(options, &id));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr)) << "id=" << id;
        ASSERT_GT(ptr->fd(), 0);
        CheckKeepalive(ptr->fd(), true, brpc::FLAGS_socket_keepalive_idle_s,
                       brpc::FLAGS_socket_keepalive_interval_s, default_keepalive_count);
        ASSERT_EQ(0, ptr->SetFailed());
    }

    // Enable keepalive and set keepalive idle, interval, count.
    brpc::FLAGS_socket_keepalive_count = 10;
    {
        brpc::SocketOptions options;
        options.remote_side = point;
        options.connect_on_create = true;
        brpc::SocketId id = brpc::INVALID_SOCKET_ID;
        ASSERT_EQ(0, brpc::get_or_new_client_side_messenger()->Create(options, &id));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr)) << "id=" << id;
        ASSERT_GT(ptr->fd(), 0);
        CheckKeepalive(ptr->fd(), true, brpc::FLAGS_socket_keepalive_idle_s,
                       brpc::FLAGS_socket_keepalive_interval_s,
                       brpc::FLAGS_socket_keepalive_count);
        ASSERT_EQ(0, ptr->SetFailed());
    }

    // Options of keepalive set by user have priority over Gflags.
    int keepalive_idle = 2;
    int keepalive_interval = 2;
    int keepalive_count = 2;
    {
        brpc::SocketOptions options;
        options.remote_side = point;
        options.connect_on_create = true;
        options.keepalive_options.emplace();
        options.keepalive_options->keepalive_idle_s = keepalive_idle;
        brpc::SocketId id = brpc::INVALID_SOCKET_ID;
        ASSERT_EQ(0, brpc::get_or_new_client_side_messenger()->Create(options, &id));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr)) << "id=" << id;
        ASSERT_GT(ptr->fd(), 0);
        CheckKeepalive(ptr->fd(), true, keepalive_idle,
                       brpc::FLAGS_socket_keepalive_interval_s,
                       brpc::FLAGS_socket_keepalive_count);
        ASSERT_EQ(0, ptr->SetFailed());
    }

    {
        brpc::SocketOptions options;
        options.remote_side = point;
        options.connect_on_create = true;
        options.keepalive_options.emplace();
        options.keepalive_options->keepalive_interval_s = keepalive_interval;
        brpc::SocketId id = brpc::INVALID_SOCKET_ID;
        ASSERT_EQ(0, brpc::get_or_new_client_side_messenger()->Create(options, &id));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr)) << "id=" << id;
        ASSERT_GT(ptr->fd(), 0);
        CheckKeepalive(ptr->fd(), true, brpc::FLAGS_socket_keepalive_idle_s,
                       keepalive_interval, brpc::FLAGS_socket_keepalive_count);
        ASSERT_EQ(0, ptr->SetFailed());
    }

    {
        brpc::SocketOptions options;
        options.remote_side = point;
        options.connect_on_create = true;
        options.keepalive_options.emplace();
        options.keepalive_options->keepalive_count = keepalive_count;
        brpc::SocketId id = brpc::INVALID_SOCKET_ID;
        ASSERT_EQ(0, brpc::get_or_new_client_side_messenger()->Create(options, &id));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr)) << "id=" << id;
        ASSERT_GT(ptr->fd(), 0);
        CheckKeepalive(ptr->fd(), true, brpc::FLAGS_socket_keepalive_idle_s,
                       brpc::FLAGS_socket_keepalive_interval_s, keepalive_count);
        ASSERT_EQ(0, ptr->SetFailed());
    }

    {
        brpc::SocketOptions options;
        options.remote_side = point;
        options.connect_on_create = true;
        options.keepalive_options.emplace();
        options.keepalive_options->keepalive_idle_s = keepalive_idle;
        options.keepalive_options->keepalive_interval_s = keepalive_interval;
        options.keepalive_options->keepalive_count = keepalive_count;
        brpc::SocketId id = brpc::INVALID_SOCKET_ID;
        ASSERT_EQ(0, brpc::get_or_new_client_side_messenger()->Create(options, &id));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr)) << "id=" << id;
        ASSERT_GT(ptr->fd(), 0);
        CheckKeepalive(ptr->fd(), true, keepalive_idle,
                       keepalive_interval, keepalive_count);
        ASSERT_EQ(0, ptr->SetFailed());
    }

    messenger->StopAccept(0);
    messenger->Join();
    ASSERT_EQ(-1, messenger->listened_fd());
    ASSERT_NO_FATAL_FAILURE(WaitForClosedFd(listening_fd));
}

TEST_F(SocketTest, socket_buffer_options_before_connect) {
    gflags::FlagSaver flag_saver;
    const int buffer_size = 256 * 1024;
    brpc::FLAGS_socket_recv_buffer_size = buffer_size;
    brpc::FLAGS_socket_send_buffer_size = buffer_size;

    SocketBufferReference expected;
    ASSERT_NO_FATAL_FAILURE(GetExpectedSocketBufferValues(0, buffer_size, &expected));

    butil::EndPoint point;
    butil::fd_guard listening_fd;
    ASSERT_NO_FATAL_FAILURE(ListenOnFreePort(&point, &listening_fd));

    brpc::SocketOptions options;
    options.remote_side = point;
    brpc::SocketId id = brpc::INVALID_SOCKET_ID;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));

    brpc::SocketUniquePtr ptr;
    ASSERT_EQ(0, brpc::Socket::Address(id, &ptr)) << "id=" << id;

    const timespec duetime = butil::milliseconds_from_now(1000);
    butil::fd_guard connected_fd(ptr->Connect(&duetime, nullptr, nullptr));
    ASSERT_GT(connected_fd, 0);
    CheckSocketBufferValues(connected_fd, expected.client);

    ASSERT_EQ(0, ptr->SetFailed());
}

TEST_F(SocketTest, socket_buffer_options_before_accept) {
    gflags::FlagSaver flag_saver;
    const int buffer_size = 256 * 1024;
    brpc::FLAGS_socket_recv_buffer_size = buffer_size;
    brpc::FLAGS_socket_send_buffer_size = buffer_size;

    SocketBufferReference expected;
    ASSERT_NO_FATAL_FAILURE(
        GetExpectedSocketBufferValues(buffer_size, buffer_size / 2, &expected));

    butil::EndPoint point;
    ASSERT_EQ(0, str2endpoint("127.0.0.1:0", &point));
    brpc::Server server;
    ASSERT_EQ(0, server.Start(point, nullptr));
    point = server.listen_address();

    brpc::Acceptor* messenger =
        brpc::ServerPrivateAccessor(&server).acceptor();
    ASSERT_TRUE(messenger != nullptr);
    ASSERT_GT(messenger->listened_fd(), 0);
    CheckSocketBufferValues(messenger->listened_fd(), expected.listener);

    // Accepted sockets should inherit the listener's buffer sizes, not use
    // the flags at accept time.
    brpc::FLAGS_socket_recv_buffer_size = buffer_size / 2;
    brpc::FLAGS_socket_send_buffer_size = buffer_size / 2;

    brpc::SocketOptions options;
    options.remote_side = point;
    options.connect_on_create = true;
    brpc::SocketId id = brpc::INVALID_SOCKET_ID;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));

    // ConnectionCount includes reserved slots before the accepted sockets
    // have been inserted into the connection map. Wait for publication, not
    // just for the connection slot to be acquired.
    std::vector<brpc::SocketId> connections;
    int64_t deadline = butil::cpuwide_time_us() + 5000000L;
    for (;;) {
        messenger->ListConnections(&connections);
        if (!connections.empty()) {
            break;
        }
        ASSERT_LT(butil::cpuwide_time_us(), deadline)
            << "Timed out waiting for the accepted socket to be published";
        bthread_usleep(1000);
    }
    ASSERT_EQ(1ul, connections.size());

    {
        brpc::SocketUniquePtr accepted_socket;
        ASSERT_EQ(0, brpc::Socket::Address(connections[0], &accepted_socket));
        ASSERT_GT(accepted_socket->fd(), 0);
        CheckSocketBufferValues(accepted_socket->fd(), expected.accepted);
        ASSERT_EQ(0, accepted_socket->SetFailed());
    }

    {
        brpc::SocketUniquePtr client_socket;
        ASSERT_EQ(0, brpc::Socket::Address(id, &client_socket));
        ASSERT_EQ(0, client_socket->SetFailed());
    }
    server.Stop(0);
    server.Join();
}

#if defined(OS_LINUX)
void CheckTCPUserTimeout(int fd, int expect_tcp_user_timeout) {
    int tcp_user_timeout = 0;
    socklen_t len = sizeof(tcp_user_timeout);
    ASSERT_EQ(0, getsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &tcp_user_timeout, &len) );
    ASSERT_EQ(tcp_user_timeout, expect_tcp_user_timeout);
}

TEST_F(SocketTest, tcp_user_timeout) {
    // It is intentionally never deleted; mark it so it is not a reported leak.
    brpc::Acceptor* messenger = new brpc::Acceptor;
    ANNOTATE_LEAKING_OBJECT_PTR(messenger);
    butil::EndPoint point;
    butil::fd_guard listening_fd_guard;
    ASSERT_NO_FATAL_FAILURE(ListenOnFreePort(&point, &listening_fd_guard));
    // `StartAccept' takes over the fd below.
    const int listening_fd = listening_fd_guard.release();
    ASSERT_EQ(0, butil::make_non_blocking(listening_fd));
    ASSERT_EQ(0, messenger->StartAccept(listening_fd, -1, nullptr, false));

    {
        brpc::SocketOptions options;
        options.remote_side = point;
        options.connect_on_create = true;
        brpc::SocketId id = brpc::INVALID_SOCKET_ID;
        ASSERT_EQ(0, brpc::Socket::Create(options, &id));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
        CheckTCPUserTimeout(ptr->fd(), 0);
        ASSERT_EQ(0, ptr->SetFailed());
    }

    {
        int tcp_user_timeout_ms = 1000;
        brpc::SocketOptions options;
        options.remote_side = point;
        options.connect_on_create = true;
        options.tcp_user_timeout_ms = tcp_user_timeout_ms;
        brpc::SocketId id = brpc::INVALID_SOCKET_ID;
        ASSERT_EQ(0, brpc::Socket::Create(options, &id));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
        CheckTCPUserTimeout(ptr->fd(), tcp_user_timeout_ms);
        ASSERT_EQ(0, ptr->SetFailed());
    }

    brpc::FLAGS_socket_tcp_user_timeout_ms = 2000;
    {
        brpc::SocketOptions options;
        options.remote_side = point;
        options.connect_on_create = true;
        brpc::SocketId id = brpc::INVALID_SOCKET_ID;
        ASSERT_EQ(0, brpc::get_or_new_client_side_messenger()->Create(options, &id));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
        CheckTCPUserTimeout(ptr->fd(), brpc::FLAGS_socket_tcp_user_timeout_ms);
        ASSERT_EQ(0, ptr->SetFailed());
    }
    {
        int tcp_user_timeout_ms = 3000;
        brpc::SocketOptions options;
        options.remote_side = point;
        options.connect_on_create = true;
        options.tcp_user_timeout_ms = tcp_user_timeout_ms;
        brpc::SocketId id = brpc::INVALID_SOCKET_ID;
        ASSERT_EQ(0, brpc::get_or_new_client_side_messenger()->Create(options, &id));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
        CheckTCPUserTimeout(ptr->fd(), tcp_user_timeout_ms);
        ASSERT_EQ(0, ptr->SetFailed());
    }

    messenger->StopAccept(0);
    messenger->Join();
    ASSERT_EQ(-1, messenger->listened_fd());
    ASSERT_NO_FATAL_FAILURE(WaitForClosedFd(listening_fd));
}
#endif

int HandleSocketSuccessWrite(bthread_id_t id, void* data, int error_code,
    const std::string& error_text) {
    auto success_count = static_cast<size_t*>(data);
    EXPECT_NE(nullptr, success_count);
    EXPECT_EQ(0, error_code);
    ++(*success_count);
    CHECK_EQ(0, bthread_id_unlock_and_destroy(id));
    return 0;
}

TEST_F(SocketTest, notify_on_success) {
    const size_t REP = 10000;
    int fds[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));

    brpc::SocketId id = 8888;
    butil::EndPoint dummy;
    ASSERT_EQ(0, str2endpoint("192.168.1.26:8080", &dummy));
    brpc::SocketOptions options;
    options.fd = fds[1];
    options.remote_side = dummy;
    options.user = new CheckRecycle;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr s;
    ASSERT_EQ(0, brpc::Socket::Address(id, &s));
    s->_ssl_state = brpc::SSL_OFF;
    ASSERT_EQ(2, brpc::NRefOfVRef(s->_versioned_ref));
    global_sock = s.get();
    ASSERT_TRUE(s.get());
    ASSERT_EQ(fds[1], s->fd());
    ASSERT_EQ(dummy, s->remote_side());
    ASSERT_EQ(id, s->id());

    pthread_t rth;
    ReaderArg reader_arg = { fds[0], 0 };
    pthread_create(&rth, nullptr, reader, &reader_arg);

    size_t success_count = 0;
    char buf[] = "hello reader side!";
    for (size_t c = 0; c < REP; ++c) {
        bthread_id_t write_id;
        ASSERT_EQ(0, bthread_id_create2(&write_id, &success_count,
            HandleSocketSuccessWrite));
        brpc::Socket::WriteOptions wopt;
        wopt.id_wait = write_id;
        wopt.notify_on_success = true;
        butil::IOBuf src;
        src.append(buf, 16);
        if (s->Write(&src, &wopt) != 0) {
            if (errno == brpc::EOVERCROWDED) {
                // The buf is full, sleep a while and retry.
                bthread_usleep(1000);
                --c;
                continue;
            }
            PLOG(ERROR) << "Fail to write into SocketId=" << id;
            break;
        }
    }
    bthread_usleep(1000 * 1000);

    ASSERT_EQ(0, s->SetFailed());
    s.release()->Dereference();
    pthread_join(rth, nullptr);
    ASSERT_EQ(REP, success_count);
    ASSERT_EQ((brpc::Socket*)nullptr, global_sock);
    close(fds[0]);
}

struct ShutdownWriterArg {
    size_t times;
    brpc::SocketId socket_id;
    bthread::CountdownEvent* done;
    butil::atomic<int> total_count;
    butil::atomic<int> success_count;
};

int HandleSocketShutdownWrite(bthread_id_t id, void* data, int error_code,
    const std::string& error_text) {
    auto arg = static_cast<ShutdownWriterArg*>(data);
    EXPECT_NE(nullptr, arg);
    EXPECT_TRUE(0 == error_code || brpc::ESHUTDOWNWRITE == error_code) << error_code;
    ++arg->total_count;
    if (0 == error_code) {
        ++arg->success_count;
    }
    CHECK_EQ(0, bthread_id_unlock_and_destroy(id));
    arg->done->signal();
    return 0;
}

void* ShutdownWriter(void* void_arg) {
    auto arg = static_cast<ShutdownWriterArg*>(void_arg);
    brpc::SocketUniquePtr sock;
    if (brpc::Socket::Address(arg->socket_id, &sock) < 0) {
        LOG(INFO) << "Fail to address SocketId=" << arg->socket_id;
        return nullptr;
    }
    for (size_t c = 0; c < arg->times; ++c) {
        bthread_id_t write_id;
        EXPECT_EQ(0, bthread_id_create2(&write_id, arg,
            HandleSocketShutdownWrite));
        brpc::Socket::WriteOptions wopt;
        wopt.id_wait = write_id;
        wopt.notify_on_success = true;
        wopt.shutdown_write = true;
        butil::IOBuf src;
        src.push_back('a');
        if (sock->Write(&src, &wopt) != 0) {
            if (errno == brpc::EOVERCROWDED) {
                // The buf is full, sleep a while and retry.
                bthread_usleep(1000);
                --c;
                continue;
            }
        }
    }
    return nullptr;
}

void TestShutdownWrite() {
    const size_t REP = 100;
    int fds[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));

    brpc::SocketId id = 8888;
    butil::EndPoint dummy;
    ASSERT_EQ(0, str2endpoint("192.168.1.26:8080", &dummy));
    brpc::SocketOptions options;
    options.fd = fds[1];
    options.remote_side = dummy;
    options.user = new CheckRecycle;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr s;
    ASSERT_EQ(0, brpc::Socket::Address(id, &s));
    s->_ssl_state = brpc::SSL_OFF;
    ASSERT_EQ(2, brpc::NRefOfVRef(s->_versioned_ref));
    global_sock = s.get();
    ASSERT_TRUE(s.get());
    ASSERT_EQ(fds[1], s->fd());
    ASSERT_EQ(dummy, s->remote_side());
    ASSERT_EQ(id, s->id());
    ASSERT_FALSE(s->IsWriteShutdown());

    pthread_t rth;
    ReaderArg reader_arg = { fds[0], 0 };
    pthread_create(&rth, nullptr, reader, &reader_arg);

    bthread_t th[3];
    const size_t expected_count = REP * ARRAY_SIZE(th);
    bthread::CountdownEvent done(expected_count);
    ShutdownWriterArg args[ARRAY_SIZE(th)];
    for (size_t i = 0; i < ARRAY_SIZE(th); ++i) {
        args[i].times = REP;
        args[i].socket_id = id;
        args[i].done = &done;
        args[i].total_count = 0;
        args[i].success_count = 0;
        bthread_start_background(&th[i], nullptr, ShutdownWriter, &args[i]);
    }

    for (size_t i = 0; i < ARRAY_SIZE(th); ++i) {
        ASSERT_EQ(0, bthread_join(th[i], nullptr));
    }
    const int wait_result = done.timed_wait(butil::seconds_from_now(5));
    if (wait_result == 0) {
        EXPECT_TRUE(s->IsWriteShutdown());
        EXPECT_FALSE(s->Failed());
        EXPECT_EQ(0, s->SetFailed());
    } else {
        s->SetFailed();
        done.wait();
    }
    s.release()->Dereference();
    pthread_join(rth, nullptr);
    ASSERT_EQ((brpc::Socket*)nullptr, global_sock);
    close(fds[0]);

    size_t total_count = 0;
    size_t success_count = 0;
    for (const auto& arg : args) {
        total_count += arg.total_count;
        success_count += arg.success_count;
    }
    ASSERT_EQ(0, wait_result);
    ASSERT_EQ(expected_count, total_count);
    EXPECT_EQ((size_t)1, reader_arg.nread);
    EXPECT_EQ((size_t)1, success_count);
}

TEST_F(SocketTest, shutdown_write) {
    for (int i = 0; i < 100; ++i) {
        TestShutdownWrite();
        if (::testing::Test::HasFailure()) {
            return;
        }
    }
}

// A parsing context taking a while to be described, during which the bthread
// parsing messages of the socket may reset the context.
class SlowDescribedContext : public brpc::Destroyable, public brpc::Describable {
public:
    SlowDescribedContext(bthread::CountdownEvent* describing,
                         butil::atomic<int>* ndestroyed)
        : _describing(describing)
        , _ndestroyed(ndestroyed)
        , _name("SlowDescribedContext") {}

    void Describe(std::ostream& os, const brpc::DescribeOptions&) const override {
        _describing->signal();
        // Not bthread_usleep(): DebugSocket() describes under a pthread mutex.
        usleep(100000);
        os << _name;
    }

    void Destroy() override {
        _ndestroyed->fetch_add(1);
        delete this;
    }

private:
    bthread::CountdownEvent* _describing;
    butil::atomic<int>* _ndestroyed;
    std::string _name;
};

struct DebugSocketArg {
    brpc::SocketId id;
    bthread::CountdownEvent* describing;
    std::string description;
    int reset_error;
};

void* DescribeSocket(void* void_arg) {
    DebugSocketArg* arg = static_cast<DebugSocketArg*>(void_arg);
    std::ostringstream os;
    brpc::Socket::DebugSocket(os, arg->id);
    arg->description = os.str();
    return nullptr;
}

void* ResetParsingContextWhileDescribing(void* void_arg) {
    DebugSocketArg* arg = static_cast<DebugSocketArg*>(void_arg);
    brpc::SocketUniquePtr s;
    arg->reset_error = arg->describing->wait();
    if (arg->reset_error == 0) {
        arg->reset_error = brpc::Socket::Address(arg->id, &s);
    }
    if (arg->reset_error == 0) {
        // What InputMessenger does before trying other protocols.
        s->reset_parsing_context(nullptr);
    }
    return nullptr;
}

TEST_F(SocketTest, debug_socket_keeps_parsing_context_alive) {
    brpc::SocketId id;
    brpc::SocketOptions options;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr s;
    ASSERT_EQ(0, brpc::Socket::Address(id, &s));

    bthread::CountdownEvent describing(1);
    butil::atomic<int> ndestroyed(0);
    s->reset_parsing_context(new SlowDescribedContext(&describing, &ndestroyed));

    DebugSocketArg arg = { id, &describing, "", 0 };
    bthread_t describer;
    ASSERT_EQ(0, bthread_start_background(&describer, nullptr, DescribeSocket, &arg));
    // Reset in a pthread: signaling a bthread in Describe() would switch to
    // it on the worker of the describer, which holds a pthread mutex.
    pthread_t resetter;
    ASSERT_EQ(0, pthread_create(&resetter, nullptr,
                                ResetParsingContextWhileDescribing, &arg));
    ASSERT_EQ(0, bthread_join(describer, nullptr));
    ASSERT_EQ(0, pthread_join(resetter, nullptr));

    ASSERT_EQ(0, arg.reset_error);
    ASSERT_NE(std::string::npos, arg.description.find("parsing_context="))
        << arg.description;
    ASSERT_NE(std::string::npos, arg.description.find("SlowDescribedContext"))
        << arg.description;
    ASSERT_EQ(1, ndestroyed.load());
    ASSERT_EQ(nullptr, s->parsing_context());
    ASSERT_EQ(0, s->SetFailed());
}

TEST_F(SocketTest, packed_ptr) {
    brpc::PackedPtr<int> ptr;
    ASSERT_EQ(nullptr, ptr.get());
    ASSERT_EQ(0, ptr.extra());

    int a = 1;
    uint16_t b = 2;
    ptr.set(&a);
    ASSERT_EQ(&a, ptr.get());
    *ptr.get() = b;
    ASSERT_EQ(a, b);
    ptr.set_extra(b);
    ASSERT_EQ(b, ptr.extra());
    ptr.reset();
    ptr.reset_extra();
    ASSERT_EQ(nullptr, ptr.get());
    ASSERT_EQ(0, ptr.extra());

    int c = 3;
    uint16_t d = 4;
    ptr.set_ptr_and_extra(&c, d);
    ASSERT_EQ(&c, ptr.get());
    ASSERT_EQ(d, ptr.extra());
    ptr.reset_ptr_and_extra();
    ASSERT_EQ(nullptr, ptr.get());
    ASSERT_EQ(0, ptr.extra());
}

TEST_F(SocketTest, main_socket_mode) {
    brpc::GlobalInitializeOrDie();
    // FIXME(gejun): Messenger has to be new otherwise quitting may crash.
    brpc::Acceptor* messenger = new brpc::Acceptor;
    brpc::InputMessageHandler pairs[] = {
        { brpc::policy::ParseHuluMessage,
          EchoProcessHuluRequest, NULL, NULL, "dummy_hulu" }
    };

    butil::EndPoint point;
    butil::fd_guard listener;
    ASSERT_NO_FATAL_FAILURE(ListenOnFreePort(&point, &listener));
    const int listening_fd = listener;
    ASSERT_EQ(0, butil::make_non_blocking(listening_fd));
    ASSERT_EQ(0, messenger->AddHandler(pairs[0]));
    ASSERT_EQ(0, messenger->StartAccept(listening_fd, -1, NULL, false));
    listener.release();  // Acceptor owns the listening descriptor now.
    auto stop_accepting = butil::MakeScopeGuard([&] {
        messenger->StopAccept(0);
        messenger->Join();
        EXPECT_EQ(-1, messenger->listened_fd());
        WaitForClosedFd(listening_fd);
    });

    brpc::SocketOptions options;
    options.remote_side = point;
    options.main_socket_mode = true;

    brpc::SocketId id = brpc::INVALID_SOCKET_ID;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr s;
    ASSERT_EQ(0, brpc::Socket::Address(id, &s));

    brpc::SocketUniquePtr ptr;
    brpc::SocketUniquePtr short_socket;
    auto release_sockets = butil::MakeScopeGuard([&] {
        if (ptr) {
            ptr->SetFailed();
        }
        if (short_socket) {
            short_socket->SetFailed();
        }
        s->SetFailed();
    });

    char buf[64];
    size_t meta_len = 4;
    *(uint32_t*)(buf + 12) = *(uint32_t*)"Meta";
    size_t len = snprintf(buf + 12 + meta_len,
                                sizeof(buf) - 12 - meta_len,
                                "hello world!");
    memcpy(buf, "HULU", 4);
    // HULU uses host byte order directly...
    *(uint32_t*)(buf + 4) = len + meta_len;
    *(uint32_t*)(buf + 8) = meta_len;

    butil::IOBuf data;
    data.append(buf, 12 + meta_len + len);
    ASSERT_EQ(12 + meta_len + len, data.length());
    ASSERT_EQ(-1, s->Write(&data));
    ASSERT_EQ(EINVAL, errno);
    ASSERT_FALSE(data.empty());

    ASSERT_EQ(0, s->GetSocket(brpc::CONNECTION_TYPE_SINGLE, &ptr));
    ASSERT_NE(id, ptr->id());
    ASSERT_FALSE(ptr->Failed());
    ASSERT_EQ(0, ptr->Write(&data));
    ASSERT_TRUE(data.empty());

    // The single connection is cached in _single_socket_id, so a second
    // request must return the very same sub socket instead of creating a new
    // one each time. (Regression: GetSingleSocket used to CAS the id into the
    // wrong field, so every call leaked a fresh socket.)
    brpc::SocketId single_id = ptr->id();
    brpc::SocketUniquePtr single_again;
    ASSERT_EQ(0, s->GetSocket(brpc::CONNECTION_TYPE_SINGLE, &single_again));
    ASSERT_EQ(single_id, single_again->id());
    ASSERT_EQ(brpc::CONNECTION_TYPE_SINGLE, single_again->connection_type());

    ASSERT_EQ(0, s->GetSocket(brpc::CONNECTION_TYPE_SHORT, &short_socket));
    ASSERT_NE(id, short_socket->id());
    ASSERT_FALSE(short_socket->Failed());
    data.append(buf, 12 + meta_len + len);
    ASSERT_EQ(0, short_socket->Write(&data));
    ASSERT_TRUE(data.empty());

    ASSERT_EQ(0, s->GetSocket(brpc::CONNECTION_TYPE_POOLED, &ptr));
    ASSERT_NE(id, ptr->id());
    ASSERT_FALSE(ptr->Failed());
    EXPECT_EQ(brpc::CONNECTION_TYPE_POOLED, ptr->connection_type());
    data.append(buf, 12 + meta_len + len);
    ASSERT_EQ(0, ptr->Write(&data));
    ASSERT_TRUE(data.empty());
}
