# Build

RDMA currently builds and runs only on Linux and requires a compatible NIC and driver.

Using config_brpc:

```bash
sh config_brpc.sh --with-rdma --headers="/usr/include" --libs="/usr/lib64 /usr/bin"
make

cd example/rdma_performance  # Example
make
```

Using CMake:

```bash
mkdir bld && cd bld && cmake -DWITH_RDMA=ON ..
make

cd example/rdma_performance  # Example
mkdir bld && cd bld && cmake ..
make
```

Using Bazel:

```bash
# Server
bazel build --define=BRPC_WITH_RDMA=true example:rdma_performance_server
# Client
bazel build --define=BRPC_WITH_RDMA=true example:rdma_performance_client
```

# Basic Implementation

RDMA transfers data through the verbs API while reusing bRPC's Socket interface. By default, each connection has its own receive queue, referred to here as a dedicated RQ. `RdmaTransport` handles Socket integration and TCP fallback, `RdmaEndpoint` handles the handshake and message parsing, and `RqConnection` manages each connection's QP and dedicated RQ/CQ. EventDispatcher dispatches completion notifications. `RqConnection::PollCq` processes CQ entries and passes received data to InputMessenger through `RdmaEndpoint::Deliver`. See the [dedicated RQ implementation](../../src/brpc/rdma/rq_connection.cpp).

The dedicated RQ implementation precreates a batch of QPs and CQs for new connections. These resources are destroyed when a connection closes, rather than resetting the QP and returning it to the pool. This prevents asynchronous events from an old connection from affecting a new one. Once the precreated resources are used up, new connections create their own QPs and CQs.

bRPC uses RDMA RC mode, with one QP per `RdmaEndpoint`. Connection setup first exchanges parameters such as GID and QPN over TCP, then establishes the RDMA connection. This handshake reuses bRPC's AppConnect mechanism. After RDMA is established, the TCP connection remains in the EST state but no longer carries application data. Closing the TCP connection also fails the corresponding RDMA connection.

Each new logical connection starts with handshake v3. If the server closes or resets the first connection before returning v3 magic, or replies with v2 magic, the client reconnects with v2 and a dedicated RQ. Each logical connection uses at most two hello exchanges, both under the original connection deadline. A truncated v3 frame, a parse error, or a handshake timeout fails the connection.

`RqConnection` uses IOBuf to support zero-copy sends and receives. On send, `_sbuf` retains references to data blocks until completion is confirmed. On receive, `_rbuf` holds preallocated IOBuf blocks, which are submitted to the NIC through receive requests. Receive blocks have a fixed size, using 8 KiB blocks by default. A single send work request (WR) cannot exceed the usable capacity of the peer's receive block. Larger RPCs are split into fragments that fit this limit.

`RqConnection` uses a sliding window to limit sends so that the sender does not exceed the peer's receive capacity. The receiver returns send credits through ACKs. ACKs use immediate data and can accompany data sent in the reverse direction, reducing the need for separate control messages.

To reduce notifications, `RqConnection` selects which send requests carry the solicited flag based on data volume, remaining window capacity, and ACK count. This controls receive completion notifications at the peer. The sender also uses batched completion reporting to reduce the number of CQEs.

RDMA buffers need to be registered with the NIC before use. Registration is expensive, so bRPC manages ordinary IOBuf blocks through a registered memory pool. See the [memory pool implementation](../../src/brpc/rdma/block_pool.cpp). Sizing the initial pool for peak IOBuf usage can reduce runtime allocation and registration costs.

Private RQs negotiate READ for baidu_std and fb_rpc during the v3 handshake by default (`--rdma_enable_read=true`). The transport determines how many READs each QP can issue concurrently from the local device limits, available send and completion queue capacity, and the peer’s advertised responder depth. For peers outside the same trust domain, set `--rdma_enable_read=false` before RDMA initialization. This selects SEND for all RDMA connections in the process and disables remote read access to its ordinary RDMA block pool.

