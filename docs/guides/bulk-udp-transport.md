# Luminol 高速无线大块数据传输开发指南（Wi-Fi 性能模式 + Reliable Bulk-UDP API）

> **适用版本**：Luminol Core ABI v3（`S5NetSvc v3` / `S5_NET_SHM_VERSION = 2`），面向 Panasonic Lumix DC-S5 / DC-S5D（`MC801` V2.90）。  
> **实机实测基线（5 GHz VHT80 `433 Mb/s`，`-36 dBm`）**：开启「Wi-Fi 性能模式 → 高速(耗电)」后，Bulk-UDP（BUDP）100% 无损吞吐达 **8.52 MiB/s（上传） / 8.48 MiB/s（下载）**，比原厂模式 TCP 吞吐提升 **2.2×～3.4×**，且默认「原厂」模式保持 100% 原厂驱动参数，对 `lumixlab.s5p` 等既有业务零回归。

---

## 一、Wi-Fi 性能模式：「原厂」与「高速(耗电)」切换说明

相机端 **Luminol 控制中心 → 网络 → Wi-Fi 连接 → Wi-Fi 性能模式**（KV 键 `wifi.perf`，默认 `0 = 原厂`）将原本分散的 STA 省电与 SDIO 提频统一为单一二态开关：

| 项目 | `0 = 原厂 (Stock)`（默认） | `1 = 高速(耗电) (High Speed)` |
| :--- | :--- | :--- |
| **802.11 STA 省电（`set_power_mode`）** | `1`（Fast PS 开启，待机更省电） | `0`（CAM 持续激活，无 Beacon 唤醒抖动） |
| **SDIO0 总线时钟（`/proc/s5_sdio_hs`）** | `24.75 MHz`（原厂 `/2` 分频） | `49.5 MHz`（`1:1` 旁路 + HS 采样相位 `0x0101`，仅在 `CONNECTED`/AP 就绪后动态切换） |
| **内核聚合优化（`/proc/s5_perf`）** | 关闭（`rx_gro=0`、`tx_coal=0`） | 开启：`rx_gro`（`max=32`, `hold=1800 us`）、`tx_coal`（`batch=16`, `1000 us`）、AP 原生 WMM |
| **`wlan_gen3.ko` 队列/BA 窗口** | 原厂：`rx2os=4`, `vht_rxba=32`, `Tc1MinRsv=1`, `qlen_upd=60` | 调优：`rx2os=32`, `vht_rxba=64`, `Tc1MinRsv=6`（防 AC_BE 饿死）, `qlen_upd=15` |
| **Linux Socket 缓冲与 TCP 选项** | `rmem/wmem_max = 1 MiB`, `dev_weight = 64`, `tcp_timestamps = 1` | `rmem/wmem_max = 2 MiB`, `dev_weight = 128`, `tcp_timestamps = 0` |
| **WMM 队列优先级** | `SEND_PHYS` 保持原厂 `AC_BE` | `SEND_PHYS` 与 BUDP 启用 `WMM AC_VI`（`IP_TOS=0xA0`, `SO_PRIORITY=5`） |
| **适用场景** | 日常连接、原厂兼容、`lumixlab.s5p`、省电待机 | RAW/视频大文件无线备份、自定义高速图传/同步通道 |

### 程序化切换（插件 / 内部模块）

```c
/* 通过 S5NetSvc::wifi_ctrl 实时切换（无需重连 Wi-Fi） */
S5NetWifiCtrlReq req = {0};
req.mode  = S5_NET_WIFI_MODE_PERF;
req.flags = enable_fast ? S5_NET_WIFI_F_HIGH_SPEED : 0u;
api->net_wifi_ctrl(&req);
```

> **安全回滚保证**：断开 Wi-Fi、停止网络服务、卸载 `s5_sae.ko` 或关机时，`s5netd` 与 `s5_sae.ko` 会自动将 SDIO0 降回 `24.75 MHz` 并恢复全部 `rWifiVar`/`rQM`/GRO/TX 聚合参数至 100% 原厂值。

---

## 二、传输通道选型对比（5 GHz VHT80 高速模式实测）

