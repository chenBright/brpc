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


#include <algorithm>                                           // std::set_union
#include <array>
#include <cmath>                                               // std::ceil
#include <limits>                                              // numeric_limits
#include <gflags/gflags.h>
#include <openssl/md5.h>
#include "butil/containers/flat_map.h"
#include "butil/errno.h"
#include "butil/strings/string_number_conversions.h"
#include "brpc/socket.h"
#include "brpc/reloadable_flags.h"
#include "brpc/policy/consistent_hashing_load_balancer.h"
#include "brpc/policy/hasher.h"

namespace brpc {
namespace policy {

DEFINE_int32(chash_num_replicas, 100,
             "default number of replicas per server in chash, "
             "overridable per channel with the `replicas' parameter");
DEFINE_bool(consistent_hashing_enable_server_tag, false,
             "if consistent hashing enable server with tag");
DEFINE_double(chash_bounded_load_factor, 1.25,
              "default capacity factor of bounded-load consistent hashing"
              "(c_*_bl): a server takes at most ceil(factor * average "
              "in-flight) requests before overflowing to its ring successor, "
              "overridable per channel with the `load_factor' parameter");

static bool ValidateLoadFactor(const char*, double factor) {
    return factor > 1.0;
}
BRPC_VALIDATE_GFLAG(chash_bounded_load_factor, ValidateLoadFactor);

// Defined in hasher.cpp.
const char* GetHashName(HashFunc hasher);

class ReplicaPolicy {
public:
    virtual ~ReplicaPolicy() = default;

    virtual bool Build(ServerId server, 
                       size_t num_replicas,
                       std::vector<ConsistentHashingLoadBalancer::Node>* replicas) const = 0;
    virtual const char* name() const = 0;
};

class DefaultReplicaPolicy : public ReplicaPolicy {
public:
    DefaultReplicaPolicy(HashFunc hash) : _hash_func(hash) {}

    virtual bool Build(ServerId server,
                       size_t num_replicas,
                       std::vector<ConsistentHashingLoadBalancer::Node>* replicas) const;

    virtual const char* name() const { return GetHashName(_hash_func); }

private:
    HashFunc _hash_func;
};

bool DefaultReplicaPolicy::Build(ServerId server,
                                 size_t num_replicas,
                                 std::vector<ConsistentHashingLoadBalancer::Node>* replicas) const {
    SocketUniquePtr ptr;
    if (Socket::AddressFailedAsWell(server.id, &ptr) == -1) {
        return false;
    }
    replicas->clear();
    for (size_t i = 0; i < num_replicas; ++i) {
        char host[256];
        int len = 0;
        if (!FLAGS_consistent_hashing_enable_server_tag) {
            len = snprintf(host, sizeof(host), "%s-%lu",
                           endpoint2str(ptr->remote_side()).c_str(), i);
        } else {
            len = snprintf(host, sizeof(host), "%s-%lu-%s",
                           endpoint2str(ptr->remote_side()).c_str(), i, server.tag.c_str());
        }
        if (len < 0 || static_cast<size_t>(len) >= sizeof(host)) {
            LOG(ERROR) << "Invalid consistent hashing replica key length=" << len;
            return false;
        }
        ConsistentHashingLoadBalancer::Node node;
        node.hash = _hash_func(host, len);
        node.server_sock = server;
        node.server_addr = ptr->remote_side();
        replicas->push_back(node);
    }
    return true;
}

class KetamaReplicaPolicy : public ReplicaPolicy {
public:
    virtual bool Build(ServerId server,
                       size_t num_replicas,
                       std::vector<ConsistentHashingLoadBalancer::Node>* replicas) const;