A baidu_std Channel and an fb_rpc Channel can share an RDMA connection to the same endpoint when their connection settings match. Their responses may arrive in either order. The client selects the response handler from the `PRPC` or `FRPC` message header.

Once a connection negotiates READ, the sender automatically selects READ or SEND for each request and response attachment. Two thresholds control this choice. Both flags take values in bytes.

- `--rdma_read_min_size` sets the minimum total attachment size and defaults to 512 KiB. The handshake selects the larger of the two peers' values.
- `--rdma_read_min_avg_segment` sets the sender's minimum average source segment length and defaults to 64 KiB. The sender coalesces adjacent ranges with the same rkey, then divides the attachment size by the resulting segment count.

A READ also requires remote read access to the entire attachment. Its length must fit the sender's `max_body_size` and the receiver's advertised size limit, and its segment count must fit the negotiated descriptor limit. The local limit is 1024 segments. A peer that advertises a smaller limit sets the cap for that connection. If all conditions hold, the sender publishes READ descriptors. Otherwise it sends the attachment with the message body via SEND. [Selection logic](../../src/brpc/rdma/rdma_read_frame.cpp)

The receiver allocates target memory in 64 KiB pages and prefers one contiguous range for the entire attachment. For example, it can read a single 512 KiB source segment into one contiguous eight-page target. If the target pool is fragmented, a single READ work request can scatter bytes from one source segment into several local segments. The receiver splits the work when it reaches the per-request SGE or byte limit.

A server can echo a received READ attachment with `cntl->response_attachment().swap(cntl->request_attachment())`. The client can READ the response from the original pooled blocks when the attachment meets the client's advertised limit and the source layout qualifies. When both endpoints run in one process, its shared receive pool must hold both targets at once for this round trip.

`brpc::rdma::MakeReadSourceAppender()` returns a move-only `butil::IOBufAppender` by value. Use it to write an attachment into the default READ source pool. Each block is contiguous and holds 1 MiB by default. When a block fills, writing continues in the next block. If you know the total size, pass it as the block size to `MakeReadSourceAppender` to fit the attachment in one block when the pool can supply it.

```cpp
#include "brpc/rdma/memory_allocator.h"

auto out = brpc::rdma::MakeReadSourceAppender();
if (out.append(payload.data(), payload.size()) != 0) {
    cntl.SetFailed("Cannot build request attachment");
    return;
}
out.move_to(cntl.request_attachment());
```

The default READ source pool holds the attachment data that the peer reads with RDMA READ. The receiver uses a separate READ target pool. By default the source pool chooses the smallest buddy order that can hold a maximum-size attachment under `max_body_size`, giving 64 MiB arenas with default settings. Set `--rdma_read_source_pool_arena_mb` to a positive power of two to override the physical arena size. The initial and maximum counts, `--rdma_read_source_pool_initial_arenas` and `--rdma_read_source_pool_max_arenas`, default to 4 and 16. With these defaults, the pool registers 256 MiB on first use and can grow to 1 GiB. Set the maximum count to 0 to disable the default READ source pool.

The first allocation from the default READ source pool registers its initial arenas synchronously. To move this work to startup, call `brpc::rdma::WarmUpDefaultReadSourcePool()` after RDMA initialization and before accepting traffic. It returns 0 if the pool is ready or disabled, or an error code on failure.

Each source block must fit in one arena. An attachment can span several blocks. If all arenas lack a large enough contiguous block and there is room to grow, the pool registers another arena in the background. On an allocation miss, the appender keeps the source blocks it has written and uses ordinary IOBuf blocks for the rest of its writes.

`move_to(dst)` replaces the destination. To append to an existing attachment, use `dst.append(out.buf().movable())`. A producer can also fill its own memory and transfer ownership to an IOBuf with `append_user_data`. For a READ source, wrap remotely readable registered memory with `append_user_data_with_rdma_keys`.

For contiguous Host READ targets, call `NewContiguousReadTargetAllocator(options)` after RDMA initialization and pass the returned allocator to `SetReadTargetAllocator` before starting the RDMA server or private-RQ channel. The sender checks this pool's advertised single-block limit before publishing and uses SEND for larger attachments. The default receiver may return several blocks.