| 通道 API | 传输协议与语义 | 实测吞吐（UP / DOWN） | CPU3 瓶颈特征 | 推荐用途 |
| :--- | :--- | :---: | :--- | :--- |
| `net_tcp_send` / `ZC_RX` | 流式 TCP（经 384 KiB SHM） | `~2.0～3.5 MiB/s` | RTOS 60 Hz 轮询 + 拷贝 | 控制信令、小 JSON、SSH 命令行 |
| `net_send_phys` / `net_recv_phys` | 零拷贝物理 DRAM TCP（单次 ≤ 2 MiB） | **`6.90 / 5.61 MiB/s`** | 单核 Linux TCP 协议栈 + ACK 往返 | 标准 HTTP/HTTPS 下载、需跨公网/路由器穿透 |
| **`net_budp_send_phys` / `net_budp_recv_phys`** | **可靠大块 UDP + 256-bit 稀疏 SACK（单次 ≤ 1 MiB）** | **`8.52 / 8.48 MiB/s`**（`0%` 丢包） | `pvsdio ~12.5k IRQ/s`（贴近 MT6630 SDIO 硬件物理上限） | **局域网/直连热点大文件（RAW / MP4 / 批量同步 / 自定义高速通道）** |

---

## 三、Reliable Bulk-UDP（BUDP）API 参考（`S5NetSvc v3`）

所有接口均通过 [sdk/include/s5_net_abi.h](../../sdk/include/s5_net_abi.h)、[sdk/include/s5_service_abi.h](../../sdk/include/s5_service_abi.h)（`S5NetSvc v3`）和 [sdk/include/s5_plugin_abi.h](../../sdk/include/s5_plugin_abi.h)（`S5CoreApi`）暴露给插件与 Core 模块。

### 3.1 容量与常量

| 宏 | 值 | 说明 |
| :--- | :---: | :--- |
| `S5_NET_MAX_BUDP` | `2` | 最多同时打开 2 个独立 BUDP 通道（例如 1 个上行 + 1 个下行，或 2 路并发） |
| `S5_NET_BUDP_MAX_LEN` | `1,048,576`（1 MiB） | 单次 `send_phys` / `recv_phys` 最大长度；大文件拆分为多个 `<= 1 MiB` 块流水线传输 |
| `S5_NET_BUDP_HDR_SZ` | `12 B` | 数据包头 `{ uint32_t xfer_id, uint32_t seq, uint32_t dlen }` |
| `S5_NET_BUDP_PAY_SZ` | `1460 B` | 单包最大净荷（`12 + 1460 = 1472 B` UDP 载荷，严格贴合 `1500 B` IPv4 MTU 零分片） |
| `S5_NET_BUDP_SACK_SZ` | `44 B` | 确认包 `{ uint32_t magic("SACK"), uint32_t xfer_id, uint32_t base, uint32_t mask[8] }` |
| `S5_NET_BUDP_WIN` | `256` | 滑动窗口大小（`256 × 1460 B ≈ 365 KiB` 在途数据） |
| `S5_NET_BUDP_F_AC_VI` | `1u << 0` | 强制在 socket 上设置 `WMM AC_VI`（`IP_TOS=0xA0`, `SO_PRIORITY=5`） |
| `S5_NET_BUDP_F_REUSEADDR` | `1u << 1` | 绑定时设置 `SO_REUSEADDR` |

### 3.2 核心函数与事件

```c
/* 1. 打开 BUDP 通道（local_port=0 由 OS 分配临时端口；绑定完成后触发 S5_NET_EV_BUDP_OPENED） */
int      api->net_budp_open(uint16_t local_port, uint16_t flags, s5_net_budp_cb on_event, void *ctx);

/* 2. 查询实际绑定端口（在收到 S5_NET_EV_BUDP_OPENED 后有效） */
uint16_t api->net_budp_get_port(int32_t budp_id);

/* 3. 从 RTOS 物理/低 VA 内存可靠发送到对端（单通道同一时刻仅允许 1 个在途 TX 或 RX） */
int      api->net_budp_send_phys(int32_t budp_id, const S5NetBudpXfer *xfer);

/* 4. 从对端可靠接收至 RTOS 物理/低 VA 内存（完成后内核与 RTOS 自动维护 D-Cache 一致性） */
int      api->net_budp_recv_phys(int32_t budp_id, const S5NetBudpXfer *xfer);

/* 5. 关闭通道（立即关闭 CPU3 socket 并 munmap 1 MiB 暂存页，释放后 0 B 驻留内存） */
int      api->net_budp_close(int32_t budp_id);
```

