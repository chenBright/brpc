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


#include "butil/macros.h"
#include "butil/fast_rand.h"
#include "bthread/prime_offset.h"
#include "brpc/socket.h"
#include "brpc/policy/randomized_load_balancer.h"
#include "butil/strings/string_number_conversions.h"

namespace brpc {
namespace policy {

bool RandomizedLoadBalancer::Add(Servers& bg, const ServerId& id) {
    if (bg.server_list.capacity() < 128) {
        bg.server_list.reserve(128);
    }
    std::map<ServerId, size_t>::iterator it = bg.server_map.find(id);
    if (it != bg.server_map.end()) {
        return false;
    }
    bg.server_map[id] = bg.server_list.size();
    bg.server_list.push_back(id);
    return true;
}

bool RandomizedLoadBalancer::Remove(Servers& bg, const ServerId& id) {
    std::map<ServerId, size_t>::iterator it = bg.server_map.find(id);
    if (it != bg.server_map.end()) {
        size_t index = it->second;
        bg.server_list[index] = bg.server_list.back();
        bg.server_map[bg.server_list[index]] = index;
        bg.server_list.pop_back();
        bg.server_map.erase(it);
        return true;
    }
    return false;
}

size_t RandomizedLoadBalancer::BatchAdd(
    Servers& bg, const std::vector<ServerId>& servers) {
    size_t count = 0;
    for (size_t i = 0; i < servers.size(); ++i) {
        count += !!Add(bg, servers[i]);
    }
    return count;
}

size_t RandomizedLoadBalancer::BatchRemove(
    Servers& bg, const std::vector<ServerId>& servers) {
    size_t count = 0;
    for (size_t i = 0; i < servers.size(); ++i) {
        count += !!Remove(bg, servers[i]);
    }
    return count;
}

bool RandomizedLoadBalancer::AddServer(const ServerId& id) {
    return _db_servers.Modify(Add, id);
}

bool RandomizedLoadBalancer::RemoveServer(const ServerId& id) {
    return _db_servers.Modify(Remove, id);
}

size_t RandomizedLoadBalancer::AddServersInBatch(
    const std::vector<ServerId>& servers) {
    const size_t n = _db_servers.Modify(BatchAdd, servers);
    LOG_IF(ERROR, n != servers.size())
        << "Fail to AddServersInBatch, expected " << servers.size()
        << " actually " << n;
    return n;
}

size_t RandomizedLoadBalancer::RemoveServersInBatch(
    const std::vector<ServerId>& servers) {
    const size_t n = _db_servers.Modify(BatchRemove, servers);
    return n;
}

int RandomizedLoadBalancer::SelectServerWithClusterRecoverPolicy(const SelectIn& in, SelectOut* out) {
    butil::DoublyBufferedData<Servers>::ScopedPtr s;
    if (_db_servers.Read(&s) != 0) {
        return ENOMEM;
    }
    size_t n = s->server_list.size();
    if (n == 0) {
        return ENODATA;
    }
    if (_cluster_recover_policy && _cluster_recover_policy->StopRecoverIfNecessary()) {
        if (_cluster_recover_policy->DoReject(s->server_list)) {
            return EREJECT;
        }
    }
    uint32_t stride = 0;
    size_t offset = butil::fast_rand_less_than(n);
    for (size_t i = 0; i < n; ++i) {
        const SocketId id = s->server_list[offset].id;
        if (((i + 1) == n  // always take last chance
             || !ExcludedServers::IsExcluded(in.excluded, id))
            && IsServerAvailable(id, out->ptr)) {
            // We found an available server
            return 0;
        }
        if (stride == 0) {
            stride = bthread::prime_offset();
        }
        // If `Address' failed, use `offset+stride' to retry so that
        // this failed server won't be visited again inside for
        offset = (offset + stride) % n;
    }
    if (_cluster_recover_policy) {
        _cluster_recover_policy->StartRecover();
    }
    // After we traversed the whole server list, there is still no
    // available server
    return EHOSTDOWN;
}

int RandomizedLoadBalancer::SelectServerWithPanicPolicy(const SelectIn& in,
                                                        SelectOut* out) {
    butil::DoublyBufferedData<Servers>::ScopedPtr s;
    if (_db_servers.Read(&s) != 0) {
        return ENOMEM;
    }
    size_t n = s->server_list.size();
    if (n == 0) {
        return ENODATA;
    }

    SocketUniquePtr ptr;
    SocketUniquePtr panic_ptr;
    SocketUniquePtr excluded_panic_ptr;
    SocketUniquePtr excluded_ptr;
    size_t stride = 1;
    size_t offset = butil::fast_rand_less_than(n);
    for (size_t i = 0; i < n; ++i) {
        if (i != 0) {
            // The usual first-choice success does not need a traversal stride.
            if (i == 1) {
                stride = bthread::prime_offset();
                if (n % stride == 0) {
                    stride = 1;
                }
            }
            offset = (offset + stride) % n;
        }
        SocketId id = s->server_list[offset].id;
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

int RandomizedLoadBalancer::SelectServer(const SelectIn& in, SelectOut* out) {
    if (_cluster_recover_policy == nullptr) {
        return SelectServerWithPanicPolicy(in, out);
    } else {
        return SelectServerWithClusterRecoverPolicy(in, out);
    }
}

RandomizedLoadBalancer* RandomizedLoadBalancer::New(
    const butil::StringPiece& params) const {
    RandomizedLoadBalancer* lb = new RandomizedLoadBalancer;
    if (!lb->SetParameters(params)) {
        delete lb;
        lb = nullptr;
    }
    return lb;
}

void RandomizedLoadBalancer::Destroy() {
    delete this;
}

void RandomizedLoadBalancer::Describe(
    std::ostream &os, const DescribeOptions& options) {
    if (!options.verbose) {
        os << "random";
        return;
    }
    os << "Randomized{";
    butil::DoublyBufferedData<Servers>::ScopedPtr s;
    if (_db_servers.Read(&s) != 0) {
        os << "fail to read _db_servers";
    } else {
        os << "n=" << s->server_list.size() << ':';
        for (size_t i = 0; i < s->server_list.size(); ++i) {
            os << ' ' << s->server_list[i];
        }
    }
    os << '}';
}

bool RandomizedLoadBalancer::SetParameters(const butil::StringPiece& params) {
    return GetRecoverPolicyByParams(params, &_cluster_recover_policy);
}

}  // namespace policy
} // namespace brpc