Call `SetReadTargetAllocator` before starting an RDMA server or private-RQ channel to install a Host READ target allocator. The CQ calls `Allocate(bytes, affinity)` once per READ that obtains a receive slot. Return `ReadTargetFuture::Ready(&target)` to transfer one or more registered writable segments, or `ReadTargetFuture::Rejected(error)` to reject the allocation with a positive errno. These immediate results need no shared state. If the native allocator delivers a target with a mismatched length or a segment missing a local key, the session closes the connection with `EINVAL`. To wait for memory, store a `ReadTargetPromise` in the queue and return its future. An allocator with multiple workers removes the request under its pool lock and transfers the promise to one worker. After unlocking, that worker calls `SetTarget(&target)` to deliver the memory and wake the original CQ, or `Reject(error)` to refuse the request. If the CQ has registered for notification, the completing thread marks READ progress pending. In polling mode, the existing poller picks it up. Event mode coalesces wakeups and schedules an idle CQ on its socket’s bthread tag. Each promise has a single producer and permits one completion. Destroying an unfinished promise rejects with `ECANCELED`.

Closing the connection or timing out abandons the future. An optional cancellation callback can remove a queued request and serve the next one. A late `SetTarget` still takes ownership. The thread abandoning a pending future runs its cancellation callback inline. The thread dropping the last reference to an unclaimed target runs its deleter. This can be the CQ thread, or the allocator thread delivering a target after cancellation. Before completing or destroying an unfinished promise or abandoning its future, release any locks its callbacks or target deleters may acquire. Once the application receives a target, each segment returns through its deleter when the last IOBuf reference is released. [RDMA memory allocator API](../../src/brpc/rdma/memory_allocator.h)

A `RegisteredBlockProvider` synchronously supplies one contiguous, registered block per allocation. Pass it as the second argument to `MakeReadSourceAppender(block_size, provider)` to supply outgoing blocks, or wrap it with `MakeSyncReadTargetAllocator` and pass the result to `SetReadTargetAllocator` to receive each READ into a single block. The CQ thread calls `Allocate` directly once per admitted frame. Waiting inside `Allocate` delays CQ progress. To queue requests for memory, implement `ReadTargetAllocator` and return a pending future.

The adapter returns `Ready` once it has wrapped the block. A positive errno, including `EAGAIN`, rejects that READ with the same code. A negative return, a null address, insufficient capacity or an overflowing address range rejects it with `EINVAL`. If wrapping fails, the adapter rejects it with the error from `ReadTarget::Append`.

A successful allocation supplies a contiguous block registered in the connection's protection domain. A local key of zero is valid. After `Allocate` returns zero, the adapter returns the original base and capacity through `Deallocate(data, size)`. It does so immediately if validation or wrapping fails, or when the last reference releases a successfully wrapped block. The built-in contiguous pool returns `EAGAIN` when it cannot supply a block. If the receive allocator rejects a Host READ before posting it, the receiver sends `READ_REJECTED` with the transfer ID and the allocator's positive errno. The publisher releases the source as it would for `READ_DONE` and records the reason in a rate-limited diagnostic.

When the server allocator rejects a request attachment, the RPC handler skips the service method and returns `ERDMAREADALLOC` in the RPC response. On receiving that code, the default client policy retries if attempts remain and prefers another instance. A client that cannot allocate a response attachment completes the matching call locally with `ERESPONSE`. [RDMA memory allocator API](../../src/brpc/rdma/memory_allocator.h)

Applications that manage their own memory can call `rdma::RegisterMemoryForRdma` and pass the returned lkey to `append_user_data_with_meta`. A metadata value from 1 through `UINT32_MAX` supplies the lkey directly. Block construction skips the RDMA pool lookup, and SEND uses that key and disables inline posting for any work request containing the block. For other metadata values, block construction checks the RDMA pool and stores both keys when the whole range belongs to one pool region. On a miss, SEND looks up the block's original data address in the manual registration table. Applications can therefore omit the metadata when wrapping the registration's base address, register after wrapping, or deregister and register again. Pass the lkey explicitly when wrapping a subrange. Wait for all SENDs that use the memory to complete before deregistering it.