回调函数签名：`void on_budp_ev(void *ctx, int32_t budp_id, uint32_t ev_type, const S5NetBudpDone *done)`

| 事件 | `done` | 语义 |
| :--- | :---: | :--- |
| `S5_NET_EV_BUDP_OPENED` (`10`) | `NULL` | UDP 端口绑定成功，可调用 `net_budp_get_port(budp_id)` 获取端口号并通过控制信道告知对端 |
| `S5_NET_EV_BUDP_TX_DONE` (`11`) | 非空 | `done->bytes_or_err == (int32_t)len` 表示对端已 100% 确认所有分片；`< 0` 为负 errno（如 `-110` 超时） |
| `S5_NET_EV_BUDP_RX_DONE` (`12`) | 非空 | `done->bytes_or_err == (int32_t)len` 表示 100% 字节已写入 DRAM 且已执行 `s5_dcache_clean_inv`，RTOS 可立即读取/写 SD 卡 |
| `S5_NET_EV_BUDP_CLOSED` (`13`) | `NULL` | 通道打开失败或网络层停用导致通道关闭 |

> **插件版本兼容检查**：插件启动时应检查 `api->net_budp_open != NULL`（由 `s5_plugin_bind_api()` 根据 `S5NetSvc.struct_size` 自动绑定），在旧版 Core 上可优雅回退至 `net_send_phys` / TCP。

---

## 四、在线路协议规范（Wire Format）

所有整数字段均为 **小端序（Little-Endian）**，单包不超过 `1472 B`（IPv4 无分片）：

### 4.1 数据包（Sender → Receiver，12 B 头 + 载荷）

```text
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                        xfer_id (u32 LE)                       |  == S5NetBudpXfer.token
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                          seq (u32 LE)                         |  0 .. total_pkts - 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                         dlen (u32 LE)                         |  1460 (尾包 1..1460)
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                     payload[0 .. dlen - 1]                    |  偏移 = seq * 1460
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

- `xfer_id` 用于跨块隔离：连续发送多块 `1 MiB` 数据时，**每块必须递增 `token`（`xfer_id`）**，防止上一块迟到的重传包或重复 SACK 污染下一块。
- 接收端严格校验 `dlen == min(1460, total_len - seq * 1460)`，且 `seq < total_pkts`。

### 4.2 稀疏位图确认包（Receiver → Sender，固定 44 B）

```text
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|               magic = 0x4B434153 ("SACK" LE)                  |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                        xfer_id (u32 LE)                       |  匹配当前块 token
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                         base (u32 LE)                         |  首个尚未收到的连续 seq
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                     mask[0 .. 7] (8 x u32)                    |  bit d=1 表示 base+d 已收到
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

- **SACK 触发策略**：每收到 **64 包** 或距上次 SACK 超过 **6 ms** 发送 1 帧 SACK；若空闲超时 **10 ms** 补发 1 帧心跳 SACK；当 `base >= total_pkts` 时**连发 3 帧最终 SACK** 以防最后一帧丢包。
- **选择性重传防抖（Anti-Spurious-RTX）**：发送端在收到 SACK 发现窗口空洞时，仅重传发出时间 **≥ 25 ms** 的缺口包；若 **40 ms** 未收到任何 SACK 触发 RTO 补发窗口内 ≥ 40 ms 未确认包。这避免了 802.11 A-MPDU 乱序引发的虚假重传。

---

## 五、高效调用最佳实践

### 5.1 内存分配与红线对齐铁律

1. **对齐要求**：
   - `net_budp_send_phys`（TX）：`phys_addr` 必须 **32 B 对齐**（建议统一按 **64 B 对齐** 分配）。
   - `net_budp_recv_phys`（RX）：`phys_addr` 必须 **64 B 对齐**（防止 CPU3 `DCCIMVAC` 与相邻 RTOS 变量产生 64 B 缓存行伪共享）。
