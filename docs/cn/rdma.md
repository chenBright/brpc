# 编译

RDMA 功能目前仅支持在 Linux 上编译和运行，需要相应的网卡与驱动。

使用 config_brpc：

```bash
sh config_brpc.sh --with-rdma --headers="/usr/include" --libs="/usr/lib64 /usr/bin"
make

cd example/rdma_performance  # 示例程序
make
```

使用 CMake：

```bash
mkdir bld && cd bld && cmake -DWITH_RDMA=ON ..
make

cd example/rdma_performance  # 示例程序
mkdir bld && cd bld && cmake ..
make
```

使用 Bazel：

```bash
# Server
bazel build --define=BRPC_WITH_RDMA=true example:rdma_performance_server
# Client
bazel build --define=BRPC_WITH_RDMA=true example:rdma_performance_client
```

# 基本实现

RDMA 通过 verbs API 传输数据，复用 bRPC 的 Socket 接口。默认每条连接使用独立的接收队列，称为专用 RQ。`RdmaTransport` 负责 Socket 适配和 TCP 回退，`RdmaEndpoint` 负责握手和消息解析，`RqConnection` 管理每条连接的 QP 和专用 RQ/CQ。完成通知由 EventDispatcher 分发，`RqConnection::PollCq` 处理 CQ 中的完成记录，再通过 `RdmaEndpoint::Deliver` 将收到的数据交给 InputMessenger 解析。参见 [专用 RQ 实现](../../src/brpc/rdma/rq_connection.cpp)。

专用 RQ 会预先创建一批 QP/CQ，供新连接使用。连接关闭后直接销毁这些资源，不再重置 QP 后放回池中，避免旧连接的异步事件影响新连接。预先创建的资源用完后，新连接需要重新创建 QP/CQ。


bRPC 使用 RDMA RC 模式，每个 `RdmaEndpoint` 对应一个 QP。建连时先通过 TCP 交换 GID、QPN 等参数，再建立 RDMA 连接，这个握手过程复用了 bRPC 的 AppConnect 逻辑。RDMA 连接建立后，原来的 TCP 连接保持 EST 状态，不再传输业务数据。TCP 连接断开时，对应的 RDMA 连接也会置错。

客户端每次新建逻辑连接都先使用 v3 握手。如果首次尝试在收到 v3 标识前遇到对端断开、重置连接或返回 v2 标识，客户端会新建 TCP 连接并使用 v2 专用 RQ。每次逻辑建连最多发送两轮 hello，共用原始连接截止时间。v3 报文截断、解析错误或握手超时会导致建连失败。

`RqConnection` 使用 IOBuf 支持零拷贝收发。发送时，`_sbuf` 保存数据块的引用，直到确认发送完成后才释放。接收时，预先分配的 IOBuf 块由 `_rbuf` 持有，并通过接收请求提交给网卡。每个接收块的大小固定，默认使用 8 KiB 的块。单个发送工作请求（WR）的数据长度不能超过对端接收块的有效容量，较大的 RPC 按此上限分片。

`RqConnection` 通过滑动窗口限制发送量，避免发送速度超过对端的接收能力。接收端通过 ACK 归还发送额度。ACK 使用立即数传递，可以随反向数据一起发送，减少单独发送控制消息的开销。

为减少事件通知，`RqConnection` 根据数据量、窗口余量和 ACK 数量，选择哪些发送请求设置 solicited 标志，以控制对端的接收完成通知。发送端也采用批量完成通知，减少 CQE 数量。

RDMA 收发缓冲区使用前需要向网卡注册内存。注册开销较大，因此 bRPC 通过注册内存池统一管理普通 IOBuf 块，参见 [内存池实现](../../src/brpc/rdma/block_pool.cpp)。可以根据 IOBuf 的峰值用量设置初始池大小，减少运行时分配和注册内存的开销。

私有 RQ 默认在 v3 握手中为 baidu_std 和 fb_rpc 协商 READ（`--rdma_enable_read=true`）。传输层根据本地网卡能力、发送队列和完成队列的可用容量，以及对端可同时响应的 READ 数，确定每个 QP 可以同时发起多少条 READ。若两端不在同一信任域，请在 RDMA 初始化前设置 `--rdma_enable_read=false`，让本进程的 RDMA 连接统一使用 SEND，并关闭普通 RDMA 块池的远端读权限。

