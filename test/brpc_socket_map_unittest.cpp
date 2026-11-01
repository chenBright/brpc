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

#include <gtest/gtest.h>
#include <gflags/gflags.h>
#include "butil/time.h"
#include "butil/memory/scope_guard.h"
#include "brpc/socket.h"
#include "brpc/socket_map.h"
#include "brpc/reloadable_flags.h"

namespace brpc {
DECLARE_int32(health_check_interval);
DECLARE_int32(idle_timeout_second);
DECLARE_int32(defer_close_second);
DECLARE_int32(max_connection_pool_size);
} // namespace brpc

namespace {
butil::EndPoint g_endpoint;
brpc::SocketMapKey g_key(g_endpoint);

void* worker(void*) {
    const int ROUND = 2;
    const int COUNT = 1000;
    brpc::SocketId id;
    for (int i = 0; i < ROUND * 2; ++i) {
        for (int j = 0; j < COUNT; ++j) {
            if (i % 2 == 0) {
                EXPECT_EQ(0, brpc::SocketMapInsert(g_key, &id));
            } else {
                brpc::SocketMapRemove(g_key);
            }
        }
    }
    return nullptr;
}

class SocketMapTest : public ::testing::Test{
protected:
    SocketMapTest(){};
    virtual ~SocketMapTest(){};
    virtual void SetUp(){};
    virtual void TearDown(){};
};

class MainSocketCreator : public brpc::SocketCreator {
public:
    int CreateSocket(const brpc::SocketOptions& options,
                     brpc::SocketId* id) override {
        return brpc::get_or_new_client_side_messenger()->Create(options, id);
    }
};

class SocketMapDeferCloseTest : public ::testing::Test {
protected:
    void SetUp() override {
        brpc::SocketMapOptions options;
        options.socket_creator = new MainSocketCreator;
        options.defer_close_second_dynamic = &_defer_seconds;
        options.defer_close_respect_idle_dynamic = &_respect_idle;
        // Leave idle_timeout_second disabled: tests control timestamps and
        // removals directly, without racing a background watcher.
        ASSERT_EQ(0, _map.Init(options));
        brpc::SocketOptions socket_options;
        socket_options.main_socket_mode = true;
        ASSERT_EQ(0, _map.Insert(g_key, &_id, socket_options));
        ASSERT_EQ(0, brpc::Socket::Address(_id, &_main));
    }

    void TearDown() override {
        _defer_seconds = 0;
        // The test may leave either an orphan or one routing reference.
        _map.RemoveInternal(g_key, brpc::INVALID_SOCKET_ID, true);
        _map.Remove(g_key, brpc::INVALID_SOCKET_ID);
        _main.reset();
    }

    static void SetActivity(brpc::Socket* socket, int64_t read_us,
                            int64_t write_us) {
        socket->_last_readtime_us.store(read_us, butil::memory_order_relaxed);
        socket->_last_writetime_us.store(write_us, butil::memory_order_relaxed);
    }