2. **合法 DRAM 区域**：使用 `api->heap_alloc(size, 64u)` 分配（自动落在安全的 Bank-0 `>= 0x0FC00000` 或 PB3 堆洞 `0x07A60000..0x07EE6FFF`，绝不触碰受保护的 `20_osdover` `0x0F000000..0x0F9FFFFF`）。
3. **传虚拟地址即可**：RTOS 侧直接传 `(uint32_t)(uintptr_t)buf`，`s5_net.c` 自动转换为物理总线地址并处理 `s5_dcache_clean` / `s5_dcache_clean_inv`；传输完成前**不得释放或覆写该缓冲**。

### 5.2 控制面 + 数据面分离（强烈推荐架构）

BUDP 专注纯大块载荷搬运，不自带建连/文件名/整文件校验信令。推荐采用 **「1 条 TCP 控制连接 + 1 条 BUDP 数据通道」** 模式：

1. **TCP 控制面**：负责认证、协商文件名、总字节数、单块大小（如 `1 MiB`）、每块 `xfer_id`、两端 BUDP UDP 端口号以及最终整文件 **CRC32 / SHA-256** 校验。
2. **BUDP 数据面**：控制面约定好下一块的 `(xfer_id, chunk_len, peer_udp_port)` 后，接收端先调用 `net_budp_recv_phys()` 挂起接收，再通过 TCP 回复 `READY`（或发 1 个控制字节），发送端随即启动传输，消除首包抢跑。

### 5.3 双缓冲流水线（消除 SD 卡读写与无线传输串行气泡）

如果按「读 1 MiB SD → 发 1 MiB BUDP → 再读下一块」串行执行，SD 卡读写耗时（约 20～40 ms/MiB）会拉低总带宽 15%～30%。使用 **2 × 512 KiB（或 2 × 1 MiB）双缓冲** 让 **CPU0 SD 读写** 与 **CPU3 BUDP 无线传输** 并行重叠：

```c
/* 示例：RTOS 插件将大文件以 2 x 1 MiB 双缓冲高速发送到 PC */
#define CHUNK_SZ (1024u * 1024u)

typedef struct {
    const S5CoreApi *api;
    int32_t  budp_id;
    uint32_t fd;
    uint32_t peer_ip_be;
    uint16_t peer_port;
    uint8_t *buf[2];        /* 两个 64B 对齐的 1 MiB s5_heap 缓冲 */
    uint32_t filled[2];     /* buf[i] 当前待发字节数 */
    uint8_t  tx_slot;       /* 当前正在 BUDP 发送的槽位 (0/1) */
    uint8_t  tx_busy;       /* 1 = CPU3 正在发送 buf[tx_slot] */
    uint8_t  eof;
    uint32_t next_token;
} FastSender;

static void start_next_chunk(FastSender *s) {
    if (s->tx_busy) return;
    uint8_t cur = s->tx_slot;
    if (s->filled[cur] == 0u) return; /* 全部发送完成 */

    S5NetBudpXfer x = {0};
    x.phys_addr    = (uint32_t)(uintptr_t)s->buf[cur];
    x.len          = s->filled[cur];
    x.peer_ipv4_be = s->peer_ip_be;
    x.peer_port    = s->peer_port;
    x.token        = ++s->next_token;
    x.timeout_ms   = 10000u;

    if (s->api->net_budp_send_phys(s->budp_id, &x) == S5_NET_OK) {
        s->tx_busy = 1u;
        /* CPU3 已接管 buf[cur] 并拷入 Linux 暂存区；立即异步预读另一槽 buf[cur ^ 1]！ */
        uint8_t nxt = cur ^ 1u;
        if (!s->eof && s->filled[nxt] == 0u) {
            uint32_t n = s->api->file_read(s->fd, s->buf[nxt], CHUNK_SZ);
            if (n > 0u) s->filled[nxt] = n;
            else        s->eof = 1u;
        }
    }
}

static void on_budp_ev(void *ctx, int32_t bid, uint32_t ev, const S5NetBudpDone *done) {
    FastSender *s = (FastSender *)ctx;
    (void)bid;
    if (ev == S5_NET_EV_BUDP_TX_DONE && done) {
        s->tx_busy = 0u;
        if (done->bytes_or_err < 0) {
            /* 超时或错误：通过 TCP 控制面协商重传当前块或中止 */
            return;
        }
        s->filled[s->tx_slot] = 0u;
        s->tx_slot ^= 1u;
        start_next_chunk(s); /* 零气泡立即切入已预读好的下一槽 */
    }
}
```