访问同一地址且连接配置相同的 baidu_std 和 fb_rpc Channel 可以共用 RDMA 连接。两种协议的响应可以交错返回，客户端按每条消息头中的 `PRPC` 或 `FRPC` 分发响应。

协商 READ 后，发送端自动为每个请求和响应附件选择 READ 或 SEND。选路使用以下两个以字节为单位的可调门槛。

- `--rdma_read_min_size` 设置最小附件总长，默认 512 KiB。握手时取本端和对端配置的较大值。
- `--rdma_read_min_avg_segment` 设置最小平均源段长度，默认 64 KiB，由发送端判断。地址相邻且 rkey 相同的源区间合并为一段，平均段长等于附件总长除以合并后的段数。

达到两个门槛后，整个附件还须具备远端读权限，总长须同时满足本端 `max_body_size` 和对端通告的接收上限，段数须在握手协商的描述符上限内。本端最多支持 1024 段，对端通告的上限更小时取较小值。满足全部条件时，发送端发布 READ 描述符，其余情况随正文走 SEND。[选路实现](../../src/brpc/rdma/rdma_read_frame.cpp)

接收端的目标池按 64 KiB 页分配，优先为整个附件取一个连续段。例如，512 KiB 的单段源附件可以读入一个连续的 8 页目标。目标池发生碎片时，同一个 READ WR 可把一个源段的数据写入多个本地段。达到每条 WR 的 SGE 数或字节数上限时，接收端会拆分 WR。

服务端可用 `cntl->response_attachment().swap(cntl->request_attachment())` 原样回显。客户端通告的上限和源段布局允许时，响应可从原池页走 READ。同一进程既发请求又服务回显时，两端共用接收池，一笔双向 READ 要同时容纳请求和响应的目标页。

`brpc::rdma::MakeReadSourceAppender()` 返回一个只支持移动的 `butil::IOBufAppender`，业务通过它将附件写入默认 READ 源池。每块内存连续，默认大小为 1 MiB，写满后继续申请下一块。已知附件长度时可将其作为 `MakeReadSourceAppender` 的块大小参数，源池有足够大的连续块时整笔附件就能写入一块。

```cpp
#include "brpc/rdma/memory_allocator.h"

auto out = brpc::rdma::MakeReadSourceAppender();
if (out.append(payload.data(), payload.size()) != 0) {
    cntl.SetFailed("Cannot build request attachment");
    return;
}
out.move_to(cntl.request_attachment());
```

默认 READ 源池保存供对端 RDMA READ 的附件数据。接收端使用独立的 READ 目标池。默认源池按 `max_body_size` 选择能容纳最大合法附件的最小 buddy 阶。默认配置下每个 arena 为 64 MiB。需要固定物理块大小时，可显式设置 `--rdma_read_source_pool_arena_mb`。`--rdma_read_source_pool_initial_arenas` 和 `--rdma_read_source_pool_max_arenas` 分别设置初始个数和最大个数，默认为 4 和 16。按默认配置，首次使用时注册 256 MiB，最多注册 1 GiB。最大个数设为 0 可禁用默认 READ 源池。

首次从默认源池取块时会同步注册初始 arena。要把这段等待移到启动阶段，可在 RDMA 初始化成功后、接收流量前调用 `brpc::rdma::WarmUpDefaultReadSourcePool()`。池已就绪或已禁用时返回 0，失败时返回错误码。

每个源块须能放入一个 arena，整个附件可以跨多个块。如果所有 arena 都取不到足够大的连续块且尚有扩容空间，源池在后台注册一个新 arena。申请失败时，当前 Appender 保留已写的源块，本次及后续写入改用普通 IOBuf 块。