For remote reads, initialize RDMA and call `auto keys = rdma::RegisterMemoryForRdma(base, len, error)`, where `error` is an `int`. On success, `error == 0` and the returned `keys.lkey` and `keys.rkey` describe one MR. Use `append_user_data_with_rdma_keys(ptr, size, deleter, keys)` to wrap a subrange for remote READ by default. If the registration supplies only an lkey, pass `{lkey, 0}` and `butil::IOBuf::RdmaAccess::LOCAL_ONLY` as the last two arguments. The block then records only the lkey. Either key can be zero. A custom allocator can register a region once and use the block deleter to return each allocation. After all allocations have been returned and outstanding transfers have completed, transfer the original base and its deleter to `rdma::ReleaseRegisteredMemory(base, free_region)`. The framework calls `free_region(base)` once deregistration succeeds. If deregistration fails, the framework retains the region and retries in the background. Reuse the storage only after the deleter runs. Remote read access covers the whole MR. For SEND-only regions, the two-argument overload supplies the local key. [API declaration](../../src/brpc/rdma/rdma_helper.h)

Ordinary heap blocks use a header pointer to link blocks in TLS or IOPortal. A pool block sets this pointer to its own extension at construction. The extension holds the chain link and the RDMA region's lkey and rkey or the URMA segment. The 64-bit block header occupies 32 bytes, leaving 8160 bytes of data in an 8 KiB pool block. The SRQ receive pool registers its regions for local writes only. Forwarding a block or subrange from this pool uses its cached lkey for SEND. These buffers cannot serve as READ sources.

A block that wraps external memory uses the same header slot for the legacy API's full 64-bit metadata. Slices can read the original value with `get_first_data_meta()`. For manually registered URMA memory, pass the segment handle returned by `RegisterMemoryForUrma` as the metadata. A nonzero value skips the URMA pool lookup and supplies the handle directly to URMA SEND. With zero metadata, block construction looks up the URMA pool and caches the segment on a match. The user block extension follows the header at `block + 1`. It holds the deleter and the registration information recorded at construction. `IOBuf::MemoryRegistration` stores the RDMA keys in `rdma.lkey` and `rdma.rkey` and the URMA segment handle in `urma_segment`. Slices share this extension. Rebuild bRPC together with applications and libraries that use IOBuf when upgrading. [Block definition](../../src/butil/iobuf_inl.h)

During initialization, bRPC queries NIC capabilities and selects the device, port, GID, and other parameters. If the defaults do not suit the network, use the configuration parameters below to override them. See the [RDMA initialization implementation](../../src/brpc/rdma/rdma_helper.cpp).

The dedicated RQ implementation uses event mode by default. Set `rdma_use_polling=true` to enable polling. `rdma_poller_num` controls the number of pollers, and `rdma_poller_yield` controls whether they voluntarily yield the CPU. Polling mode also supports a callback on each iteration for integration with systems such as io_uring or SPDK.

`event_dispatcher_edisp_unsched` affects EventDispatcher in both TCP and RDMA modes. It defaults to `false`, meaning EventDispatcher is schedulable. Setting it to `true` makes EventDispatcher unschedulable.

# Shared Receive Queue (SRQ)

SRQ (Shared Receive Queue) lets multiple connections share a receive queue and preallocated buffers, reducing receive resource usage. Each connection still has its own RC QP and send queue (SQ). Connections on the same worker share the SRQ, receive completion queue (RX CQ), send completion queue (TX CQ), and receive memory pool.

Each bthread tag has four workers by default, created on demand, and each connection is assigned to one worker. A worker manages one SRQ and processes its queues in a bthread when events arrive. It does not occupy a dedicated persistent thread.