> **接收端同理（PC → 相机写 SD）**：收到 `S5_NET_EV_BUDP_RX_DONE` 后立即把另一空闲槽位挂给 `net_budp_recv_phys()` 接收下一块，同时通过 `sched_post_deferred()`（或后台任务）将刚收完的槽位写入 SD 卡。注意单块 `file_read`/`file_write` 切分在 `<= 256 KiB` 或放入 deferred job，避免单次阻塞 UI 轮询线程过久。

### 5.4 PC 端（Python）自适应限速发送与高速接收参考

PC 侧向相机上传（`PC → Camera`）时，千兆有线网卡的突发速度（~1000 Mbps）远高于 MT6630 SDIO 入口速率（~72 Mbps），**如果 PC 不限速狂灌，会瞬间打爆路由器和 MT6630 RX FIFO 导致严重丢包**。采用**自适应令牌桶（72 Mbps 起步，无丢包平滑爬升至 120 Mbps，遇重传回退）**可将实机上传稳定在 **`8.5 MiB/s` 且 `rtx = 0`**：

```python
import socket, struct, time

HDR_SZ     = 12
PAY_SZ     = 1460
SACK_MAGIC = 0x4B434153
WIN        = 256

def budp_send_block(sock: socket.socket, dst: tuple[str, int],
                    xfer_id: int, data: memoryview, timeout: float = 10.0) -> int:
    """PC -> Camera 100% lossless upload (adaptive token-bucket pacing)."""
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4 * 1024 * 1024)
    sock.setsockopt(socket.IPPROTO_IP, socket.IP_TOS, 0xA0)  # WMM AC_VI
    sock.setblocking(False)

    total_len  = len(data)
    total_pkts = (total_len + PAY_SZ - 1) // PAY_SZ
    base = nxt = rtx_cnt = 0
    mask = [0] * 8
    tx_ts = [0.0] * total_pkts

    pace_mbps = 72.0
    tokens = 24.0 * 1472.0
    t_start = last_t = last_sack = last_adj = time.perf_counter()

    while base < total_pkts:
        now = time.perf_counter()
        if now - t_start > timeout:
            raise TimeoutError(f"BUDP send timeout base={base}/{total_pkts}")

        # 1. 收取相机 SACK 并推进窗口
        got_sack = False
        for _ in range(32):
            try:
                sp, _ = sock.recvfrom(128)
            except (BlockingIOError, OSError):
                break
            if len(sp) >= 44:
                magic, xid, nb = struct.unpack_from("<III", sp, 0)
                if magic == SACK_MAGIC and xid == xfer_id and nb >= base:
                    m = list(struct.unpack_from("<8I", sp, 12))
                    if nb > base:
                        base = min(nb, total_pkts)
                        mask = m
                    else:
                        mask = [a | b for a, b in zip(mask, m)]
                    if nxt < base:
                        nxt = base
                    got_sack = True
                    last_sack = now
        if base >= total_pkts:
            break

        # 2. 选择性重传（>= 25 ms 缺口 / >= 40 ms RTO）
        rto = (nxt > base) and ((now - last_sack) >= 0.040)
        if got_sack or rto:
            lim = min(nxt, base + WIN)
            sent_rtx = 0
            for seq in range(base, lim):
                d = seq - base
                if (mask[d >> 5] & (1 << (d & 31))) == 0:
                    age = now - tx_ts[seq]
                    if (not rto and age >= 0.025) or (rto and age >= 0.040):
                        off = seq * PAY_SZ
                        chunk = data[off : off + PAY_SZ]
                        try:
                            sock.sendto(struct.pack("<III", xfer_id, seq, len(chunk)) + bytes(chunk), dst)
                        except BlockingIOError:
                            break
                        tx_ts[seq] = now
                        rtx_cnt += 1
                        sent_rtx += 1
                        if sent_rtx >= 32:
                            break
            if sent_rtx > 0:
                pace_mbps = max(48.0, pace_mbps * 0.85)  # 遇重传主动降速止损
                last_adj = now
            if rto:
                last_sack = now

        # 3. 令牌桶平滑发送新包（无丢包每 150 ms 提速 8 Mbps，封顶 120 Mbps）
        if now - last_adj >= 0.150:
            pace_mbps = min(120.0, pace_mbps + 8.0)
            last_adj = now
        dt = now - last_t
        last_t = now
        tokens = min(tokens + dt * (pace_mbps * 125_000.0), 48.0 * 1472.0)

        wend = min(total_pkts, base + WIN)
        sent = 0
        while nxt < wend and tokens >= 1472.0 and sent < 32:
            off = nxt * PAY_SZ
            chunk = data[off : off + PAY_SZ]
            try:
                sock.sendto(struct.pack("<III", xfer_id, nxt, len(chunk)) + bytes(chunk), dst)
            except BlockingIOError:
                break
            tx_ts[nxt] = now
            nxt += 1
            tokens -= 1472.0
            sent += 1
        if not got_sack and sent == 0:
            time.sleep(0.0005)
    return rtx_cnt
```

