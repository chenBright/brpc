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

#ifndef BRPC_RDMA_HELPER_H
#define BRPC_RDMA_HELPER_H

#if BRPC_WITH_RDMA

#include <infiniband/verbs.h>
#include <string>
#include <functional>
#include <memory>
#include "bthread/types.h"
#include "butil/iobuf.h"

namespace brpc {
namespace rdma {

// Initialize RDMA at startup before concurrent IOBuf use. Installs the
// process-wide block allocators and exits on failure.
void GlobalRdmaInitializeOrDie();

// Initialize RDMA polling mode with tag
bool InitPollingModeWithTag(bthread_tag_t tag,
                            std::function<void(void)> callback = nullptr,
                            std::function<void(void)> init_fn = nullptr,
                            std::function<void(void)> release_fn = nullptr);

void ReleasePollingModeWithTag(bthread_tag_t tag);

// Register the given base address. Return its lkey, or 0 on failure.
// A second registration at the same address requires deregistration first.
// Supply the lkey to append_user_data_with_meta when wrapping a subrange.
// For blocks wrapping the registration base, SEND can look up the current MR.
uint32_t RegisterMemoryForRdma(void* buf, size_t len);

// Register the entire range for local writes and remote READ. Return both keys
// and set *error to 0 on success. Either key may be zero. On failure set *error
// to an errno value and return {}. Supply a nonnull error pointer and keep the
// range registered while in use.
butil::IOBuf::MemoryRegistration::Rdma RegisterMemoryForRdma(void* buf, size_t len, int* error);

// Return zero on successful deregistration, or an errno value. A verbs failure
// retains the MR at its original base so the owner can retry before freeing it.
int TryDeregisterMemoryForRdma(void* buf);

// Transfer the last owner's registered base and its deleter to RDMA. Call
// once, after all users of the MR are done. On success free_memory runs
// inline. On failure a background bthread retries, then calls it exactly once.
void ReleaseRegisteredMemory(void* base, std::function<void(void*)> free_memory);

namespace detail {
// Keep the original allocation until deregistration of base succeeds. Pools
// can register an aligned address inside the allocation and supply their own
// deregistration hook. in_background also moves the first attempt off the caller.
void ReleaseRegisteredRegion(void* base, std::function<int(void*)> deregister,
                             std::unique_ptr<void, std::function<void(void*)>> allocation,
                             bool in_background);
}  // namespace detail

// The Appender's last SEND reference may be released on the CQ thread.
void ReclaimRegisteredAppenderBlock(void* base);

// Legacy best-effort deregistration. Owners that free or recycle storage
// should use ReleaseRegisteredMemory or check TryDeregisterMemoryForRdma.
void DeregisterMemoryForRdma(void* buf);

// Get global RDMA context
ibv_context* GetRdmaContext();

// Get global RDMA protection domain
ibv_pd* GetRdmaPd();

// Return lkey of the given address
uint32_t GetLKey(void* buf);

// Return GID Index
uint8_t GetRdmaGidIndex();

// Return Global GID
ibv_gid GetRdmaGid();

// Return Global LID
uint16_t GetRdmaLid();

// Return active MTU of the RDMA port (IBV_MTU_256 .. IBV_MTU_4096).
uint32_t GetRdmaActiveMtu();

// Return suggested comp vector for CQ
int GetRdmaCompVector();

// Return current port number used
uint8_t GetRdmaPortNum();

// Get max_sge supported by the device
int GetRdmaMaxSge();
struct RdmaReadCapabilities {
    uint32_t max_message_size;
    uint32_t max_sge;
    uint32_t initiator_depth;
    uint32_t responder_depth;
    uint32_t max_qp_wr;
    uint32_t max_cqe;
};
const RdmaReadCapabilities& GetRdmaReadCapabilities();

// Get the vendor ID of the device
uint32_t GetRdmaVendorId();

// Get suggested comp_vector for a new CQ
int GetCompVector();

// If the RDMA environment is available
bool IsRdmaAvailable();

// Whether the startup configuration and the selected device support SRQ.
bool IsSrqAvailable();

// Disable RDMA in the remaining lifetime of the process
void GlobalDisableRdma();

// If the given protocol supported by RDMA
bool SupportedByRdma(std::string protocol);

}  // namespace rdma
}  // namespace brpc
#else
namespace brpc {
namespace rdma {

// Initialize RDMA environment
// Exit if failed
void GlobalRdmaInitializeOrDie();

}  // namespace rdma
}  // namespace brpc
#endif  // if BRPC_WITH_RDMA

#endif  // BRPC_RDMA_HELPER_H