`RdmaEndpoint` selects `RqConnection` (dedicated RQ/CQ) or `SrqConnection` (shared SRQ/CQ) through the [RdmaConnection interface](../../src/brpc/rdma/rdma_connection.h). Both pass data to InputMessenger through `RdmaEndpoint::Deliver`.

## Use Cases

SRQ suits RPC workloads with many connections and sparse requests. For example, a client may connect to many shards or downstream nodes while only a few connections are active at a time. With dedicated RQs, every connection reserves receive blocks and CQs, so memory use grows with the connection count. SRQ shares these resources at the worker level, allowing capacity to be sized for concurrent activity.

For sustained high concurrency on a single connection, or a few continuously busy connections, SRQ saves less memory, and contention for shared resources may affect throughput and tail latency. Compare memory use, CPU use, throughput, and P50/P99 latency under the expected connection count, active fraction, message sizes, and bursts.

## Advantages

- **Lower receive resource usage**: Connections share receive blocks and CQs, avoiding separate receive buffer allocations for every idle connection. QPs, SQs, send records, and Socket state are still allocated per connection.
- **No credit request before the first send**: The handshake establishes the initial send window, so the connection can send data immediately. Later, soft requests and hard requests ask the peer for more send credits through grants. A grant can accompany reverse-direction data or be sent as a separate control message when needed.
- **Zero-copy support**: Sends can reference registered IOBuf data directly. With `rdma_recv_zerocopy` enabled, a received fragment can be passed to the application without copying if it is at least `rdma_zerocopy_min_size` bytes and enough free blocks remain. Small fragments, or fragments received when free blocks are scarce, are copied into ordinary IOBufs so the original receive blocks can be reused immediately. This prevents incomplete messages or long-lived attachments from occupying all receive buffers.

## Limitations

- **Contention between connections**: Connections on a worker share receive capacity, TX CQ credits, and CQ processing capacity. Concurrent bursts may wait for send credits or trigger RNR retries when the peer has no receive request available. TX CQ credit allocation does not currently guarantee strict fairness between connections. A fatal error in a shared CQ or SRQ affects every connection on that worker.
- **Local requirements.** SRQ requires the v3 handshake, event mode, and sufficient NIC and driver resources. In polling mode the client requests a dedicated RQ in its first hello, even when it prefers SRQ.
- **Handshake fallback.** If the client cannot allocate an SRQ QP before its first hello, it tries a dedicated RQ on the original TCP connection. A v3 server sets `declined=true` only when refusing the handshake and zeroes the required fields for older clients. When the field is absent, the client recognizes a legacy refusal if the required fields are all zero or contain valid dedicated RQ parameters with `qp_num=0`. On a refusal, on a valid dedicated RQ reply, or when local SRQ activation fails, the client sends `ACK=0` to finish the exchange. It then allocates a dedicated QP and reconnects with v3. If allocation fails, the client uses TCP on the original connection. If the second exchange is declined, it uses TCP on the second connection. TCP-only servers send the same refusal, so clients that request SRQ may open one extra connection.

## Usage