PC 侧从相机下载（`Camera → PC`）时，相机端硬件自然限速在 SDIO 出口，PC 端只需设置 `SO_RCVBUF = 4 MiB`、循环非阻塞 `recvfrom` 写入 `bytearray(total_len)` 对应偏移 `seq * 1460`，并按 **每 64 包或 6 ms 发 1 帧 SACK，收齐连发 3 帧 SACK** 即可跑满 `~8.5 MiB/s`。调速与 SACK 窗口循环算法可参考 [tools/wifi_bench.py](../../tools/wifi_bench.py) 中的 `run_budp_upload` / `run_budp_download`（注意：`wifi_bench.py` 走的是专用基准测试 8 B 头 / 1464 B 载荷 / 40 B SACK 无 `xfer_id` 格式，对接生产 `S5NetSvc v3` BUDP 时须按上文 12 B 头 / 1460 B 载荷 / 44 B SACK 携带 `xfer_id`）。

---

## 六、常见陷阱与排查清单

1. **未切高速模式导致速度仅 ~3～4 MiB/s**：BUDP 在「原厂」模式下也可正常 100% 无损工作，但受限于 `24.75 MHz` SDIO 与 Fast PS；传输大块文件前可通过菜单或 `S5_NET_WIFI_MODE_PERF` 开启「高速(耗电)」，传完后可切回「原厂」省电。
2. **返回 `S5_NET_ERR_INVAL (-2)`**：检查 `len` 是否在 `1..1,048,576`、`phys_addr` 是否满足 32 B（TX）/ 64 B（RX）对齐、是否误传栈地址或受保护地址（`20_osdover` / 固件代码区）。
3. **返回 `S5_NET_ERR_BUSY (-7)`**：单个 `budp_id` 同时仅支持 1 笔在途 TX 或 RX；必须等待上一笔 `TX_DONE`/`RX_DONE` 回调到达后再提交下一笔，或打开第 2 个 `budp_id`。
4. **块间串包**：连续传输多块时未递增 `xfer.token`（`xfer_id`），会导致前一块迟到重传包命中当前块；务必使用单调递增的 32 位非零 `token`。
5. **插件卸载与资源清理**：插件卸载（`plugin_deinit`）时应主动调用 `api->net_budp_close(bid)` 释放 CPU3 1 MiB 暂存页；即使未显式关闭，Core `s5_net_release_owner()` 也会按 `owner_slot` 自动关闭并回收。
6. **热稳定性与耗电**：高速模式关闭了 STA 802.11 省电并将 SDIO0 提至 49.5 MHz，长时间满载无线传输会增加 MT6630 发热与电池消耗，建议仅在高速传输会话期间启用。