    int _defer_seconds{2};
    bool _respect_idle{true};
    brpc::SocketMap _map;
    brpc::SocketId _id{brpc::INVALID_SOCKET_ID};
    brpc::SocketUniquePtr _main;
};

TEST_F(SocketMapDeferCloseTest, cached_io_activity_survives_channel_reuse) {
    brpc::SocketUniquePtr single;
    brpc::SocketUniquePtr agent;
    ASSERT_EQ(0, _main->GetSocket(brpc::CONNECTION_TYPE_SINGLE, &single));
    ASSERT_EQ(0, _main->GetAgentSocket(&agent, nullptr));
    for (bool active_agent : {false, true}) {
        SCOPED_TRACE(::testing::Message() << "active_agent=" << active_agent);
        int64_t now_us = butil::cpuwide_time_us();
        int64_t old_us = now_us - 10000000L;
        SetActivity(_main.get(), old_us, old_us);
        SetActivity(single.get(), old_us, old_us);
        SetActivity(agent.get(), old_us, old_us);
        brpc::Socket* active = active_agent ? agent.get() : single.get();
        // Exercise both read and write activity, with both caches populated.
        SetActivity(active, active_agent ? old_us : now_us,
                    active_agent ? now_us : old_us);
        _map.Remove(g_key, _id);
        brpc::SocketId found;
        ASSERT_EQ(0, _map.Find(g_key, &found));
        ASSERT_EQ(_id, found);

        // A second Channel reuses the routing agent and its I/O connection.
        brpc::SocketOptions options;
        options.main_socket_mode = true;
        ASSERT_EQ(0, _map.Insert(g_key, &found, options));
        ASSERT_EQ(_id, found);
        SetActivity(active, butil::cpuwide_time_us(), old_us);
        _map.Remove(g_key, _id);
        ASSERT_EQ(0, _map.Find(g_key, &found));
        EXPECT_FALSE(_main->IsLogOff());

        // Restore a routing reference for the next iteration and cleanup.
        ASSERT_EQ(0, _map.Insert(g_key, &found, options));
        ASSERT_EQ(_id, found);
    }
}

TEST_F(SocketMapDeferCloseTest, idle_cached_connections_close_on_first_removal) {
    brpc::SocketUniquePtr single;
    brpc::SocketUniquePtr agent;
    ASSERT_EQ(0, _main->GetSocket(brpc::CONNECTION_TYPE_SINGLE, &single));
    ASSERT_EQ(0, _main->GetAgentSocket(&agent, nullptr));
    int64_t old_us = butil::cpuwide_time_us() - 10000000L;
    SetActivity(_main.get(), old_us, old_us);
    SetActivity(single.get(), old_us, old_us);
    SetActivity(agent.get(), old_us, old_us);
    _map.Remove(g_key, _id);
    brpc::SocketId found;
    EXPECT_EQ(-1, _map.Find(g_key, &found));
    EXPECT_TRUE(_main->IsLogOff());
}

TEST_F(SocketMapDeferCloseTest, failed_cached_connections_are_not_replaced) {
    brpc::SocketUniquePtr single;
    brpc::SocketUniquePtr agent;
    ASSERT_EQ(0, _main->GetSocket(brpc::CONNECTION_TYPE_SINGLE, &single));
    ASSERT_EQ(0, _main->GetAgentSocket(&agent, nullptr));
    brpc::SocketId single_id = single->id();
    brpc::SocketId agent_id = agent->id();
    int64_t old_us = butil::cpuwide_time_us() - 10000000L;
    SetActivity(_main.get(), old_us, old_us);
    // Recent timestamps on failed/recycled connections must not postpone
    // removal or cause a replacement connection to be created.
    ASSERT_EQ(0, single->SetFailed());
    single.reset();
    ASSERT_EQ(-1, brpc::Socket::Status(single_id));
    ASSERT_EQ(0, agent->SetFailed());
    _map.Remove(g_key, _id);
    brpc::SocketId found;
    EXPECT_EQ(-1, _map.Find(g_key, &found));
    EXPECT_EQ(single_id, _main->_single_socket_id.load());
    EXPECT_EQ(agent_id, _main->_agent_socket_id.load());
}

TEST_F(SocketMapDeferCloseTest, idle_agent_without_connection_does_not_connect) {
    int64_t old_us = butil::cpuwide_time_us() - 10000000L;
    SetActivity(_main.get(), old_us, old_us);
    _map.Remove(g_key, _id);
    brpc::SocketId found;
    EXPECT_EQ(-1, _map.Find(g_key, &found));
    EXPECT_EQ(brpc::INVALID_SOCKET_ID, _main->_single_socket_id.load());
    EXPECT_EQ(brpc::INVALID_SOCKET_ID, _main->_agent_socket_id.load());
}

TEST_F(SocketMapTest, disable_health_check) {
    int32_t old_interval = brpc::FLAGS_health_check_interval;
    brpc::FLAGS_health_check_interval = 0;
    brpc::SocketId id;
    ASSERT_EQ(-1, brpc::SocketMapFind(g_key, &id));
    ASSERT_EQ(0, brpc::SocketMapInsert(g_key, &id));
    ASSERT_EQ(0, brpc::SocketMapFind(g_key, &id));
    {
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
    }
    ASSERT_EQ(0, brpc::Socket::SetFailed(id));

    brpc::SocketUniquePtr ptr;
    // The socket should not be recycled,
    // because SocketMap holds a reference to it.
    ASSERT_EQ(1, brpc::Socket::AddressFailedAsWell(id, &ptr));
    ASSERT_EQ(2, ptr->nref());
    brpc::SocketMapRemove(g_key);
    // After removing the socket, `ptr' holds the last reference.
    ASSERT_EQ(1, ptr->nref());
    ASSERT_EQ(-1, brpc::SocketMapFind(g_key, &id));
    brpc::FLAGS_health_check_interval = old_interval;
}

TEST_F(SocketMapTest, idle_timeout) {
    const int TIMEOUT = 1;
    const int NTHREAD = 10;
    brpc::FLAGS_defer_close_second = TIMEOUT;
    pthread_t tids[NTHREAD];
    for (int i = 0; i < NTHREAD; ++i) {
        ASSERT_EQ(0, pthread_create(&tids[i], nullptr, worker, nullptr));
    }
    for (int i = 0; i < NTHREAD; ++i) {
        ASSERT_EQ(0, pthread_join(tids[i], nullptr));
    }
    brpc::SocketId id;
    // Socket still exists since it has not reached timeout yet
    ASSERT_EQ(0, brpc::SocketMapFind(g_key, &id));
    usleep(TIMEOUT * 1000000L + 1100000L);
    // Socket should be removed after timeout
    ASSERT_EQ(-1, brpc::SocketMapFind(g_key, &id));

    brpc::FLAGS_defer_close_second = TIMEOUT * 10;
    ASSERT_EQ(0, brpc::SocketMapInsert(g_key, &id));
    brpc::SocketMapRemove(g_key);
    ASSERT_EQ(0, brpc::SocketMapFind(g_key, &id));
    // Change `FLAGS_idle_timeout_second' to 0 to disable checking
    brpc::FLAGS_defer_close_second = 0;
    usleep(1100000L);
    // And then Socket should be removed
    ASSERT_EQ(-1, brpc::SocketMapFind(g_key, &id));

    brpc::SocketId main_id;
    ASSERT_EQ(0, brpc::SocketMapInsert(g_key, &main_id));
    brpc::FLAGS_idle_timeout_second = TIMEOUT;
    brpc::SocketUniquePtr main_ptr;
    brpc::SocketUniquePtr ptr;
    ASSERT_EQ(0, brpc::Socket::Address(main_id, &main_ptr));
    ASSERT_EQ(0, main_ptr->GetSocket(brpc::CONNECTION_TYPE_POOLED, &ptr));
    ASSERT_TRUE(main_ptr.get());
    main_ptr.reset();
    id = ptr->id();
    ptr->ReturnToPool();
    ptr.reset(nullptr);
    usleep(TIMEOUT * 1000000L + 2000000L);
    // Pooled connection should be `ReleaseAdditionalReference',
    // which destroyed the Socket. As a result `GetSocketFromPool'
    // should return a new one
    ASSERT_EQ(0, brpc::Socket::Address(main_id, &main_ptr));
    ASSERT_EQ(0, main_ptr->GetSocket(brpc::CONNECTION_TYPE_POOLED, &ptr));
    ASSERT_TRUE(main_ptr.get());
    main_ptr.reset();
    ASSERT_NE(id, ptr->id());
    brpc::SocketMapRemove(g_key);
}

TEST_F(SocketMapTest, failed_main_still_reclaims_idle_pooled_connections) {
    brpc::SocketMap map;
    brpc::SocketMapOptions map_options;
    map_options.socket_creator = new MainSocketCreator;
    map_options.idle_timeout_second = 1;
    ASSERT_EQ(0, map.Init(map_options));
    brpc::SocketOptions options;
    options.main_socket_mode = true;
    // Keep the agent failed for the whole test, while SocketMap retains it.
    options.health_check_interval_s = -1;
    brpc::SocketId id;
    ASSERT_EQ(0, map.Insert(g_key, &id, options));
    auto cleanup = butil::MakeScopeGuard([&] { map.Remove(g_key, id); });
    brpc::SocketUniquePtr main;
    ASSERT_EQ(0, brpc::Socket::Address(id, &main));
    ASSERT_EQ(0, main->SetFailed());
    ASSERT_FALSE(main->IsLogOff());
    brpc::SocketUniquePtr pooled;
    ASSERT_EQ(0, main->GetSocket(brpc::CONNECTION_TYPE_POOLED, &pooled));
    const brpc::SocketId pooled_id = pooled->id();
    const int64_t old_us = butil::cpuwide_time_us() - 10000000L;
    pooled->_last_readtime_us.store(old_us, butil::memory_order_relaxed);
    pooled->_last_writetime_us.store(old_us, butil::memory_order_relaxed);
    ASSERT_EQ(0, pooled->ReturnToPool());
    pooled.reset();
    const int64_t deadline = butil::cpuwide_time_us() + 5000000L;
    while (brpc::Socket::Status(pooled_id) != -1 &&
           butil::cpuwide_time_us() < deadline) {
        bthread_usleep(1000);
    }
    EXPECT_EQ(-1, brpc::Socket::Status(pooled_id));
    EXPECT_TRUE(main->Failed());
    brpc::SocketId found;
    EXPECT_EQ(0, map.Find(g_key, &found));
    EXPECT_EQ(id, found);
}

TEST_F(SocketMapTest, max_pool_size) {
    const int MAXSIZE = 5;
    const int TOTALSIZE = MAXSIZE + 5;
    brpc::FLAGS_max_connection_pool_size = MAXSIZE;

    brpc::SocketId main_id;
    ASSERT_EQ(0, brpc::SocketMapInsert(g_key, &main_id));

    brpc::SocketUniquePtr ptrs[TOTALSIZE];
    for (int i = 0; i < TOTALSIZE; ++i) {
        brpc::SocketUniquePtr main_ptr;
        ASSERT_EQ(0, brpc::Socket::Address(main_id, &main_ptr));
        ASSERT_EQ(0, main_ptr->GetSocket(brpc::CONNECTION_TYPE_POOLED, &ptrs[i]));
        ASSERT_TRUE(main_ptr.get());
        main_ptr.reset();
    }
    for (int i = 0; i < TOTALSIZE; ++i) {
        ASSERT_EQ(0, ptrs[i]->ReturnToPool());
    }
    std::vector<brpc::SocketId> ids;
    brpc::SocketUniquePtr main_ptr;
    ASSERT_EQ(0, brpc::Socket::Address(main_id, &main_ptr));
    main_ptr->ListPooledSockets(&ids);
    EXPECT_EQ(MAXSIZE, (int)ids.size());
    // The last few Sockets should be `SetFailed' by `ReturnSocketToPool'
    for (int i = MAXSIZE; i < TOTALSIZE; ++i) {
        EXPECT_TRUE(ptrs[i]->Failed());
    }
}

} //namespace

int main(int argc, char* argv[]) {
    butil::str2endpoint("127.0.0.1:12345", &g_key.peer.addr);
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