`move_to(dst)` 用已写内容替换目标。要向已有附件末尾追加，使用 `dst.append(out.buf().movable())`。业务也可以填好自己的内存并通过 `append_user_data` 将所有权交给 IOBuf。要作为 READ 源，使用 `append_user_data_with_rdma_keys` 包装具备远端读权限的注册内存。[附件构造与内存归还](rdma_read_attachment_api.md#1-用-iobufappender-构造发送附件)

默认接收池交付的附件可能有多段。需要单指针时检查 `backing_block_num() == 1`，也可以在 RDMA 初始化后用 `NewContiguousReadTargetAllocator(options)` 创建独立的连续目标池，再在服务启动前调用 `SetReadTargetAllocator` 安装。对端在发布前检查该池通告的单块上限，超出的整个附件走 SEND。[分配器与选路](rdma_read_attachment_api.md)

应用程序可以调用 `rdma::RegisterMemoryForRdma` 自行注册内存，将返回的 lkey 作为 `append_user_data_with_meta` 的 meta。当 meta 在 1 到 `UINT32_MAX` 之间时，构造用户块会跳过 RDMA 池查询。SEND 直接使用这个 lkey，对包含该块的发送请求关闭 inline。其余 meta 值会在构造时触发 RDMA 池查询。整个区间命中同一 region 时将池的 lkey 和 rkey 存入扩展，未命中时由 SEND 以块的原始数据地址查询手工注册表。因此包装注册基址时可以省略 meta，先包装再注册、注销后重新注册都能生效。直接包装注册范围的子区间时应显式传入 lkey。注销前应等待使用该内存的 SEND 全部完成。

需要远端读取 Host 内存时，先初始化 RDMA，再调用 `auto keys = rdma::RegisterMemoryForRdma(base, len, error)`（`error` 为 `int`）。`error == 0` 表示成功，返回的 `keys.lkey` 和 `keys.rkey` 属于同一个 MR。用 `append_user_data_with_rdma_keys(ptr, size, deleter, keys)` 包装子块，默认允许将其作为远端 READ 源。只有 lkey 时，最后两个参数传 `{lkey, 0}` 和 `butil::IOBuf::RdmaAccess::LOCAL_ONLY`，块只记录 lkey。显式提供的 lkey 和 rkey 都可以为 0。自定义 allocator 可以整区注册一次，用子块的 deleter 还块，等所有子块归还、在途传输完成后，用原始基址调用 `rdma::ReleaseRegisteredMemory(base, free_region)`。注销成功后框架调用一次 `free_region(base)`。注销失败时框架保留整区并在后台重试，调用方应等到释放回调执行才能复用该地址。远端读权限覆盖整个 MR；只需 SEND 的区域可继续使用双参数注册接口。[接口定义](../../src/brpc/rdma/rdma_helper.h)

普通堆块用块头中的指针链接 TLS 或 IOPortal 的块链。池块在构造时用同一指针指向自己的扩展，扩展保存链指针和 RDMA 池 region 的 lkey、rkey 或 URMA segment。64 位块头为 32 字节，默认 8 KiB 池块可承载 8160 字节。SRQ 接收池仅注册本地写权限。应用转发其中的块或子区间时，SEND 使用缓存的 lkey，这些字节不会成为 READ 的源。

用户块用同一块头槽保存旧接口传入的完整 64 位 meta，切片可通过 `get_first_data_meta()` 读回原值。手工注册 URMA 内存时，将 `RegisterMemoryForUrma` 返回的 segment 句柄作为 meta 传入。非零 meta 会跳过 URMA 池查询，由 URMA SEND 直接用作句柄。meta 为 0 时，构造用户块才查询 URMA 池并缓存命中的 segment。用户块的扩展紧跟块头，通过 `block + 1` 访问，保存 deleter 和构造时取得的注册信息。`IOBuf::MemoryRegistration` 用 `rdma.lkey` 和 `rdma.rkey` 保存 RDMA 注册的 key，用 `urma_segment` 保存 URMA 的 segment 句柄。切片与原附件共享扩展。升级时需要一起重新编译 bRPC 和使用 IOBuf 的应用、库。[Block 定义](../../src/butil/iobuf_inl.h)

初始化时，bRPC 会读取网卡能力并选择设备、端口和 GID 等参数。如果默认值不适合当前网络，可以通过下文的配置参数指定。参见 [RDMA 初始化实现](../../src/brpc/rdma/rdma_helper.cpp)。

专用 RQ 默认采用事件驱动，设置 `rdma_use_polling=true` 可开启轮询模式。`rdma_poller_num` 控制轮询器数量，`rdma_poller_yield` 控制轮询器是否主动让出 CPU。轮询模式还支持每轮执行一个回调，可用于配合 io_uring、SPDK 等。

`event_dispatcher_edisp_unsched` 同时影响 TCP 和 RDMA 的 EventDispatcher。默认值为 `false`，EventDispatcher 可被调度，设为 `true` 时不可被调度。

# 共享接收队列（SRQ）

SRQ（Shared Receive Queue）让多个连接共享接收队列和预分配的缓冲区，减少接收资源占用。每个连接仍有独立的 RC QP 和发送队列（SQ），同一个 worker 上的连接共享 SRQ、接收完成队列（RX CQ）、发送完成队列（TX CQ）和接收内存池。

每个 bthread tag 下默认有 4 个 worker，按需创建，连接分配到其中一个 worker。每个 worker 管理一个 SRQ，收到事件时由 bthread 处理队列，不占用专门的常驻线程。

`RdmaEndpoint` 通过 [RdmaConnection 接口](../../src/brpc/rdma/rdma_connection.h) 选择 `RqConnection`（专用 RQ/CQ）或 `SrqConnection`（共享 SRQ/CQ），两条路径都通过 `RdmaEndpoint::Deliver` 将数据交给 InputMessenger 解析。

## 适用场景

SRQ 适用于海量连接、稀疏请求的 RPC 场景。例如，客户端需要连接大量分片或下游节点，但同一时刻只有少量连接在收发请求，大部分连接处于空闲状态。专用 RQ 为每条连接预留接收块和 CQ，内存随连接数增长。SRQ 将这些资源集中到 worker 上，按同时活跃的请求量配置容量。

对于单连接持续高并发、少量连接持续满载的负载，SRQ 节省的内存有限，共享资源竞争还可能影响吞吐和尾延迟。选择时，应按实际连接数、活跃比例、消息大小和突发并发，比较两种模式的内存、CPU、吞吐及 P50/P99 延迟。

## 优势

- **节省接收资源**：多个连接共享接收块和 CQ，无须为每条空闲连接单独分配接收缓冲区。QP、SQ、发送记录和 Socket 状态仍按连接分配。
- **首次发送无需申请额度**：握手时确定初始发送窗口，连接可以直接发送数据。后续通过 soft request / hard request 请求新的发送额度，由对端返回 grant。grant 可随反向数据返回，必要时单独发送控制消息。
- **支持零拷贝**：发送可直接引用已注册的 IOBuf 数据。启用 `rdma_recv_zerocopy` 后，接收片段不小于 `rdma_zerocopy_min_size` 且空闲块足够时，可以直接把接收块交给上层。小片段或空闲块不足时，将数据复制到普通 IOBuf，原接收块立即复用。这可以防止未收完的消息或长期持有的附件占满接收缓冲区。

## 限制

- **连接间有资源竞争**：同一 worker 的连接共用接收队列、TX CQ 额度和 CQ 处理能力。大量连接同时发送时，可能需要等待发送额度，或因对端暂无接收请求而触发 RNR 重试。TX CQ 额度目前不保证在连接间严格公平分配。共享 CQ 或 SRQ 的致命错误会影响该 worker 上的所有连接。
- **本地条件**。SRQ 需要 v3 握手、事件模式以及足够的网卡和驱动资源。使用 polling 模式时，即使客户端优先使用 SRQ，首轮 hello 也直接请求专用 RQ。
- **握手回退**。若客户端在发送 hello 前无法创建 SRQ，会在原 TCP 连接上尝试专用 RQ。v3 服务端仅在拒绝本轮握手时设置 `declined=true`，并将必填参数清零，以便旧客户端识别。若应答中没有该字段，客户端也会将必填参数全零，或专用 RQ 参数合法且 `qp_num=0` 的历史应答识别为拒绝。收到拒绝报文、收到有效的专用 RQ 应答，或本地 SRQ QP 激活失败时，客户端发送 `ACK=0` 结束本轮握手。本地专用 QP 分配成功后，客户端在新连接上交换 v3 专用 RQ 参数。如果分配失败，就在原连接上使用 TCP。如果第二轮也被拒绝，则在第二条连接上使用 TCP。仅支持 TCP 的服务端返回相同的拒绝报文，因此启用 SRQ 的客户端可能多建一条连接。

## 使用方法

启用 RDMA 后，在客户端设置 `rdma_connect_srq=true` 即可优先请求 SRQ。两端均使用事件模式（默认）。服务端默认接受 SRQ 请求，按需创建或复用 worker。如需拒绝新的 SRQ 请求，在服务端设置 `rdma_accept_srq=false`。参见 [SRQ 开关与参数](#srq-开关与参数)。

## 容量规划

`rdma_recv_block_type` 控制接收块大小，默认每块 8 KiB。按默认配置，每个 worker 用于 SRQ 接收的 2048 个缓冲区约占 16 MiB，接收池最多占用约 128 MiB，4 个 worker 合计最多约 512 MiB。这些数值只计算接收块内存，元数据、QP/SQ/CQ 和普通 IOBuf 内存池等开销需要另外计算。

初始化时按 `rdma_srq_depth` 预分配接收块，并分配一批备用块。运行中空闲块不足时，后台按段扩容。`rdma_srq_pool_blocks` 是容量上限，不表示启动时的分配量，也不限制 RPC 消息大小或进程总内存。已分配的分段目前不会因空闲自动释放。复制接收数据所用的 IOBuf 来自普通内存池，由 `rdma_memory_pool_*` 参数管理。

调整参数时需要注意：

- `rdma_srq_pool_blocks` 必须大于 `rdma_srq_depth`。留足备用块，才能在业务或解析器持有接收数据时继续零拷贝。备用块不足时会改用复制。
- `rdma_srq_window` 表示每条连接的发送额度，不对应为该连接预留的物理接收块。接收深度应按同时活跃连接的突发流量设置，单纯增大发送窗口可能加重接收队列压力。
- `rdma_srq_tx_cq_size` 必须大于 `rdma_srq_control_reserve`。可提交的发送请求数还受每连接 SQ 和发送窗口限制，只增加其中一个参数不一定提高吞吐。
- 增加 `rdma_srq_workers` 可以让更多 worker 分担不同连接的处理工作，但也会增加 SRQ、CQ 和接收池的内存开销。同一连接始终由一个 worker 处理。

`rdma_sq_size`、`rdma_rq_size` 和 `rdma_cqe_poll_once` 用于专用 RQ，不控制 SRQ。SRQ 每次查询 TX CQ 或 RX CQ 最多读取 32 个 CQE。全局 `rdma_max_sge` 仍会限制 SRQ 发送的 SGE 数。接收深度、CQ 容量、SGE 和 inline 大小还受网卡及驱动能力限制。

# 参数

可配置参数如下：
* `rdma_trace_verbose`：打印 RDMA 建连日志，默认 `false`。
* `rdma_client_handshake_version` 已废弃，保留以兼容旧启动参数。客户端始终先尝试 v3。
* `rdma_recv_zerocopy`：启用接收零拷贝，默认 `true`。
* `rdma_zerocopy_min_size`：接收零拷贝的最小片段大小，默认 512 B。
* `rdma_recv_block_type`：接收缓冲区的块类型，可选 `default`（8 KiB）、`large`（64 KiB）或 `huge`（2 MiB），默认 `default`。
* `rdma_prepared_qp_size`：预先创建的 QP 队列大小，默认 128。
* `rdma_prepared_qp_cnt` 控制**每个进程**预建的专用 QP 数量，默认 1024。事件模式下，每个条目占用 1 个 QP、2 个 CQ 和 1 个 completion channel fd。默认资源池合计占用 1024 个 QP、2048 个 CQ 和 1024 个 fd。polling 模式下，每个条目占用 1 个 QP 和 1 个收发共用的 CQ，completion channel fd 开销为零。此前通过启用 SRQ 跳过专用 QP 预建的部署，可在升级时将该参数设为 0，继续按需分配专用 QP。
* `rdma_max_sge`：每个发送请求允许的最大 SGE 数，默认 0，表示使用设备支持的上限。
* `rdma_sq_size`：SQ 大小，默认 128。
* `rdma_rq_size`：RQ 大小，默认 128。
* `rdma_cqe_poll_once`：每次从 CQ 获取的最大 CQE 数，默认 32。
* `rdma_gid_index`：本地 GID 表的索引，默认 -1，表示选择最大的可用索引。
* `rdma_port`：IB 设备的端口号，默认 1。
* `rdma_device`：IB 设备名称，默认为空，表示使用第一个 active 的设备。
* `rdma_memory_pool_initial_size_mb`：内存池初始大小，单位为 MB，默认 1024。
* `rdma_memory_pool_increase_size_mb`：内存池每次扩容的大小，单位为 MB，默认 1024。
* `rdma_memory_pool_max_regions`：内存池的最大分段数，默认 3。
* `rdma_memory_pool_buckets`：内存池用于分散锁竞争的 bucket 数量，默认 4。
* `rdma_memory_pool_tls_cache_num`：每个线程缓存的块数，默认 128。
* `rdma_use_polling`：启用 RDMA 轮询模式，默认 `false`。
* `rdma_poller_num`：轮询器数量，默认 1。
* `rdma_poller_yield`：轮询器是否主动让出 CPU，默认 `false`。
* `event_dispatcher_edisp_unsched`：控制 EventDispatcher 是否不可被调度，默认 `false`。设为 `true` 时不可被调度。
* `rdma_disable_bthread`：禁用 bthread，默认 `false`。

## 单边 READ 的认证

接收 READ 帧时，`InputMessageHandler::verify` 必须为空或使用该协议的内置 verifier。若配置了自定义 verifier，接收端以 `EPROTONOSUPPORT` 关闭连接。RDMA SEND 和 TCP 支持自定义 verifier。baidu_std 应用可以通过 `ServerOptions.auth` 提供自己的 `Authenticator`，由内置 verifier 调用它校验凭据。

## 单边 READ 发送源额度

所有连接共用 `--rdma_read_source_limit_mb`，默认 4096 MiB，最小 2048 MiB。发布附件前按其字节数预留额度。收到 `READ_DONE` 或 `READ_REJECTED` 后，CQ 在会话锁外直接释放发布项的附件引用，释放返回后归还额度。最后一个引用会触发用户 deleter。若它阻塞，使用同一 poller 的其他 QP 也要等它返回才能继续推进。若本地 SEND 也引用同一块，它会持有自己的 IOBuf 引用直到发送完成，因此额度归还后内存仍可能被占用。注销 MR 失败时，定时重试会保留该区域直至注销成功。重试期间固定的内存可以超出源额度。这个上限只做记账，配置值不会触发内存预分配。

额度用尽时，写线程先发送已经组帧的请求。队首 READ 首次申请额度失败时，用 `--rdma_read_timeout_ms`（默认 30 秒）确定截止时间，后续重试沿用这个时间。到期后连接以 `ETIMEDOUT` 失败，并通知队列中尚未发出的写入。成功发布后另行计时，等待对端的完成或拒绝通知。

## 单边 READ 接收目标内存

每个进程有自己的 READ 目标分配器和页池，供本进程所有 READ 连接共用。启用 READ 时，普通 RDMA 块池和目标池的 MR 均允许本地写和远端读。发布一个块的 rkey 会授权对端读取整个 MR，包括同一 region 中其他连接使用的块。因此使用 READ 的对端应处于同一信任域。

默认的 host 后端使用 `posix_memalign` 和 `free` 分配、释放整块 region。分配器交付的完整 READ 目标中，每段起始地址都按池页对齐（默认 64 KiB），除末段外，每段长度都是池页大小的整数倍。启用池且本机私有 RQ 可以协商 READ 时，首个 RDMA 服务端或私有 RQ 客户端按 `--rdma_read_pool_initial_mb` 分配并向网卡注册初始容量（默认 1024 MiB），随后由后台线程按需注册新 MR，直至 `--rdma_read_pool_mb`（默认上限 4096 MiB）。归还页的线程可能在返回前按 FIFO 顺序为多笔排队申请交付目标。

`--max_body_size` 限制完整 RPC body，包括元数据、正文和附件，默认 64 MiB。READ 附件长度还受 `INT32_MAX` 约束。握手按方向通告有效上限，请求看服务端，响应看客户端。接收池容量更小时，buddy 池通告最多可注册的总容量，连续池通告单个 arena 的容量。附件超过池容量时，合法消息整笔走 SEND。接收端对 READ 和 SEND 都检查完整 body。

例如，完整 RPC 在 `max_body_size` 内、对端的固定池最多能接收 32 MiB 时，满足其他条件的 32 MiB 附件可以走 READ，32 MiB 加 1 字节的附件走 SEND。上限内的 READ 遇到池页暂时不足，会等待还页或扩容，到准入期限则以 `ETIMEDOUT` 关闭连接。

要让本进程的 READ 目标使用 SPDK DMA 内存，在初始化 SPDK 后、启动 RDMA server 或私有 RQ channel 前，调用下面的函数。示例在 RDMA 初始化后创建 buddy 池，初始注册 256 MiB，按需扩至 4 GiB，单笔上限跟随 `max_body_size`（默认 64 MiB）。[Buddy 池接口](../../src/brpc/rdma/rdma_read_allocator.h)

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

两个回调可能并发执行。`allocate(bytes)` 须返回至少 `bytes` 字节的可写区域，失败时返回 `nullptr`。框架在区域内对齐并注册 MR。区域释放时，`free` 收到原始分配地址，已注册区域须先成功注销。SPDK 环境须保持可用，直至最后一个区域释放。

切片可能改变 `IOBuf` 的首地址或末段长度，走 SEND 的附件也可能来自普通接收块。提交 NVMe I/O 前，应用根据控制器页大小检查实际提交的分段边界，并确认内存已映射给 NVMe、长度满足设备的 LBA 要求。异步 I/O 上下文应持有附件的 `IOBuf` 引用直到 NVMe 完成回调。[NVMe PRP 布局](rdma_endpoint_one_sided.md#nvme-prp)

## SRQ 开关与参数

以下 SRQ 配置在进程启动时设置，`rdma_accept_srq` 也支持运行时修改。除另有说明外，容量均按**每个 worker**计算。

* `rdma_connect_srq` 控制出站连接请求的接收队列，默认 `false`（专用 RQ）。设为 `true` 时优先请求 SRQ。
* `rdma_accept_srq` 控制整个进程对新入站 SRQ 握手的准入，默认 `true`。设为 `false` 后，服务端在分配 SRQ 资源前静默回复 `declined=true`。v2 和 v3 的专用 RQ 请求仍按原流程协商。已有 worker 和接收池继续供已建立的 SRQ 连接使用。服务端在每次新的入站 SRQ 握手时读取一次开关。若 `immutable_flags=false`，可通过 `/flags` 在线修改。
* `rdma_srq_workers`：每个 bthread tag 的 worker 数量，默认 4。
* `rdma_srq_depth`：SRQ 中接收请求（WR）的目标数量，也用于配置 RX CQ 容量，默认 2048。
* `rdma_srq_pool_blocks`：接收内存池的块数上限，包含供网卡接收、空闲和上层持有的块，默认 16384。
* `rdma_srq_pool_grow_blocks`：运行时每次后台扩容的块数，默认 256。
* `rdma_srq_window`：每条连接告知对端的发送窗口，初始及收到 grant 后使用此值，单位为数据 WR，默认 512。
* `rdma_srq_sq_size`：每连接 SQ 深度，包含控制消息预留槽位，默认 128。
* `rdma_srq_tx_cq_size`：创建共享 TX CQ 时指定的容量，默认 8192。
* `rdma_srq_control_reserve`：TX CQ 中为独立 grant 控制消息预留的额度，默认 64。
* `rdma_srq_max_sge`：每个发送 WR 的最大 SGE 数，还受全局 `rdma_max_sge` 和设备能力限制，默认 4。
* `rdma_srq_inline_size`：创建 QP 时请求的 inline 字节数，默认 128。
* `rdma_srq_pool_growth_retry_ms`：后台分配或注册内存失败后的重试间隔，单位为毫秒，默认 100。
* `rdma_srq_pool_hugepages`：尝试按 2 MiB 对齐内存并申请透明大页，是否使用大页由内核决定，默认 `false`。