    virtual const char* name() const { return "ketama"; }
};

bool KetamaReplicaPolicy::Build(ServerId server,
                                size_t num_replicas,
                                std::vector<ConsistentHashingLoadBalancer::Node>* replicas) const {
    SocketUniquePtr ptr;
    if (Socket::AddressFailedAsWell(server.id, &ptr) == -1) {
        return false;
    }
    replicas->clear();
    const size_t points_per_hash = 4;
    CHECK(num_replicas % points_per_hash == 0)
        << "Ketam hash replicas number(" << num_replicas << ") should be n*4";
    for (size_t i = 0; i < num_replicas / points_per_hash; ++i) {
        char host[256];
        int len = 0;
        if (!FLAGS_consistent_hashing_enable_server_tag) {
            len = snprintf(host, sizeof(host), "%s-%lu",
                           endpoint2str(ptr->remote_side()).c_str(), i);
        } else {
            len = snprintf(host, sizeof(host), "%s-%lu-%s",
                           endpoint2str(ptr->remote_side()).c_str(), i, server.tag.c_str());
        }
        if (len < 0 || static_cast<size_t>(len) >= sizeof(host)) {
            LOG(ERROR) << "Invalid consistent hashing replica key length=" << len;
            return false;
        }
        unsigned char digest[MD5_DIGEST_LENGTH];
        MD5HashSignature(host, len, digest);
        for (size_t j = 0; j < points_per_hash; ++j) {
            ConsistentHashingLoadBalancer::Node node;
            node.server_sock = server;
            node.server_addr = ptr->remote_side();
            node.hash = ((uint32_t) (digest[3 + j * 4] & 0xFF) << 24)
                      | ((uint32_t) (digest[2 + j * 4] & 0xFF) << 16)
                      | ((uint32_t) (digest[1 + j * 4] & 0xFF) << 8)
                      | (digest[0 + j * 4] & 0xFF);
            replicas->push_back(node);
        }
    }
    return true;
}

namespace {

pthread_once_t s_replica_policy_once = PTHREAD_ONCE_INIT;
const std::array<const ReplicaPolicy*, CONS_HASH_LB_LAST>* g_replica_policy = nullptr;

void InitReplicaPolicy() {
    g_replica_policy = new std::array<const ReplicaPolicy*, CONS_HASH_LB_LAST>({
        new DefaultReplicaPolicy(MurmurHash32),
        new DefaultReplicaPolicy(MD5Hash32),
        new KetamaReplicaPolicy
    });
}

inline const ReplicaPolicy* GetReplicaPolicy(ConsistentHashingLoadBalancerType type) {
    pthread_once(&s_replica_policy_once, InitReplicaPolicy);
    return g_replica_policy->at(type);
}

} // namespace

ConsistentHashingLoadBalancer::ConsistentHashingLoadBalancer(
    ConsistentHashingLoadBalancerType type)
    : _num_replicas(FLAGS_chash_num_replicas), _type(type) {
    CHECK(GetReplicaPolicy(_type))
        << "Fail to find replica policy for consistency lb type: '" << _type << '\'';
}

size_t ConsistentHashingLoadBalancer::AddBatch(
        std::vector<Node> &bg, const std::vector<Node> &fg, 
        const std::vector<Node> &servers, bool *executed) {
    if (*executed) {
        // Hack DBD
        return fg.size() - bg.size();
    }
    *executed = true;
    bg.resize(fg.size() + servers.size());
    bg.resize(std::set_union(fg.begin(), fg.end(), 
                             servers.begin(), servers.end(), bg.begin())
              - bg.begin());
    return bg.size() - fg.size();
}

size_t ConsistentHashingLoadBalancer::RemoveBatch(
        std::vector<Node> &bg, const std::vector<Node> &fg,
        const std::vector<ServerId> &servers, bool *executed) {
    if (*executed) {
        return bg.size() - fg.size();
    }
    *executed = true;
    if (servers.empty()) {
        bg = fg;
        return 0;
    }
    butil::FlatSet<ServerId> id_set;
    bool use_set = true;
    if (id_set.init(servers.size() * 2) == 0) {
        for (size_t i = 0; i < servers.size(); ++i) {
            if (id_set.insert(servers[i]) == nullptr) {
                use_set = false;
                break;
            }
        }
    } else {
        use_set = false;
    }
    CHECK(use_set) << "Fail to construct id_set, " << berror();
    bg.clear();
    for (size_t i = 0; i < fg.size(); ++i) {
        const bool removed = 
            use_set ? (id_set.seek(fg[i].server_sock) != nullptr)
                    : (std::find(servers.begin(), servers.end(), 
                                fg[i].server_sock) != servers.end());
        if (!removed) {
            bg.push_back(fg[i]);
        }
    }
    return fg.size() - bg.size();
}

size_t ConsistentHashingLoadBalancer::Remove(
        std::vector<Node> &bg, const std::vector<Node> &fg,
        const ServerId& server, bool *executed) {
    if (*executed) {
        return bg.size() - fg.size();
    }
    *executed = true;
    bg.clear();
    for (size_t i = 0; i < fg.size(); ++i) {
        if (fg[i].server_sock != server) {
            bg.push_back(fg[i]);
        }
    }
    return fg.size() - bg.size();
}

bool ConsistentHashingLoadBalancer::AddServer(const ServerId& server) {
    std::vector<Node> add_nodes;
    add_nodes.reserve(_num_replicas);
    if (!GetReplicaPolicy(_type)->Build(server, _num_replicas, &add_nodes)) {
        return false;
    }
    std::sort(add_nodes.begin(), add_nodes.end());
    bool executed = false;
    const size_t ret = _db_hash_ring.ModifyWithForeground(
                        AddBatch, add_nodes, &executed);
    CHECK(ret == 0 || ret == _num_replicas) << ret;
    return ret != 0;
}

size_t ConsistentHashingLoadBalancer::AddServersInBatch(
    const std::vector<ServerId> &servers) {
    std::vector<Node> add_nodes;
    add_nodes.reserve(servers.size() * _num_replicas);
    std::vector<Node> replicas;
    replicas.reserve(_num_replicas);
    for (size_t i = 0; i < servers.size(); ++i) {
        replicas.clear();
        if (GetReplicaPolicy(_type)->Build(servers[i], _num_replicas, &replicas)) {
            add_nodes.insert(add_nodes.end(), replicas.begin(), replicas.end());
        }
    }
    std::sort(add_nodes.begin(), add_nodes.end());
    bool executed = false;
    const size_t ret = _db_hash_ring.ModifyWithForeground(AddBatch, add_nodes, &executed);
    CHECK(ret % _num_replicas == 0);
    const size_t n = ret / _num_replicas;
    LOG_IF(ERROR, n != servers.size())
        << "Fail to AddServersInBatch, expected " << servers.size()
        << " actually " << n;
    return n;
}

bool ConsistentHashingLoadBalancer::RemoveServer(const ServerId& server) {
    bool executed = false;
    const size_t ret = _db_hash_ring.ModifyWithForeground(Remove, server, &executed);
    CHECK(ret == 0 || ret == _num_replicas);
    return ret != 0;
}

size_t ConsistentHashingLoadBalancer::RemoveServersInBatch(
    const std::vector<ServerId> &servers) {
    bool executed = false;
    const size_t ret = _db_hash_ring.ModifyWithForeground(RemoveBatch, servers, &executed);
    CHECK(ret % _num_replicas == 0);
    const size_t n = ret / _num_replicas;
    return n;
}

LoadBalancer *ConsistentHashingLoadBalancer::New(const butil::StringPiece& params) const {
    ConsistentHashingLoadBalancer* lb = new ConsistentHashingLoadBalancer(_type);
    if (!lb->SetParameters(params)) {
        delete lb;
        lb = nullptr;
    }
    return lb;
}

void ConsistentHashingLoadBalancer::Destroy() {
    delete this;
}

int ConsistentHashingLoadBalancer::SelectServer(
    const SelectIn &in, SelectOut *out) {
    if (!in.has_request_code) {
        LOG(ERROR) << "Controller.set_request_code() is required";
        return EINVAL;
    }
    if (in.request_code > UINT_MAX) {
        LOG(ERROR) << "request_code must be 32-bit currently";
        return EINVAL;
    }
    butil::DoublyBufferedData<std::vector<Node> >::ScopedPtr s;
    if (_db_hash_ring.Read(&s) != 0) {
        return ENOMEM;
    }
    if (s->empty()) {
        return ENODATA;
    }
    auto choice = std::lower_bound(s->begin(), s->end(), (uint32_t)in.request_code);
    if (choice == s->end()) {
        choice = s->begin();
    }
    SocketUniquePtr ptr;
    SocketUniquePtr panic_ptr;
    SocketUniquePtr excluded_panic_ptr;
    SocketUniquePtr excluded_ptr;
    for (size_t i = 0; i < s->size(); ++i, ++choice) {
        if (choice == s->end()) {
            choice = s->begin();
        }
        SocketId id = choice->server_sock.id;
        int rc = Socket::AddressFailedAsWell(id, &ptr);
        if (rc == -1 || ptr->IsLogOff()) {
            continue;
        }

        if (!ptr->Failed() && ptr->IsAvailable()) {
            if (!ExcludedServers::IsExcluded(in.excluded, id)) {
                // An available server is found.
                *out->ptr = std::move(ptr);
                return 0;
            }
            if (excluded_ptr == nullptr) {
                ptr->ReAddress(&excluded_ptr);
            }
        } else if (excluded_ptr == nullptr && panic_ptr == nullptr) {
            if (!ExcludedServers::IsExcluded(in.excluded, id)) {
                ptr->ReAddress(&panic_ptr);
            } else if (excluded_panic_ptr == nullptr) {
                ptr->ReAddress(&excluded_panic_ptr);
            }
        }
    }

    // Retry a healthy excluded peer before disregarding health in panic.
    if (excluded_ptr != nullptr) {
        *out->ptr = std::move(excluded_ptr);
        return 0;
    }
    // In panic, try a peer not excluded by earlier attempts first.
    if (panic_ptr != nullptr) {
        *out->ptr = std::move(panic_ptr);
        return 0;
    }
    if (excluded_panic_ptr != nullptr) {
        *out->ptr = std::move(excluded_panic_ptr);
        return 0;
    }
    // All servers are log off.
    return EHOSTDOWN;
}

void ConsistentHashingLoadBalancer::Describe(
    std::ostream &os, const DescribeOptions& options) {
    if (!options.verbose) {
        os << "c_hash";
        return;
    }
    os << "ConsistentHashingLoadBalancer {\n"
       << "  hash function: " << GetReplicaPolicy(_type)->name() << '\n'
       << "  replica per host: " << _num_replicas << '\n';
    std::map<butil::EndPoint, double> load_map;
    GetLoads(&load_map);
    os << "  number of hosts: " << load_map.size() << '\n';
    os << "  load of hosts: {\n";
    double expected_load_per_server = 1.0 / load_map.size();
    double load_sum = 0;
    double load_sqr_sum = 0;
    for (std::map<butil::EndPoint, double>::iterator 
            it = load_map.begin(); it!= load_map.end(); ++it) {
        os << "    " << it->first << ": " << it->second << '\n';
        double normalized_load = it->second / expected_load_per_server;
        load_sum += normalized_load;
        load_sqr_sum += normalized_load * normalized_load;
    }
    os << "  }\n";
    os << "deviation: "  
       << sqrt(load_sqr_sum * load_map.size() - load_sum * load_sum) 
          / load_map.size();
    os << "}\n";
}

void ConsistentHashingLoadBalancer::GetLoads(
    std::map<butil::EndPoint, double> *load_map) {
    load_map->clear();
    std::map<butil::EndPoint, uint32_t> count_map;
    do {
        butil::DoublyBufferedData<std::vector<Node> >::ScopedPtr s;
        if (_db_hash_ring.Read(&s) != 0) {
            break;
        }
        if (s->empty()) {
            break;
        }
        count_map[s->begin()->server_addr] += 
                s->begin()->hash + (UINT_MAX - (s->end() - 1)->hash);
        for (size_t i = 1; i < s->size(); ++i) {
            count_map[(*s.get())[i].server_addr] +=
                    (*s.get())[i].hash - (*s.get())[i - 1].hash;
        }
    } while (0);
    for (std::map<butil::EndPoint, uint32_t>::iterator 
            it = count_map.begin(); it!= count_map.end(); ++it) {
        (*load_map)[it->first] = (double)it->second / UINT_MAX;
    }
}

bool ConsistentHashingLoadBalancer::SetParameters(const butil::StringPiece& params) {
    for (butil::KeyValuePairsSplitter sp(params.begin(), params.end(), ' ', '=');
            sp; ++sp) {
        if (sp.value().empty()) {
            LOG(ERROR) << "Empty value for " << sp.key() << " in lb parameter";
            return false;
        }
        if (!SetParameter(sp.key(), sp.value())) {
            return false;
        }
    }
    return true;
}

bool ConsistentHashingLoadBalancer::SetParameter(
    const butil::StringPiece& key, const butil::StringPiece& value) {
    if (key == "replicas") {
        return butil::StringToSizeT(value, &_num_replicas);
    }
    LOG(ERROR) << "Failed to set this unknown parameters " << key << '=' << value;
    return true;
}

ConsistentHashingBoundedLoadBalancer::ConsistentHashingBoundedLoadBalancer(
    ConsistentHashingLoadBalancerType type)
    : ConsistentHashingLoadBalancer(type)
    , _load_factor(FLAGS_chash_bounded_load_factor)
    , _total_inflight(0) {}

size_t ConsistentHashingBoundedLoadBalancer::ResetLoads(
    LoadMap& bg, const LoadMap& fg, const std::vector<SocketId>& ids) {
    bg.clear();
    for (size_t i = 0; i < ids.size(); ++i) {
        const std::shared_ptr<ServerLoad>* fg_load = fg.seek(ids[i]);
        bg[ids[i]] = (fg_load != nullptr)
            ? *fg_load : std::make_shared<ServerLoad>();
    }
    // Non-zero so that both buffers are always rebuilt.
    return 1;
}

void ConsistentHashingBoundedLoadBalancer::SyncLoadMap() {
    std::vector<SocketId> ids;
    {
        butil::DoublyBufferedData<std::vector<Node> >::ScopedPtr s;
        if (_db_hash_ring.Read(&s) != 0) {
            return;
        }
        butil::FlatSet<SocketId> id_set;
        ids.reserve(s->size() / std::max(_num_replicas, (size_t)1));
        for (size_t i = 0; i < s->size(); ++i) {
            const SocketId id = (*s)[i].server_sock.id;
            if (id_set.seek(id) == nullptr && id_set.insert(id) != nullptr) {
                ids.push_back(id);
            }
        }
    }
    _db_load_map.ModifyWithForeground(ResetLoads, ids);
}

bool ConsistentHashingBoundedLoadBalancer::AddServer(const ServerId& server) {
    if (!ConsistentHashingLoadBalancer::AddServer(server)) {
        return false;
    }
    SyncLoadMap();
    return true;
}

bool ConsistentHashingBoundedLoadBalancer::RemoveServer(const ServerId& server) {
    if (!ConsistentHashingLoadBalancer::RemoveServer(server)) {
        return false;
    }
    SyncLoadMap();
    return true;
}

size_t ConsistentHashingBoundedLoadBalancer::AddServersInBatch(
    const std::vector<ServerId>& servers) {
    const size_t n = ConsistentHashingLoadBalancer::AddServersInBatch(servers);
    if (n != 0) {
        SyncLoadMap();
    }
    return n;
}

size_t ConsistentHashingBoundedLoadBalancer::RemoveServersInBatch(
    const std::vector<ServerId>& servers) {
    const size_t n = ConsistentHashingLoadBalancer::RemoveServersInBatch(servers);
    if (n != 0) {
        SyncLoadMap();
    }
    return n;
}

LoadBalancer* ConsistentHashingBoundedLoadBalancer::New(
    const butil::StringPiece& params) const {
    ConsistentHashingBoundedLoadBalancer* lb =
        new (std::nothrow) ConsistentHashingBoundedLoadBalancer(_type);
    if (lb && !lb->SetParameters(params)) {
        delete lb;
        lb = nullptr;
    }
    return lb;
}

bool ConsistentHashingBoundedLoadBalancer::SetParameter(
    const butil::StringPiece& key, const butil::StringPiece& value) {
    if (key == "load_factor") {
        double factor = 0.0;
        if (!butil::StringToDouble(value.as_string(), &factor) ||
            factor <= 1.0) {
            LOG(ERROR) << "Invalid load_factor=`" << value
                       << "', must be a number > 1";
            return false;
        }
        _load_factor = factor;
        return true;
    }
    return ConsistentHashingLoadBalancer::SetParameter(key, value);
}

int ConsistentHashingBoundedLoadBalancer::SelectServer(
    const SelectIn& in, SelectOut* out) {
    if (!in.has_request_code) {
        LOG(ERROR) << "Controller.set_request_code() is required";
        return EINVAL;
    }
    if (in.request_code > UINT_MAX) {
        LOG(ERROR) << "request_code must be 32-bit currently";
        return EINVAL;
    }
    butil::DoublyBufferedData<std::vector<Node> >::ScopedPtr s;
    if (_db_hash_ring.Read(&s) != 0) {
        return ENOMEM;
    }
    if (s->empty()) {
        return ENODATA;
    }
    butil::DoublyBufferedData<LoadMap>::ScopedPtr lm;
    if (_db_load_map.Read(&lm) != 0) {
        return ENOMEM;
    }
    int64_t capacity = std::numeric_limits<int64_t>::max();
    if (!lm->empty()) {
        const int64_t total = _total_inflight.load(butil::memory_order_relaxed);
        capacity = (int64_t)std::ceil(
            _load_factor * (double)(total + 1) / (double)lm->size());
    }
    std::vector<Node>::const_iterator choice =
        std::lower_bound(s->begin(), s->end(), (uint32_t)in.request_code);
    if (choice == s->end()) {
        choice = s->begin();
    }
    // Walk clockwise from the hashed-to node and take the first healthy,
    // non-excluded server under capacity. Keep a healthy fallback in case
    // only unavailable peers have spare capacity or counters are inconsistent.
    // Larger priorities win: a non-excluded peer is preferred even when full;
    // among excluded peers, prefer spare capacity. Ties keep the ring order.
    enum FallbackPriority {
        NO_FALLBACK,
        EXCLUDED_AT_CAPACITY,
        EXCLUDED_UNDER_CAPACITY,
        NON_EXCLUDED_AT_CAPACITY
    };
    SocketUniquePtr selected_ptr;
    SocketUniquePtr fallback_ptr;
    SocketUniquePtr panic_ptr;
    SocketUniquePtr excluded_panic_ptr;
    FallbackPriority fallback_priority = NO_FALLBACK;
    for (size_t i = 0; i < s->size(); ++i, ++choice) {
        if (choice == s->end()) {
            choice = s->begin();
        }
        SocketId id = choice->server_sock.id;
        SocketUniquePtr ptr;
        if (Socket::AddressFailedAsWell(id, &ptr) < 0 || ptr->IsLogOff()) {
            continue;
        }
        if (!ptr->Failed() && ptr->IsAvailable()) {
            const std::shared_ptr<ServerLoad>* pload = lm->seek(id);
            int32_t inflight = (pload != nullptr)
                ? (*pload)->inflight.load(butil::memory_order_relaxed) : 0;
            FallbackPriority priority;
            if (!ExcludedServers::IsExcluded(in.excluded, id)) {
                if (inflight < capacity) {
                    selected_ptr.swap(ptr);
                    break;
                }
                priority = NON_EXCLUDED_AT_CAPACITY;
            } else {
                priority = inflight < capacity
                    ? EXCLUDED_UNDER_CAPACITY : EXCLUDED_AT_CAPACITY;
            }
            if (priority > fallback_priority) {
                fallback_ptr.swap(ptr);
                fallback_priority = priority;
            }
        } else if (fallback_ptr == nullptr && panic_ptr == nullptr) {
            if (!ExcludedServers::IsExcluded(in.excluded, id)) {
                ptr->ReAddress(&panic_ptr);
            } else if (excluded_panic_ptr == nullptr) {
                ptr->ReAddress(&excluded_panic_ptr);
            }
        }
    }
    if (selected_ptr == nullptr) {
        if (fallback_ptr != nullptr) {
            selected_ptr.swap(fallback_ptr);
        } else if (panic_ptr != nullptr) {
            // Every usable peer is unhealthy. Prefer a peer not excluded
            // by earlier attempts, preserving the ring order within each tier.
            selected_ptr.swap(panic_ptr);
        } else if (excluded_panic_ptr != nullptr) {
            selected_ptr.swap(excluded_panic_ptr);
        } else {
            return EHOSTDOWN;
        }
    }
    const std::shared_ptr<ServerLoad>* selected_load = lm->seek(selected_ptr->id());
    if (in.changable_weights && selected_load != nullptr) {
        (*selected_load)->inflight.fetch_add(1, butil::memory_order_relaxed);
        _total_inflight.fetch_add(1, butil::memory_order_relaxed);
        out->need_feedback = true;
    }
    out->ptr->swap(selected_ptr);
    return 0;
}

void ConsistentHashingBoundedLoadBalancer::Feedback(const CallInfo& info) {
    _total_inflight.fetch_sub(1, butil::memory_order_relaxed);
    butil::DoublyBufferedData<LoadMap>::ScopedPtr lm;
    if (_db_load_map.Read(&lm) != 0) {
        return;
    }
    const std::shared_ptr<ServerLoad>* pload = lm->seek(info.server_id);
    if (pload != nullptr) {
        // If the server was removed after selection, its counter is already
        // gone and only the total needs restoring.
        (*pload)->inflight.fetch_sub(1, butil::memory_order_relaxed);
    }
}

void ConsistentHashingBoundedLoadBalancer::Describe(
    std::ostream& os, const DescribeOptions& options) {
    if (!options.verbose) {
        os << "c_hash_bl";
        return;
    }
    os << "BoundedLoad{load_factor=" << _load_factor << " total_inflight="
       << _total_inflight.load(butil::memory_order_relaxed) << "}\n";
    ConsistentHashingLoadBalancer::Describe(os, options);
}

}  // namespace policy
} // namespace brpc