With RDMA enabled, set `rdma_connect_srq=true` on the client to request SRQ first. Both peers use event mode (the default). The server accepts SRQ requests by default and creates or reuses a worker on demand. To decline new SRQ requests, set `rdma_accept_srq=false` on the server. See [SRQ Flags and Parameters](#srq-flags-and-parameters).

## Capacity Planning

`rdma_recv_block_type` controls receive block size, which defaults to 8 KiB. With the default settings, each worker's 2048 SRQ receive buffers occupy about 16 MiB, and its receive pool can grow to about 128 MiB. Four workers can therefore use about 512 MiB for receive pools. These figures count only receive block memory. Metadata, QPs, SQs, CQs, and the ordinary IOBuf pool add further overhead.

Initialization preallocates `rdma_srq_depth` receive blocks plus spare blocks. When free blocks run low, a background task grows the pool in segments. `rdma_srq_pool_blocks` is a capacity limit, not the initial allocation size, an RPC message size limit, or a process memory limit. Allocated segments are not currently released automatically when idle. IOBufs used to copy received data come from the ordinary memory pool, controlled by `rdma_memory_pool_*`.

When tuning these parameters:

- `rdma_srq_pool_blocks` must exceed `rdma_srq_depth`. Leave enough spare blocks to continue receiving without copying while the application or parser holds receive data. When spare blocks run low, receives use copying instead.
- `rdma_srq_window` controls send credits per connection. It does not reserve an equivalent number of physical receive blocks for that connection. Size the receive queue for bursts from concurrently active connections. Increasing only the send window may add pressure to the receive queue.
- `rdma_srq_tx_cq_size` must exceed `rdma_srq_control_reserve`. The number of send requests that can be posted is also limited by each connection's SQ and send window. Increasing just one limit may not improve throughput.
- Increasing `rdma_srq_workers` distributes connection processing across more workers but also increases memory use for SRQs, CQs, and receive pools. Each connection remains assigned to one worker.

`rdma_sq_size`, `rdma_rq_size`, and `rdma_cqe_poll_once` apply to dedicated RQs, not SRQ. SRQ reads at most 32 CQEs per TX or RX CQ poll. The global `rdma_max_sge` setting still limits the number of SGEs in SRQ sends. Receive depth, CQ capacity, SGE count, and inline size are also constrained by NIC and driver capabilities.

# Parameters

Configurable parameters:
* `rdma_trace_verbose`: Log RDMA connection setup details. Default: `false`.
* `rdma_client_handshake_version` is deprecated and retained for command-line compatibility. Clients always start with v3.
* `rdma_recv_zerocopy`: Enable zero-copy receives. Default: `true`.
* `rdma_zerocopy_min_size`: Minimum fragment size for zero-copy receives. Default: 512 B.
* `rdma_recv_block_type`: Receive buffer block type. Choices are `default` (8 KiB), `large` (64 KiB), and `huge` (2 MiB). Default: `default`.
* `rdma_prepared_qp_size`: Queue size of precreated QPs. Default: 128.
* `rdma_prepared_qp_cnt` sets the number of dedicated QPs precreated **per process**. The default is 1024. In event mode each entry uses one QP, two CQs, and one completion-channel fd. At the default count, the pool therefore uses 1024 QPs, 2048 CQs, and 1024 fds. In polling mode each entry uses one QP and one CQ shared by send and receive, with zero completion-channel fds. To keep allocating dedicated QPs on demand when upgrading a deployment that previously skipped precreation by enabling SRQ, set this flag to 0.
* `rdma_max_sge`: Maximum number of SGEs per send request. Default: 0, meaning the device's supported limit.
* `rdma_sq_size`: SQ size. Default: 128.
* `rdma_rq_size`: RQ size. Default: 128.
* `rdma_cqe_poll_once`: Maximum number of CQEs retrieved per CQ poll. Default: 32.
* `rdma_gid_index`: Local GID table index. Default: -1, meaning the highest available index.
* `rdma_port`: IB device port number. Default: 1.
* `rdma_device`: IB device name. Default: empty, meaning the first active device.
* `rdma_memory_pool_initial_size_mb`: Initial memory pool size in MB. Default: 1024.
* `rdma_memory_pool_increase_size_mb`: Memory pool growth increment in MB. Default: 1024.
* `rdma_memory_pool_max_regions`: Maximum number of memory pool regions. Default: 3.
* `rdma_memory_pool_buckets`: Number of memory pool buckets used to distribute lock contention. Default: 4.
* `rdma_memory_pool_tls_cache_num`: Number of blocks cached per thread. Default: 128.
* `rdma_use_polling`: Enable RDMA polling mode. Default: `false`.
* `rdma_poller_num`: Number of pollers. Default: 1.
* `rdma_poller_yield`: Whether pollers voluntarily yield the CPU. Default: `false`.
* `event_dispatcher_edisp_unsched`: Control whether EventDispatcher is unschedulable. Default: `false`. Set to `true` to make it unschedulable.
* `rdma_disable_bthread`: Disable bthread. Default: `false`.

## Authentication for one-sided READ

For READ frames, `InputMessageHandler::verify` must be null or point to the protocol's built-in verifier. If the handler has a custom verifier, the receiver closes the connection with `EPROTONOSUPPORT`. RDMA SEND and TCP support custom verifiers. A baidu_std server can supply its own `Authenticator` through `ServerOptions.auth`. The built-in verifier calls it to check the credentials.

## One-sided READ source limit

All connections share `--rdma_read_source_limit_mb`, which defaults to 4096 MiB and accepts values of at least 2048 MiB. Each attachment reserves its size before publication. On `READ_DONE` or `READ_REJECTED`, the CQ releases the publication's IOBuf references outside the session lock and returns the reservation once the release finishes. A final reference can invoke a user deleter. While it blocks, other QPs serviced by the same poller also wait. A local SEND that uses the same block holds its own IOBuf reference until send completion, so the block can remain in use after the reservation is returned. A failed MR deregistration is retried in the background. Memory pinned during these retries can exceed the source limit. Configuring the limit allocates no memory up front.

When capacity runs out, the writer drains any frames already prepared. The first failed reservation starts a fixed wait of `--rdma_read_timeout_ms` (30 seconds by default). At expiry the connection fails with `ETIMEDOUT` and reports that error to pending writes. Successful publication starts a separate deadline for the peer's completion or rejection notification.

## One-sided READ target memory

Each process has its own target allocator and page pool, shared by its READ connections. With READ enabled, both the ordinary RDMA block pool and the target pool register their MRs for local writes and remote reads. Publishing a block's rkey authorizes the peer to read the entire MR, including blocks used by other connections in the same region. READ therefore assumes that the peers belong to the same trust domain.

The default host backend allocates and frees whole regions with `posix_memalign` and `free`. Each segment of a complete READ target starts on a pool page boundary (64 KiB by default). All segments except the last contain a whole number of pool pages. When the local private RQ supports READ and pooling is enabled, the first RDMA server or private-RQ client allocates and registers `--rdma_read_pool_initial_mb` (1024 MiB by default) with the NIC. A background thread registers additional MRs on demand up to `--rdma_read_pool_mb` (4096 MiB by default). A thread returning pages may deliver targets to several queued requests in FIFO order before it returns.

`--max_body_size` limits the complete RPC body, including metadata, message and attachment, to 64 MiB by default. The attachment length must also fit in a signed 32-bit field. Each receiver advertises its byte limit for incoming READs. A smaller buddy pool advertises its maximum total capacity. A contiguous pool also limits each target to one arena. Messages within the body limit can use SEND when the attachment exceeds the physical READ limit. Both paths enforce the receiver’s full body limit.

With a 32 MiB physical pool limit and room in the RPC body, a 32 MiB attachment can use READ if it meets the other conditions. An attachment of 32 MiB plus one byte uses SEND. For a READ within the limit, the default pool can wait for returned pages or grow. Each frame keeps its own deadline while waiting for a target or the last inline bytes. Expiry fails the connection with `ETIMEDOUT`.

The receiver cuts messages and authenticates them in wire order. Once a READ frame's inline bytes have arrived, its handler can wait for that attachment while the same connection processes a later SEND RPC. Each QP limits outstanding READs with `--rdma_read_max_receives` (default 128). A new READ that exceeds this limit is refused with `ENOBUFS`. While allocations are pending, the QP also bounds the sum of their declared inline lengths to the receive data window multiplied by the local receive block size. A pending allocation that exceeds the remaining budget is cancelled and refused. A READ that obtains its target immediately can carry an inline body larger than one window. If control results cannot be posted and their queue fills, the next READ header applies data backpressure until a control result can be posted.

To use SPDK DMA memory for READ targets, call this function after initializing SPDK and before starting an RDMA server or private-RQ channel. The example initializes RDMA, then creates and installs a buddy pool. It registers 256 MiB initially, grows to 4 GiB on demand, and takes its attachment limit from `max_body_size` (64 MiB by default). [Buddy pool interface](../../src/brpc/rdma/rdma_read_allocator.h)

```cpp
#include <spdk/env.h>
#include "brpc/rdma/rdma_helper.h"
#include "brpc/rdma/rdma_read_allocator.h"

int SetSpdkReadMemory() {
    brpc::rdma::GlobalRdmaInitializeOrDie();
    brpc::rdma::ReadTargetPoolOptions options;
    options.arena_size = 64UL << 20;
    options.arena_count = 4;
    options.max_arena_count = 64;
    options.memory_backend = {
        [](size_t bytes) { return spdk_dma_malloc(bytes, 4096, nullptr); },
        spdk_dma_free
    };
    std::shared_ptr<brpc::rdma::BuddyReadTargetAllocator> pool;
    int rc = brpc::rdma::BuddyReadTargetAllocator::Create(options, &pool);
    if (rc != 0) {
        return rc;
    }
    return brpc::rdma::SetReadTargetAllocator(std::move(pool));
}
```

The `ReadTargetMemoryBackend` callbacks supply raw storage for entire regions and can run concurrently. `allocate(bytes)` must return at least `bytes` of writable memory, or `nullptr` on failure. The pool aligns and registers the region within that allocation. When the region is released, `free` receives the original allocation address, after successful deregistration of any MR. Keep the SPDK environment available until the last region is freed.

Slicing an `IOBuf` can change its starting address or the length of its last segment. Attachments received via SEND may come from ordinary receive blocks. Before submitting NVMe I/O, the application checks the segment boundaries against the controller page size, verifies the NVMe DMA mapping and checks the length against the device's LBA requirements. For asynchronous I/O, keep an `IOBuf` reference to the attachment until the NVMe completion callback.

## SRQ Flags and Parameters

Configure the SRQ settings at process startup. You can also change `rdma_accept_srq` at runtime. Unless otherwise stated, capacities are **per worker**.

* `rdma_connect_srq` selects the receive queue requested on outgoing connections. The default is `false` (dedicated RQ). Set it to `true` to prefer SRQ.
* `rdma_accept_srq` controls SRQ admission for new incoming handshakes across the process. The default is `true`. Set it to `false` to silently reply with `declined=true` before allocating SRQ resources. The server continues to accept dedicated RQ requests over v2 and v3. Existing workers and receive pools remain available to established SRQ connections. The server reads this flag once per new incoming SRQ handshake and accepts runtime updates through `/flags` when `immutable_flags=false`.
* `rdma_srq_workers`: Number of workers per bthread tag. Default: 4.
* `rdma_srq_depth`: Target number of receive WRs posted to the SRQ. Also sets the requested RX CQ capacity. Default: 2048.
* `rdma_srq_pool_blocks`: Maximum number of receive pool blocks, including blocks used for NIC receives, free blocks, and blocks held by the application. Default: 16384.
* `rdma_srq_pool_grow_blocks`: Number of blocks added by each runtime background growth operation. Default: 256.
* `rdma_srq_window`: Send window advertised to the peer for each connection, used initially and restored by a grant. Measured in data WRs. Default: 512.
* `rdma_srq_sq_size`: SQ depth per connection, including slots reserved for control messages. Default: 128.
* `rdma_srq_tx_cq_size`: Capacity requested when creating the shared TX CQ. Default: 8192.
* `rdma_srq_control_reserve`: TX CQ credits reserved for standalone grant control messages. Default: 64.
* `rdma_srq_max_sge`: Maximum number of SGEs per send WR, also limited by the global `rdma_max_sge` setting and device capabilities. Default: 4.
* `rdma_srq_inline_size`: Inline size in bytes requested when creating a QP. Default: 128.
* `rdma_srq_pool_growth_retry_ms`: Retry delay after a background memory allocation or registration failure, in milliseconds. Default: 100.
* `rdma_srq_pool_hugepages`: Attempt 2 MiB alignment and request transparent huge pages. The kernel decides whether huge pages are used. Default: `false`.
