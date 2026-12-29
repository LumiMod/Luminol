# Luminol DC-S5 (MC801 V2.9) 跨核 Wi-Fi / 蓝牙（`s5_net` + `s5_bt`）与轻量级网络调试插件技术与安全白皮书

> **适用机型与基线**：Panasonic Lumix DC-S5（`MC801` / `V2.9`），统一对外底座 `out/S5___V29_DEVKIT_NET.bin`（基于内部中间产物 `build/S5___V29_DEVKIT_BASE.bin` 向 `[30] rootfs1` 注入纯 Stage-1 加载器 `/usr/pvc/bin/s5ldr` + `/etc/init.d/S99-s5ldr`；业务侧 `s5netd` + `s5_sae.ko` 打包进 `A:\S5_DK.BIN` 尾部 `S5BD` 统一容器，由 `s5_cpu3` 按需热加载至 CPU3；`S5_NET_SHM_VERSION = 2`，含 TCP 12 槽 / UDP 6 槽 / Plan A+B 零拷贝 / Wi-Fi STA & 5 GHz AP / 蓝牙 HCI / Core 内置 Wire v2.0 SSH）。  
> **安全定位声明（Wire v2.0 明文调试协议）**：独立无线调试插件 `netssh.s5p`（[`plugins/netssh.c`](../../plugins/netssh.c)）采用极简帧化明文 TCP 协议 **S5Wire v2.0**（非 SSH-2.0，不含加密传输层，零密码学膨胀），**仅限相机独立热点或受信局域网内的开发者高速远程调试使用**（通过配套工具 [tools/s5_ssh_dev.py](../../tools/s5_ssh_dev.py) 连接）。  
> **验证等级标注**：本文所有硬件地址、内核机制、协议行为均显式标注证据等级——`[反汇编]`（基于原厂 V2.9 固件/驱动静态反汇编实证）、`[QEMU]`（Cortex-A7 QEMU 端到端实测）、`[Host]`（宿主机原生单测实测）、`[实机验证]`（已在真实 DC-S5 机身完成验证）。

---

## 一、设计背景与核心目标

Panasonic Lumix DC-S5 采用非对称 **3+1 核 ARMv7-A Cortex-A7 (`panasonic,pvc03v`)** 架构 `[反汇编]`：
- **CPU0～CPU2**：运行松下原生 μITRON RTOS（`03_program.bin`），独占双 SD 卡槽、硬件复位控制器、ISP、按键与 OpenVG 控制中心（Luminol UI），但**没有 Wi-Fi 驱动与 TCP/IP 协议栈**。
- **CPU3（`MPIDR=3`）**：独立运行 **ARM Linux 3.18.18 SMP**（`29_zimage.bin` + `[30] rootfs1` 3 MiB + `[31] rootfs2` 10 MiB LZO SquashFS 4.0），独占 **MT6630 Wi-Fi/BT (`wlan_gen3.ko`)** 与完整 Linux TCP/IP 栈（`vmlinux` 内置 `ip_tables` `0xC0465090` 且 `rootfs2` 含 40+ `ipt_*/xt_*/nf_*` 模块，因默认表策略为空 `ACCEPT` 故直接放行流量），但**无法直接访问 RTOS 独占的 SD 卡与机身控制逻辑**。

为此，本方案确立了四项硬约束：
1. **一次性超薄底包 + SD 卡热插拔业务**：向 `[30] rootfs1` 仅一次性注入 **2 个极简 Stage-1 文件**（`/usr/pvc/bin/s5ldr` 零 glibc 静态加载器 + `/etc/init.d/S99-s5ldr` 启动脚本），0 个原厂文件被修改；所有 CPU3 网络守护进程（`s5netd`、`s5_sae.ko`）与 RTOS 业务（Core 内置 Wi-Fi/SSH + `A:\MODS\*.s5p` 插件）均驻留 SD 卡（`S5_DK.BIN` 尾部 `S5BD` 容器 + `MODS`），无需重刷固件即可热更新。
2. **显式关闭时严格零开销**：网络层默认关闭；关闭状态下 RTOS 侧零 ICC 通信、零共享内存访问，CPU3 Linux 侧 `s5ldr` 阻塞睡眠在内核 `read(/dev/icc2)`，0% CPU、0 个打开的 socket、0 个 `/dev/mem` 映射，按需退出 `s5netd` 并卸载 `s5_sae.ko`。
3. **极简轻量 Wire v2.0 远程调试服务（Core 内置）**：采用无膨胀的二进制帧协议（`AUTH` / `EXEC` / `DATA` / `EXIT` / `ERR`）与 `s5_ssh_dev.py` 命令行前端，支持免拔卡文件收发、热加载/卸载插件、`hotrun`、动态函数追踪、内存快照差分与安全冷重启，专为受控 AP / 受信局域网开发者调试设计。
4. **通用网络与蓝牙底座复用**：`s5_net` + `s5_bt` 作为 `S5CoreApi` 一等公民暴露事件驱动 TCP/UDP/零拷贝/蓝牙/独立 AP 接口，支撑 Core 内置 Wi-Fi/SSH、`lumixlab.s5p`（含独立 TLS 1.2 + HTTPS + BLE GATT 服务器）及未来任意插件共享复用。

---

## 二、系统架构与实现详解

### 2.1 跨核全景数据流

```mermaid
flowchart LR
    PC["PC / 开发者终端<br/>python3 tools/s5_ssh_dev.py<br/>(S5Wire v2.0 明文调试)"] <-->|"Wi-Fi TCP/IP<br/>(原厂 Wi-Fi 或独立 ap0)"| LNX

    subgraph C3["CPU3 — ARM Linux 3.18.18 (47 MiB RAM)"]
        LNX["Linux TCP/IP 栈<br/>(wlan0 / ap0 / p2p0)"] <-->|"poll() + MSG_NOSIGNAL<br/>RX/TX 双端背压 + 零拷贝"| S5NETD["Stage-2 s5netd (S5BD 按需热加载)<br/>~60 KiB 零 glibc 静态 ELF<br/>通过 /dev/icc3 (0xC003) 通信"]
        LDR["/usr/pvc/bin/s5ldr (Stage-1 常驻)<br/>~8 KiB 零 glibc 加载器<br/>空闲阻塞在 read(/dev/icc2)"] -->|"按需 /dev/mem 校验 CRC32 & exec"| S5NETD
        URAND["/dev/urandom"] -->|"开启时注入 32B 硬件熵"| S5NETD
        SAE["s5_sae.ko (S5BD 按需 insmod)<br/>WPA3-SAE + /proc/s5_dma"] <--> S5NETD
    end

    LDR <-->|"热加载控制: /dev/icc2 (0xC002, SGI14)<br/>原厂未使用通道"| ICC["cpu_iccdrv.ko<br/>0x80121000"]
    S5NETD <-->|"数据门铃: /dev/icc3 (0xC003)<br/>原厂未使用通道"| ICC
    S5NETD <-->|"数据面: /dev/mem (O_SYNC 非缓存)<br/>384 KiB 共享窗口 @ 0x87A00000"| SHM["0x87A00000..0x87A5FFFF<br/>4K 头 + 4K 暂存 + 56K TX + 64K RX + 256K 零拷贝池"]

    subgraph C0["CPU0~2 — μITRON RTOS (S5_DK.BIN + .s5p)"]
        ICC <-->|"0x068DA728 s5_fw_icc_write"| S5NET["sdk/src/s5_net.c<br/>通用跨核网络/蓝牙层 (S5CoreApi)"]
        SHM <-->|"0x00011C02 非缓存直访 + dmb sy"| S5NET
        S5NET <-->|"事件回调: ACCEPT / DATA / CLOSED / TICK"| SSH["netssh.s5p 插件<br/>S5Wire v2.0 明文调试 + hwwp"]
        S5NET <-->|"TCP/UDP/BLE/AP/Plan-B 零拷贝"| LAB["mods/lumixlab.s5p 等插件<br/>(TLS 1.2 + HTTPS + BLE GATT)"]
        SSH -->|"流式 FAT32 8.3 DMA API"| SD["A:\ / B:\ SD 卡"]
        SSH -->|"KV 落盘 -> 停网 -> 清 0x70029CF4"| REB["0x06878F74 硬件冷重启"]
    end
```

### 2.2 关键硬件逆向实证（实现前提）

| 子系统 | 逆向实证结果 | 验证等级 |
| :--- | :--- | :---: |
| **ICC 跨核通道冲突检查** | 遍历 `[30] rootfs1` 与 `[31] rootfs2` 全部二进制，仅 `/usr/pvc/bin/nwa` 链接 `libicc.so` 且仅在 `0x120CC` 打开 `0xC001`（`/dev/icc1`）；RTOS 侧 `03_program.bin` 唯一调用点 `0x068D8C14` 亦仅使用 `0xC001`，而底层分发 `0x064ABE78` 允许全部 `0xC001..0xC00F`。因此 **`0xC002`（`/dev/icc2`，设备节点 `c 123,2`）为完全空闲的合法通道**。 | `[反汇编]` |
| **`cpu_iccdrv.ko` 驱动语义** | 反汇编确认：`iccdrv_open` (`0x1470`) 将次设备号 2 映射到 `0xC002`；`iccdrv_ioctl` (`0x16B4`) 命令 `0x5C01` 设置读超时（`-1` 永久阻塞、`0` 非阻塞）；`iccdrv_read_wait` (`0x1AF8`) 使用 `prepare_to_wait_event + schedule()` 实现 0% CPU 真睡眠；`iccdrv_poll` (`0x18AC`) 完整实现 `poll_wait` 返回 `POLLIN`；`icc_core_read` (`0x1370`) 剥离 12 B 内部头，直接向用户态返回精确 16 B `S5NetIccDoorbell`。 | `[反汇编]` |
| **Linux `/dev/mem` 权限** | 解压 `29_zimage.bin`（`vmlinux` 4,851,232 B）确认 `CONFIG_STRICT_DEVMEM` 未开启（无 `devmem_is_allowed`，存在 `phys_mem_access_prot`），`O_RDWR | O_SYNC` 可直接以 `pgprot_noncached` 映射物理地址 `0x87A00000`。 | `[反汇编]` |
| **RTOS MMU 非缓存别名与空洞安全性** | `02_loader3.bin`（`0x04B0..0x10CC`）将 `0x80000000..0xFFFFFFFF` 映射为 `0x00011C02`（Normal Inner/Outer Non-Cacheable Shareable），与 Linux `O_SYNC` 非缓存属性严格匹配。`07_postboot3.bin` 有效载荷止于 `0x079F78E7`，且其加载函数 `0x06549440` 全固件仅有开机阶段单一调用点 `0x06549032`（**运行期绝不重载**），`0x87A00000..0x87A5FFFF`（384 KiB）位于 `high_tramp_pool`（`0x879F7900..0x879FB8FF`）之后的纯净全 `0xFF` 空洞。 | `[反汇编]` |
| **RTOS 关键符号地址** | `s5_fw_icc_write` @ `0x068DA728`（Thumb-2 4 参 → `0x064ABE78`）、`s5_fw_icc_reg_cb` @ `0x068DA7B0`（Thumb-2 2 参 → `0x064A8D74`）、`s5_fw_hw_reboot` @ `0x06878F74`（写 `0x7C0151F0..5200` 复位控制器）；`02_loader3.bin` `0x01F0..0x020C` 实证清零片上 SRAM `0x70029CF4 = 0` 可强制从 NAND 全冷启。 | `[反汇编]` |

### 2.3 四层代码实现拆解

#### 1. 共享协议 ABI：[sdk/include/s5_net_abi.h](../../sdk/include/s5_net_abi.h)
- **384 KiB 共享内存布局（`0x87A00000..0x87A5FFFF`）**：
  - `+0x00000..0x00FFF`（4 KiB）：`S5NetShmHdr` 控制块（魔数 `"S5NT"`、版本 `2`、使能/就绪标志、Wi-Fi 接口名与 IPv4、SPSC 双环读写指针、Plan A 零拷贝槽位所有权表、分离的 `rtos_drops`/`linux_drops` 诊断计数、32 B Linux `/dev/urandom` 熵槽 `entropy[32]`）。
  - `+0x01000..0x01FFF`（4 KiB）：RTOS `s5_net_poll()` 接收帧暂存区（置于共享内存内，**为紧张的 `S5_DK.BIN` 256 KiB 预算净省 4 KiB `.bss`**）。
  - `+0x02000..0x0FFFF`（56 KiB）：RTOS → Linux 单生产者单消费者（SPSC）TX 环形缓冲。
  - `+0x10000..0x1FFFF`（64 KiB）：Linux → RTOS 单生产者单消费者（SPSC）RX 环形缓冲。
  - `+0x20000..0x3FFFF`（128 KiB）：Plan A TX 零拷贝池（`64 × 2048 B`）。
  - `+0x40000..0x5FFFF`（128 KiB）：Plan A RX 零拷贝池（`64 × 2048 B`）。
- **连接 ID 所有权硬分区（防跨核脑裂）**：
  - 入站连接（CPU3 Linux `accept` 分配）：固定使用 `0..7`（`S5_NET_INBOUND_MAX = 8`）。
  - 出站连接（CPU0 RTOS `s5_net_tcp_connect` 分配）：固定使用 `8..11`（`S5_NET_OUTBOUND_BASE = 8`，`S5_NET_MAX_CONNS = 12`）。

#### 2. CPU3 Linux 零 glibc 桥接守护进程与内核辅助：[linux/arm_nolibc.h](../../linux/arm_nolibc.h)、[linux/s5ldr.c](../../linux/s5ldr.c)、[linux/s5netd.c](../../linux/s5netd.c)、[linux/s5netd_bt.h](../../linux/s5netd_bt.h)、[linux/s5netd_wifi.h](../../linux/s5netd_wifi.h)、[linux/s5_sae.c](../../linux/s5_sae.c)、[linux/S99-s5ldr](../../linux/S99-s5ldr)
- **零 glibc 静态编译**：直接使用工作区 `arm-none-eabi-gcc -mcpu=cortex-a7+nofp -marm -mfloat-abi=soft -mno-unaligned-access -nostdlib -static`，通过 `svc #0` 内联封装 Linux 3.18 ARM EABI 系统调用（所有 FD 均启用 `O_CLOEXEC`/`SOCK_CLOEXEC`/`FD_CLOEXEC`，`bt_run_helper()`/`c3sh` 子进程 `execve` 前显式关闭 FD `3..63`，防止 `/dev/mem`、`/dev/stpbt`、`/proc/s5_dma`、`/dev/icc2`、`/dev/icc3` 句柄泄漏给 `hostapd`/`dhcpd`），产出约 **8 KiB** Stage-1 加载器 `s5ldr`（驻留 `rootfs1`，启动时向 `0x879FFFFC` 写入魔数 `"C3LD"` 供 RTOS 自动探测底包能力）与约 **60 KiB** Stage-2 `s5netd`（打包在 `S5_DK.BIN` 尾部 `S5BD` 容器，按需热加载，0 VFP/NEON 指令、0 Thumb 指令）。
- **状态机生命周期**：
  - **休眠态（默认）**：`s5ldr` 以 `ioctl(icc_fd, 0x5C01, -1)` 设置阻塞读 → 阻塞睡眠在 `read(/dev/icc2, &db, 16)`；不运行 `s5netd`，不打开 `/dev/mem`，不创建任何 socket，不加载 `s5_sae.ko`。
  - **激活态**：RTOS `s5_cpu3` 经 `/dev/icc2`（`0xC002`）唤醒 `s5ldr` 校验 CRC32 并热启动 `s5netd`；`s5netd` 打开 `/dev/icc3`（`0xC003`）收到 `S5_NET_ICC_ENABLE` 且校验 `shm_phys == 0x87A00000 && shm_size == 0x60000` 后，映射 `/dev/mem (O_RDWR | O_SYNC)`，切换 `icc_fd` 为 `timeout=0` 非阻塞，读取 32 B `/dev/urandom` 写入 `hdr->entropy`，置 `hdr->linux_ready = 1`，进入单线程 `poll()` 循环（含 `SIGTERM` 优雅退出处理）。
  - **双端背压与抗异常**：
    - 发送使用 `sys_send(..., MSG_NOSIGNAL)`，杜绝对端突断触发 `SIGPIPE` 杀进程。
    - 接收侧为控制帧预留 4 KiB RX 环裕量；当 RX 环空闲不足时自动摘除对应连接 `POLLIN`，交由 Linux 内核 TCP 滑动窗口自然限速，**杜绝大文件上传丢字节**。
    - 发送侧通过 `shm_peek_tx_hdr()` + `tx_head_blocked()` 按队头连接精准背压，并严格防止 `SEND_DATA`/`ZC_TX` 与在途 `SEND_PHYS` 交错；同时在 `c->connecting` 期间不提前冲刷缓冲。
    - 严格按 `POLLOUT`（含 `SO_ERROR` 校验）→ `POLLIN` → `POLLERR|POLLHUP` 顺序处理，确保对端发完尾包即 `FIN` 时不丢尾部字节。
  - **退出态与原厂 Wi-Fi 共存**：收到 `S5_NET_ICC_DISABLE` 或 `hdr->rtos_enabled == 0` 时，`s5netd` 关闭所有监听与连接 socket，仅停止自身拉起的独立 AP/STA/BLE，卸载 `s5_sae.ko` 回收内核补丁与 DMA 缓冲，清 `linux_ready = 0`，`munmap` 并关闭 `/dev/mem` 后优雅退出，由 `s5ldr` 回收子进程并回到 `read(/dev/icc2)` 0% CPU 休眠。**特别地，当用户开启原厂 Wi-Fi 并退出菜单时，`s5_sae.ko` 完整恢复 `wlan_gen3.ko` 补丁点与 `wiphy->features`（经 `g_active_hooks` 引用计数安全排空），避免 MT6630 WMT 状态冲突或原厂卸载死机 `[实机验证]`**。
- **底包自动化构建：[tools/build_net_firmware.py](../../tools/build_net_firmware.py)**：
  - 通过 `unsquashfs` / `mksquashfs -comp lzo -b 131072 -noI -no-xattrs` 解包并重打包 `[30] rootfs1`（剩余充足空闲空间，尾部全 `0xFF` 填充），随后在临时审计目录执行全量 `unsquashfs -ll` 逐行对比门禁，硬断言**仅新增 `/usr/pvc/bin/s5ldr` 与 `/etc/init.d/S99-s5ldr` 这 2 个 Stage-1 文件、0 个原有文件/权限/符号链接/`/dev/*` 节点被改写**，最后调用 `pack_from_safe_updater.mjs --rootfs1` 触发 `safe-updater --strict --allow-partition rootfs1` 并原子发布 `out/S5___V29_DEVKIT_NET.bin`。
  - **Stage-2 资产统一热更新（`S5BD` 容器）**：`s5netd`（~60 KiB）与 `s5_sae.ko`（~32 KiB）打包在 `out/S5_DK.BIN` 尾部 `S5BD` 容器中，由 RTOS `s5_cpu3` 通过 `/dev/icc2`（`0xC002`）唤醒 `s5ldr` 校验 CRC32 后按需热加载运行，无需再刷写 NAND 底包；独立 AP 运行时复用原厂 `/usr/pvc/bin/hostapd`。

#### 3. RTOS 核心运行时扩展：[sdk/src/s5_net.c](../../sdk/src/s5_net.c)、[sdk/src/s5_sdk_core.c](../../sdk/src/s5_sdk_core.c)、[core/core_main.c](../../core/core_main.c)
- **`s5_net.c`**：
  - `s5_net_poll()` 挂入 `s5_ui_on_poll_tick()`（单次 UI 心跳仅轮询一次，并带 `poll_busy` 原子防重入守卫），关闭时首行 `if (!s_net.enabled) return 0;` 立即返回；支持多插件 `enable_refcnt` 引用计数、`s5_net_prepare_shutdown()` 与 `s5_net_release_owner()` 按槽自动回收。
  - **底包自动探测与休眠自愈**：`s5_net_set_enabled()` 检测 `0x879FFFFC == "C3LD"`（并主动拒绝仅含旧版 `"LXNT"` 而无 `"C3LD"` 的过时底包），在纯 `DEVKIT_BASE` 固件上自动熔断返回 `S5_NET_ERR_NO_DAEMON (-8)`；并识别 `dram_sleep` 后残留的 `linux_ready == 1` 且 `linux_ticks` 冻结状态自动重同步。
  - **RTOS 侧 MT6630 硬件电源轨与 SDIO0 Pinmux 控制**：复现 `09_postboot5` `vWlanModuleInit (0x07F57520)`，经 `s5_fw_pmic_gpio_set (0x06549C14)` 与 `s5_fw_wlan_pwr_rail (0x06745B84)` 控电复位（50 ms / 155 ms 延时），配置 SDIO0 引脚复用（`0x7C30A610 &= ~0x7F`、`0x7C30AB44/48 = 0x00130700`），并尊重原厂 `netmw_init_net_module` 共存引用计数位图 **`0x0C11BC5C`**。
  - 开启时先对低 VA 缓存别名 `0x07A00000..0x07A5FFFF` 执行防御性 `s5_dcache_clean_inv()`，再按 `tx_cap/rx_cap/version -> dmb -> magic/rtos_enabled -> dmb` 顺序发布共享头，随后经 `s5_cpu3` 唤醒 `s5ldr` 并向 `/dev/icc3` 发 `S5_NET_ICC_ENABLE`。关闭时先清 `s_net.enabled = 0`，发送 `S5_NET_ICC_DISABLE` 并有界等待 `linux_ready == 0`。
  - **冷启动抗竞态**：若开机时 CPU3 尚未完成 `modprobe cpu_iccdrv`，`s5_net_poll()` 延迟等待 `"C3LD"` 就绪后再拉起 Stage-2 并每 ~1s 重发 `S5_NET_ICC_ENABLE` 直到 `hdr->linux_ready == 1`。
  - **门铃聚合与整包原子发送**：仅在 TX 环由空变非空时向 `/dev/icc3`（`0xC003`）发 `S5_NET_ICC_KICK`，避免高频触发 ICC 队列阻塞；`s5_net_tcp_send()` 预先校验完整发送所需 TX 环余量（防 `len >= cap` 回绕）并插入 `dmb sy`，不足时直接返回 `S5_NET_ERR_FULL`。
- **流式 FAT32 8.3 文件 API（`s5_sdk_core.c`）**：
  - `s5_file_validate_83()` 严格强制总长 `< 64`、大写盘符 `A:\` 或 `B:\`、仅反斜杠 `\`、目录无扩展名、主名 `1..8`、扩展名 `1..3`（拒绝尾点如 `A:\FOO.`、拒绝 `..`/`.`/非 ASCII）。
  - `s5_file_open/read/write/close` 严格遵守 `AGENTS.md` 铁律：只读强制 `mode = 0x0001`、写打开强制 `s5_fw_fs_seek(fd, 0, 1)`、静态 64B 对齐 DMA 缓冲 + 读写前后 `s5_dcache_clean_inv`/`s5_dcache_clean`、I/O 错误经 `s5_file_stream_read_ex` 返回 `S5_ERR_IO` 不伪装为正常 EOF。
- **安全冷重启与有序关机（`core/core_main.c`）**：
  - 关机与重启统一遵循反向依赖顺序：`s5_net_prepare_shutdown()` → `s5_sched_shutdown()` → `s5_devlink_shutdown()` → `s5_ui_shutdown()` → `s5_plugin_deinit_all()` → `s5_service_shutdown()` → `s5_net_shutdown()` → `s5_cpu3_shutdown()` → `s5_key_shutdown()` → `s5_photo_shutdown()` → `s5_hook_remove_all()` → `s5_kv_shutdown()` → `s5_log_shutdown()` → `s5_heap_shutdown()`（冷重启入口在 `s5_net_prepare_shutdown()` 前先执行 `s5_ui_flush_pre_poweroff()` + `s5_kv_flush_pre_poweroff()`），确保回调、Wi-Fi/SSH 状态与共享内存有序静默退出。
  - `core_cold_reboot()` 具备 `s_powering_off` 重入防线，清零片上 SRAM `0x70029CF4 = 0; dsb sy;` 后调用 `s5_fw_hw_reboot()`（`0x06878F74`）。

#### 4. 轻量级 S5Wire v2.0 远程调试协议与扩展指令引擎（`netssh.s5p`）：[netssh.c](../../plugins/netssh.c)、[s5_ssh_proto.h](../../plugins/netssh_inc/s5_ssh_proto.h)、[s5_ssh_cmds.h](../../plugins/netssh_inc/s5_ssh_cmds.h)、[s5_ssh_debug.h](../../plugins/netssh_inc/s5_ssh_debug.h)、[s5_ssh_hwwp.h](../../plugins/netssh_inc/s5_ssh_hwwp.h)
- **极简帧化明文协议（S5Wire v2.0，无加密层）**：
  - 8 字节二进制帧头 `<HBBI`：`[2B LE magic 0x3553][1B type][1B flags][4B LE len][payload]`（单帧载荷上限 `4,088 B`），支持 `S5_FRM_AUTH (0x01)`、`S5_FRM_EXEC (0x02)`、`S5_FRM_DATA (0x03)`、`S5_FRM_STDERR (0x04)`、`S5_FRM_EOF (0x05)`、`S5_FRM_EXIT (0x06)`、`S5_FRM_ERR (0x07)`。
  - **认证与全局跨会话退避防爆破**：口令校验使用恒定时间 `ssh_ct_eq()`；`auth_fails` 与 `auth_lockout_until_ms`（基于 RTOS 1 ms 单调时钟 `0x08AB6394`）驻留在全局 `SshServer` 结构体上，跨连接累积计数（连续 5 次失败全服锁定 30s，10 次及以上锁定 120s），连接成功认证即清零；`A:\SSH.CFG`（缺失时自动回退 `B:\SSH.CFG`）支持 512 B 注释/配置读取；支持未认证握手 5s / 空闲 300s 自动超时，并在会话中断/插件卸载时清理 `cmd_mode` 防止误触发挂起重启。
  - 严格限定在相机独立热点或受信局域网内使用，搭配 PC 端 CLI [tools/s5_ssh_dev.py](../../tools/s5_ssh_dev.py) 完成全部交互。
- **可扩展相机调试指令集（`s5_ssh_cmds.h` / `s5_ssh_debug.h` / `s5_ssh_hwwp.h` / `s5_ssh_bench.h` / `s5_ssh_hotrun.h`，随 `netssh.s5p` 插件按需加载，0 B 占用 Core 与 NAND 底包）**：
  - **系统、网络与文件**：`status`、`reboot`、`get_file`、`send_file`、`rm`（严格 8.3 删除 SD 文件）、`stat`（检查文件/目录及 64-bit 大小）、`crc32`（流式计算 SD 文件 CRC32 + 精确字节数）、`udp_echo <port|off|status>`（Plan A 零拷贝 UDP 回显压测）、`bench <on|off|status>`（启停内置于 `netssh.s5p` 的 `:2224` Wi-Fi 吞吐基准服务，已从 Core `s5_wifi_ui.c` 迁出，支持 Plan B `SEND_PHYS` / Plan A 零拷贝 TX/RX 与 PING）。
  - **零重启热运行与在线模块管理（`s5_ssh_hotrun.h` + `S5SysSvc v3` + `S5NetSvc v2`）**：
    - `c3_sh <cmd>`（别名 `c3`）：经 `S5_NET_MSG_C3_EXEC_REQ/ABORT/OUT/DONE`（`0x0032/0x0033/0x8032/0x8033`）在 CPU3 Linux `s5netd` 上单槽执行 `/bin/bash -c`（15 s 超时自动 `SIGKILL` 返回 `124`，全 FD `O_CLOEXEC` + `execve` 前关闭 `3..63`），实时流式回传 stdout/stderr 与退出码。
    - `mod_list` / `mod_unload <name>` / `mod_reload <name>` / `mod_push <name>`：基于 `S5SysSvc v3`（`plugin_hot_load / plugin_unload / plugin_get_ledger`）零重启热管理任意 RTOS `.s5p` 插件（推迟至 `s5_net_poll()` 外部执行避免 `poll_busy` 自等）。
    - `hotrun [arg]`：接收带 `S5_PLG_HDR_FLAG_HOTRUN (1u << 0)` 标志的 `S5P3` 片段，调用 `s5_plugin_hot_run()` 在插件 RWX 竞技场内一次性执行 `s5_hotrun_main(S5HotRunCtx *ctx)`，回传输出与返回值后立即回收挂钩/UI/调度器、等待静默、清零、同步四核 I-Cache 并释放竞技场（0 SD 写入、与常规插件严格互斥）。
  - **相机参数与控制**：`cam_info`（固件 BCD、RTOS 运行时间、RTC 时钟、照片格调 28 项真表、实时 LUT 槽位/LCD/HDMI 辅助、系统频率、驱动拨盘 ADC、语言、更新菜单门控、电池/手柄/AC 10-bit 原始 SAR ADC、快门计数、镜头强刷/高容标志与 SD 卡容量/速度模式）、`cam_set`（实时调整 `photo_style / lut_slot / va_lcd / va_hdmi / sys_freq`）、`toast`（在相机 LCD 弹出提示条）、`ui`（查询/打开/关闭 Luminol 控制中心）、`beep`（触发原生 0..27 提示音）、`kv_flush`（立刻同步落盘单文件 KV 存储）。
  - **内存读取与红线保护热补丁**：`mem_read`（别名 `hexdump`，1..4096 B 十六进制+ASCII 转储，地址上限安全封顶至 `0xFFFE0000`）、`peek`（8/16/32 位对齐单值读取）、`mem_dump`（1 B..1 MiB 原始二进制流式导出）、`patch` / `poke`（支持 1..64 B 写入，强制经由 **68 区间 Safe-Updater/Ch4 硬件红线防火墙**，同时规范化 High-VA `0x80..0xBF` 别名防绕过，并硬拦截 Luminol 核心/插件竞技场 / BootEnv / BootGuard / 全部 PB3 洞区（含跳板、CPU3 加载器、活体 `s5_net` SHM 与 PB3 堆） / `20_osdover`；写入前自动备份原字节至 32 槽回滚表，写后自动维护原子代码写入 + `dcache_clean` + High-VA 低别名 `dcache_clean_inv` + 代码区含 `09_postboot5` `icache_sync_smp`）、`patch_list`、`patch_undo <id|all>`（逆序原子恢复并同步缓存）。
  - **动态探针与安全 RPC**：`trace_add` / `call` 严格限制在核验固件代码区间（`0x06280000..0x079F78FF` 与 `0x87707000..0x879F78FF`），禁止调用 Arena 2（`0x070DD000..0x07267000`）/ BootEnv / DevKit / SHM / 堆 / 红线地址；探针计数与序号均采用原子递增。
  - **日志诊断（受全局「调试日志」开关管控）**：`log`（别名 `dmesg`，自动识别回绕并按时间顺序输出 `0x07202040` 4 KiB 暖启持久环形日志，支持 `[tail_bytes]`）、`log_clear`、`log_file [dk]`（读取单一统一 SD 诊断日志 `A:\S5_DK.LOG`，自动 `A:\ -> B:\` 回退；全局调试日志关闭时 `log`/`log_file`/`log_clear` 统一拒绝并提示开启）。
  - **CPU3 Linux `s5_sae.ko` `printk` 说明**：`linux/s5_sae.c` 内核调试输出仅写入 CPU3 Linux 内存 `dmesg`（不写 SD 卡）；因 `s5_sae.ko` 现已随 `S5_DK.BIN` `S5BD` 容器按需热加载，后续可直接通过 SD 热更新接入 `hdr->debug_log` 联控，无需重刷底包。
- **Luminol 控制中心独立插件「无线调试」（`netssh.s5p`，默认关闭）**：作为按需加载插件（在 `A:\MODS\LIST.TXT` 中启用），提供「调试服务(明文)」（默认 OFF，0 堆/0 监听/0 开销）、「监听端口 (22..9999)」、「连接地址（实时 IP:Port）」、「认证与统计（口令脱敏状态 + 会话/命令计数）」、「相机冷重启（带模态二次确认弹窗）」。关闭再开启服务会自动重载 `A:\SSH.CFG`。

### 2.4 其他插件如何复用 `s5_net` 通用网络层（TCP + UDP / KCP 就绪）

任意 `.s5p` 插件均可直接通过 `S5CoreApi` 复用同一跨核 TCP 与 UDP 数据报栈（**底包已一次性内置 `sendto`/`recvfrom`，未来接入 KCP、低延迟图传、局域网广播发现或 NTP 对时无需再刷固件**）：

- **TCP 接口**：`net_tcp_listen / unlisten / connect / send / close`（最多 12 路并发连接：入站 8 路 + 出站 4 路）
- **UDP 数据报接口（KCP 友好）**：`net_udp_open(local_port, flags, on_event, ctx)`（最多 6 路并发，`local_port=0` 分配临时端口并可通过 `net_udp_get_port()` 查询实际绑定端口，支持 `S5_NET_UDP_FLAG_REUSEADDR | S5_NET_UDP_FLAG_BROADCAST`）、`net_udp_sendto(uid, peer_ip_be, peer_port, data, len)`（单报最高 **4,088 B**，完整覆盖 1,472 B 标准 Wi-Fi MTU 且严格保留数据报边界）、`net_udp_close(uid)`。
- **内置 ~20–50 Hz 驱动节拍**：所有活跃 UDP Socket 在每次 `s5_net_poll()` 自动收到 `S5_NET_EV_TICK` 回调，未来 KCP 插件可直接在该事件中驱动 `ikcp_update(kcp, now_ms)`，无需额外挂钩定时器。

```c
#include "s5_plugin_abi.h"

static const S5CoreApi *s_api = 0;

/* 示例：在 .s5p 插件中基于 s5_net UDP 挂载 KCP 或自定义低延迟协议 */
static void on_udp_ev(void *ctx, int32_t uid, uint32_t ev,
                      uint32_t peer_ip_be, uint16_t peer_port,
                      const uint8_t *data, uint32_t len) {
    (void)ctx;
    if (ev == S5_NET_EV_UDP_RECV) {
        /* 收到完整 UDP 数据报（含对端 IP/端口），可直接喂给 ikcp_input() 或回包 */
        (void)s_api->net_udp_sendto(uid, peer_ip_be, peer_port, data, len);
    } else if (ev == S5_NET_EV_TICK) {
        /* 周期性 ~50Hz 节拍：驱动 ikcp_update(kcp, tick_ms) */
    }
}

/* 开启网络层后打开 UDP 端口（port=0 则使用系统临时端口）： */
if (s_api->net_is_enabled()) {
    int32_t uid = s_api->net_udp_open(2223u,
        S5_NET_UDP_FLAG_REUSEADDR | S5_NET_UDP_FLAG_BROADCAST, on_udp_ev, 0);
    /* 也可使用 TCP：int32_t lid = s_api->net_tcp_listen(8080, 0, on_tcp_ev, 0); */
}
```

---

## 三、安全性与防变砖保证体系

本实现从 **刷机防变砖 → 跨核内存隔离 → 零开销静默 → 密码学与协议抗攻击 → 文件系统与冷重启** 五个维度建立纵深防御：

| 安全维度 | 具体防护机制 | 验证方式与结果 |
| :--- | :--- | :--- |
| **1. 固件刷写与校准零风险** | 仅允许改动 `[03] program`（Stage-1 引导）与 `[30] rootfs1`（仅 `+2` Stage-1 文件：`s5ldr` + `S99-s5ldr`）；其余 **46/48 分区（含全部 23 个不可解锁硬红线分区：bootloader、EEPROM 校准、`usbcharge` MCU、DTB 等）0 字节差异**；`03_program` 全部核心保护区与机内 Safe-To-Flash 硬门禁（`0x070F8000`）完好；校准保活位 `0x00010004` 完整保留。 | `safe-updater --strict --allow-partition rootfs1` → **`SAFE TO FLASH`（FAIL=0, WARN=0）**；全量 48 分区字节比对 + `verify_s5_sae.py --strict` 通过。 |
| **2. Linux 启动链防卡死、内核安全与 FD 隔离** | `S99-s5ldr` 严格 LF 换行、`0755 root:root`，具备防重入保护，在 `S03-modules` 与 `S20urandom` 之后以 `&` 后台拉起并立即 `exit 0`；`stop` 发 `SIGTERM` 优雅清理子进程后兜底 `SIGKILL`；`s5netd` 全部 FD 设 `O_CLOEXEC`/`SOCK_CLOEXEC`/`FD_CLOEXEC`，子进程 `execve` 前清关 `3..63`；`s5_sae.ko` 具备 `ucBssIdx < 5` 边界钳制、`s5_tx_mgmt_hook` 帧长校验/限速、`g_active_hooks` 原子计数与 `rmmod` 安全排空（动态解析 `msleep`）及 `/proc/s5_dma` 边界检验与 `DCCIMVAC + dsb sy`。 | `build_net_firmware.py` 逐文件权限审计 + `verify_s5_sae.py --strict` 通过。 |
| **3. 跨核内存、重入保护与缓存一致性** | 共享区 `0x87A00000..0x87A5FFFF`（384 KiB）与 Linux 47 MiB RAM（`0x80200000..0x830FFFFF`）、`slram0/1`、`cpu_iccdrv/icsm` 完全不重叠；RTOS 经 `0x00011C02` 非缓存映射访问控制面与描述符环、经 Cached Low-VA 访问 Plan A 零拷贝池，Linux 经 `/dev/mem (O_SYNC)` 访问；启用前清低 VA 缓存别名 `0x07A00000..0x07A5FFFF`；双核执行 `dmb sy` 屏障与 `head < cap && tail < cap` 越界防护；`s5_net_poll()` 以 `poll_busy` 原子防重入，`s5_net_set_enabled(0)` 先置 `enabled=0` 再有界等待 `linux_ready==0`，`tx_head_blocked()` 防止 `SEND_PHYS` 与流式包交错。 | `02_loader3` 页表、`07_postboot3` 单次加载逻辑与 `28_dtb.bin` 反汇编验证 + QEMU 全链路验证。 |
| **4. 显式关闭严格零开销** | 默认 `net_en = 0`。关闭时 `s5_net_poll()` 首分支立即返回，0 次 ICC 写入、0 次 `0x87A00000` 读写；Linux 侧仅 Stage-1 `s5ldr` 阻塞睡眠在内核 `read(/dev/icc2)`，0% CPU、`s5netd` 已退出、0 socket、0 `/dev/mem`，且卸载 `s5_sae.ko` 回收内核补丁与 1 MiB DMA 缓冲。 | QEMU Test 1 实证：多轮轮询 **0 次 ICC 门铃**、`0x87A00000` `0xA5` 哨兵字节 100% 未触碰。 |
| **5. 协议内存安全与抗远程溢出** | 帧头长度严格上界拦截（`S5_FRM_EXEC` 拒绝 `len >= 1024` 且缓冲置于堆上 `SshServer.exec_cmd_buf` 零栈占用，单帧上限校验），`cmd_next_tok()` 拒绝超长 token 静默截断，`mod_push`（`<= 256 KiB`）/ `hotrun`（`<= 64 KiB`）受堆上限与 `FLAG_HOTRUN` 互斥门控，内存读取地址封顶 `0xFFFE0000`，`trace_add`/`call` 仅放行核验代码区间并叠加 `s5_addr_is_protected()` High-VA 规范化检查。 | Host 单测 + QEMU `test_netssh_qemu.py` 回归验证通过。 |
| **6. 认证抗爆破与诚实安全边界** | ① S5Wire v2.0 明确声明为 **AP/受信局域网明文调试协议**（UI 标注「调试服务(明文)」），不提供公网加密保障；② 口令校验采用恒定时间 `ssh_ct_eq()`；③ `SshServer` 全局跨会话失败退避熔断（5 次失败全服锁定 30s，10+ 次锁定 120s）；④ 未认证握手 5s / 空闲 300s 自动超时防单会话死锁；⑤ `A:\SSH.CFG` 逐行解析忽略注释，UI 仅显示「默认口令/自定义口令」不泄露明文；关闭重启服务即自动重载口令。 | QEMU 端到端认证与退避锁定验证通过。 |
| **7. FAT32 8.3 与编译期二进制门禁** | `s5_file_validate_83()` 强制总长 `< 64`、大写 `A:\`/`B:\`、仅 `\`、无尾点、无路径穿越、严格 `base<=8 / ext<=3`；`build_devkit.py` 解析 ARM ELF 属性与 `$t/$a/$d` 映射符号精确审计 SoftFP-ABI（Stage-1 Loader 强检 Zero-FPU）与 Zero-ARM-BLX；`S5_DK.BIN` 与 `.s5p` 最大单函数栈深严格低于 `1024 B`。 | Gate 1～5 全部通过；QEMU Test 4 实测非法路径 `rc=1` 拦截。 |

---

## 四、构建、安全门禁与实机启用

### 4.1 产物构建与自动化门禁

| 产物 | 关键指标 | 构建与门禁命令 |
| :--- | :--- | :--- |
| `out/S5___V29_DEVKIT_NET.bin` | `90,238,464 B`；46/48 分区与官方 0 B 差异；`[30] rootfs1` 仅精确 `+2` Stage-1 文件（`s5ldr` + `S99-s5ldr`） | `python3 tools/build_devkit.py --official <S5___V29.bin>`（或单独重打 `python3 tools/build_net_firmware.py`）<br>`node safe-updater/tools/verify_s5_v29_flash_safety.mjs out/S5___V29_DEVKIT_NET.bin --strict --allow-partition rootfs1` |
| `build/s5ldr` & `build/s5netd` | ~8 KiB `s5ldr`（`rootfs1` Stage-1）+ ~60 KiB `s5netd`（`S5BD` Stage-2）零 glibc ARMv7 ELF（`e_flags=0x05000200`，0 VFP/NEON，0 Thumb） | 随 `build_devkit.py` / `build_net_firmware.py` 构建并逐文件审计权限与 `O_CLOEXEC` |
| `build/s5_sae.ko` | Linux 3.18 ARMv7 内核模块（打包入 `S5_DK.BIN` `S5BD` 容器，含 `wlan_gen3.ko` 补丁 + 3 处 IE 表槽 + 6 项 `mtk_p2p_ops` cfg80211 回调、`try_module_get` 锁定、`rmmod` 完整还原 + `/proc/s5_dma`） | `python3 tools/verify_s5_sae.py --strict`（强制 `nm -u == ["kallsyms_lookup_name", "printk"]`、Zero-FPU） |
| `out/S5_DK.BIN` & `.s5p` | 256 KiB Core RAM + `S5BD` 统一容器（`s5netd` + `s5_sae.ko`）+ `lumixlab.s5p` 等插件（`NEON-VFPv4 (softfp)` / Zero-ARM-BLX / `max_stack <= 1024 B`） | `python3 tools/build_devkit.py --mod-only --all-tests`（覆盖 Host 单测与 QEMU `core`/`netssh`/`lumixlab` 全回归） |

### 4.2 真机启用与 `A:\SSH.CFG` 配置 `[实机验证]`

一次性刷入 `out/S5___V29_DEVKIT_NET.bin` 与拷贝 `S5_DK.BIN` / `A:\MODS\LIST.TXT` 的通用流程见 [install-and-rescue.md](../user/install-and-rescue.md) 与 [plugins.md](../user/plugins.md)。启用独立无线调试插件 `netssh.s5p` 时：

1. **配对密钥与自定义口令**：默认通过 Core `S5SysSvc` v5 复用机内硬件配对密钥（**Luminol → 网络 → 安全** 查看 6 位字符；连续输错触发 3→2s / 5→15s / 8→300s 跨通道防爆破锁定）。如需覆盖调试服务口令，可在 SD 卡根目录创建 `A:\SSH.CFG`（支持 `#` 注释）：
   ```ini
   # 覆盖调试服务口令（仅限独立 AP / 受信局域网使用）
   pass=your_strong_pass
   ```
2. **机内开启并连接**：在 `A:\MODS\LIST.TXT` 启用 `netssh.s5p`，进入 Luminol 控制中心 → **「无线调试」** → 开启 **「调试服务(明文)」**（自动按需唤醒 `s5_net`）→ 待显示 `IP:2222` 后用 PC 端 CLI 连接（停用后整机立即恢复严格零开销）：
   ```bash
   python3 tools/s5_ssh_dev.py --host <相机IP> --password <配对密钥或SSH.CFG口令> exec "status"
   python3 tools/s5_ssh_dev.py --host <相机IP> --password <配对密钥或SSH.CFG口令> pull "A:\S5_DK.LOG" S5_DK.LOG
   ```
3. **真机已验证范围**：CPU3 `/dev/icc2` 门铃唤醒、`/dev/mem (O_SYNC)` 384 KiB 共享窗口、MT6630 独立 `ap0` 5 GHz WPA3-SAE/WPA2-PSK AP、`/dev/stpbt` BLE GATT 配对广播、`s5_sae.ko` 装卸载及与原厂 Wi-Fi 共存均已在真实 DC-S5 机身完成验证。

---

## 五、远程高速 Debug 工作流（免拔卡、免重编）

为解决实机开发中“改代码 → 编译 → 拔 SD 卡 → 插电脑拷 `.s5p` → 插回重启 → 复现 → 再拔卡看日志”的低效闭环，独立无线调试插件 `netssh.s5p`（[s5_ssh_debug.h](../../plugins/netssh_inc/s5_ssh_debug.h) / [s5_ssh_hwwp.h](../../plugins/netssh_inc/s5_ssh_hwwp.h)）与 PC 辅助 CLI（[tools/s5_ssh_dev.py](../../tools/s5_ssh_dev.py)）提供五种远程调试加速器：

1. **零重编动态函数追踪（`trace_add / trace_list / trace_read / trace_del`）**：
   - 借助 DevKit 动态链式 Hook 引擎（自动受 68 红线防火墙 + 代码区间白名单 + DevKit 核内防递归保护），在线对最多 8 个原厂函数/调用点挂探针（支持 `[bt=0..8]` 与 `[dump=<r0..r3|ret|sp|0xADDR>:<1..32>[,<spec>]]`），**即使断开连接后操作相机也会持续记录** `{时间戳, r0..r3, 返回值, LR, CPU 核号, SP, 最多 8 层 Thumb-2 BL/BLX 校验调用栈 bt, 最多 2 路 1..32 B 指针/地址内存快照 dump}`（64 条环形记录）。`r0..r3`/`sp`/`0xADDR` 在目标函数执行前采样，`ret` 在返回后采样，全部受可读地址白名单保护。PC 端 `s5_ssh_dev.py trace read|watch` 自动完成 `registry/s5_v29.json` + Core `.elf` 符号解析及 `d0`/`d1` 字节/XOR/bit diff 标注；`trace_del all` 原子恢复原厂指令；关闭网络层总开关时亦会自动清理全部探针。
2. **Cheat-Engine 级机内 RAM 快照对比（`mem_snap / mem_diff --update`）**：
   - 机内保存最多 16 KiB 快照（如 `0x08CC0000 0x4000` 覆盖核心状态区），拨动相机旋钮/菜单后执行 `mem_diff --update` 秒级定位精确变化的字节偏移。
3. **机内高速特征扫描（`mem_find`）**：
   - 直接在 Cortex-A7 侧高速扫描最高 **4 MiB** 内存中的十六进制字节串或 ASCII 字符串（`str:MC801`），无需把几 MB 内存拖回 PC。
4. **内存变化监视点与安全 RPC（`watch_*` / `call` / `bootguard` / `mem_map`）**：
   - `watch_add` 在会话中持续抓拍瞬态内存变化；`call <0xTHUMB> [r0..r3]` 仅允许调用已核验代码区内的查询类固件函数并测耗时（强制拦截红线与非代码区）；`bootguard` 查看/重置连续崩溃熔断计数；`mem_map` 随时速查全机身地址空间（256 KiB Core / 3 段 Arena / 4.53 MiB PB3 兜底堆）。
5. **PC 一键编推验重启（[tools/s5_ssh_dev.py](../../tools/s5_ssh_dev.py)）**：
   ```bash
   # 一键编译 -> Wi-Fi 推送插件 -> 机内 CRC32 校验 -> LCD 弹 Toast -> 安全冷重启（全程免拔 SD 卡）
   python3 tools/s5_ssh_dev.py --host 192.168.54.1 --password lumixs5 deploy lut17.s5p --build --beep --reboot

   # 交互式定位未知设置变量地址（引导式 mem_snap + mem_diff --update 循环）
   python3 tools/s5_ssh_dev.py --host 192.168.54.1 --password lumixs5 diff 0x08CC0000 0x4000

   # 秒拉实时环形日志 / 导出 128 KB 内存镜像
   python3 tools/s5_ssh_dev.py --host 192.168.54.1 --password lumixs5 logs
   python3 tools/s5_ssh_dev.py --host 192.168.54.1 --password lumixs5 dump 0x062E0000 0x20000 eep_adj.bin

   # 零重启三件套：CPU3 Linux Shell / 插件内存热推 / 一次性 RTOS C 代码段热跑
   python3 tools/s5_ssh_dev.py --host 192.168.54.1 c3 "cat /proc/version; cat /proc/interrupts"
   python3 tools/s5_ssh_dev.py --host 192.168.54.1 mod push lut17 --build
   python3 tools/s5_ssh_dev.py --host 192.168.54.1 hotrun -c 'hr_str(ctx, "tick="); hr_u32(ctx, api->tick_ms()); hr_str(ctx, "\n"); return 0;'

   # 符号化调用栈 + 指针内存快照调试器（非暂停式 Frida/DTrace 风格）
   python3 tools/s5_ssh_dev.py --host 192.168.54.1 trace add 0x06640468 bl --bt 8 --dump r0:24,r1:24
   python3 tools/s5_ssh_dev.py --host 192.168.54.1 trace read --clear
   python3 tools/s5_ssh_dev.py --host 192.168.54.1 trace watch --interval 0.25
   python3 tools/s5_ssh_dev.py --host 192.168.54.1 trace del all
   ```

> **3 核 SMP 硬件数据写断点（`hwwp`）**：现已内置于独立插件 `netssh.s5p`（为 Core 腾出 ~46 KiB 空间），支持 `hwwp_add <0xADDR> [1|2|4] [w|r|rw]`、`hwwp_status`、`hwwp_read [--clear|--rearm]`、`hwwp_del` 及 PC 端符号化 `s5_ssh_dev.py trace wp|wp-status|wp-read|wp-watch|wp-del`（零改红线走每核 `VBAR` 影子向量表，Low/High-VA 双别名）。详见 [`devlink-debugging.md` 第 6.5 节](../guides/devlink-debugging.md) 与 [`hardware-and-fw.md` 第 6.5 节](hardware-and-fw.md)。

---

## 六、一等公民蓝牙直通层（`s5_bt`）与通用 BLE GATT 服务器（`s5_ble_gatt.h`）

在复用同一套 `0x87A00000` 跨核共享内存与 `s5netd` 守护进程的基础上，DevKit 提供轻量级、插件一等公民的 **MT6630 `/dev/stpbt` HCI H4 蓝牙直通层**（[s5_bt_abi.h](../../sdk/include/s5_bt_abi.h) + [s5netd_bt.h](../../linux/s5netd_bt.h)），在不触碰松下闭源 `mtkbt`（BlueAngel）的前提下支持 **BLE 发现、经典蓝牙 Inquiry 发现、BLE 广播以及原始 HCI H4 透传**，并在关闭时严格零开销。

### 6.1 MT6630 蓝牙栈原厂逆向实证 `[反汇编]`

| 硬件/驱动层 | 逆向实证结果 |
| :--- | :--- |
| **`mtk_stp_bt.ko` 设备节点** | `BT_open`（`0x4CC`）在打开 `/dev/stpbt`（`c 192,0`，`flags=0x902 = O_RDWR | O_NOCTTY | O_NONBLOCK`）时自动调用 `mtk_wcn_wmt_func_on(WMTDRV_TYPE_BT)` 上电蓝牙核；`BT_close`（`0x410`）自动 `mtk_wcn_wmt_func_off()` 下电；`BT_poll`（`0x40`）完整支持 `poll()` 事件等待。 |
| **`libbtdrv.so` 初始化序列** | `0x416B5658` 打开 `/dev/stpbt (0x902)`；MT6630 初始化表 `bt_init_script_6630`（`0x416C76A4`）仅含唯一厂商命令 `0x416B4B28`：**OpCode `0xFC79`**，参数 `6 B = {06, 05, 07, 03, 40, 1F}`。随后标准 `HCI_Reset (0x0C03)`、`Set_Event_Mask (0x0C01)`、`LE_Set_Event_Mask (0x2001)` 与 `Read_BD_ADDR (0x1009)` 即可进入可用状态。 |
| **与原厂蓝牙/Wi-Fi 互斥关系** | `/dev/stpbt` 与原厂 BlueAngel 守护进程 `mtkbt` 互斥，开启 `s5_bt` 前需在原厂菜单保持「蓝牙 = 关闭」（否则 `open("/dev/stpbt")` 返回 `EBUSY` 并透传至 `S5BtStatus.last_err`）；底层 WMT SDIO 总线与 `wlan_gen3` 共享，可在开启原厂 Wi-Fi 期间同时按需打开 `/dev/stpbt`。 |

### 6.2 跨核协议与架构职责划分

为守住 `S5_DK.BIN` 256 KiB 预算，所有 HCI 组包、H4 分帧重组（`0x04` Event / `0x02` ACL）、BLE Advertising Report（`0x3E/02`）AD 结构解析与经典蓝牙 EIR（`0x2F`）/ Inquiry RSSI（`0x22`）Local Name 提取均下沉至 CPU3 Linux [linux/s5netd_bt.h](../../linux/s5netd_bt.h)：

- **直挂 `rootfs2` 避开原厂 `netstart`**：`bt_ensure_rfs2()` 直接将 `/dev/mtdblock1` 挂载至 `/mnt/rfs2`（绕开 `/etc/init.d/netstart` 防止拉起原厂 `/usr/pvc/bin/net` 与 `mtkbt`），并以 `s_rfs2_mounted` / `s_wmt_owned` / `s_bt_mod_owned` 精确追踪资源所有权。
- **RTOS → Linux 消息**：`BT_CTRL (0x0020)`（开关与 `S5_BT_FLAG_FORCE_WMT`）、`BT_HCI_TX (0x0021)`（原始 H4 发送）、`BT_SCAN_CFG (0x0022)`（BLE / Classic / Dual 扫描参数）、`BT_ADV_RAW (0x0024)`（统一 31B Raw BLE 广播与 ScanRsp；`bt_adv_start`/`bt_adv_stop` 在 RTOS 侧复用该路径）。
- **Linux → RTOS 消息**：`BT_STATUS (0x8020)`（状态、本机 6B BD_ADDR、`last_err`、TX/RX/发现计数）、`BT_HCI_RX (0x8021)`（原始 H4 事件/ACL 透传）、`BT_ADV_EV (0x8022)`（已解析的 `S5BtAdvReport`：地址、类型、RSSI、`is_classic`、设备名、原始 AD 载荷）。
- **多插件并发订阅**：`S5CoreApi` 暴露 10 个一等接口（`bt_set_enabled / bt_get_status / bt_register_cb / bt_unregister_cb / bt_hci_send / bt_scan_start / bt_scan_stop / bt_adv_start / bt_adv_raw / bt_adv_stop`），核心层维护 4 路并发监听器，`netssh.s5p`、`lumixlab.s5p`、`geotag.s5p`、`galios.s5p` 与未来自定义 BLE 遥控/GPS/快门线插件可协同订阅并操作蓝牙。

```c
#include "s5_plugin_abi.h"

static const S5CoreApi *s_api = 0;

static void on_bt_ev(void *ctx, uint32_t ev, const void *data, uint32_t len) {
    (void)ctx;
    if (ev == S5_BT_EV_ADV_REPORT && len >= sizeof(S5BtAdvReport)) {
        const S5BtAdvReport *r = (const S5BtAdvReport *)data;
        /* r->addr[6], r->rssi, r->name[], r->is_classic (0=BLE, 1=Classic) */
    } else if (ev == S5_BT_EV_HCI_RX) {
        /* 收到完整原始 HCI H4 报文 (data[0] = 0x04 Event / 0x02 ACL) */
    }
}

/* 任意 .s5p 插件内直接开启蓝牙并启动 BLE + Classic 双模发现： */
int32_t handle = s_api->bt_register_cb(on_bt_ev, 0);
if (s_api->net_is_enabled()) {
    s_api->bt_set_enabled(1, 0);
    s_api->bt_scan_start(1u, 96u, 48u, S5_BT_SCAN_MODE_DUAL); /* active, interval_ms, window_ms, mode */
}
```

### 6.3 通用 BLE GATT 头文件与远程蓝牙调试指令

1. **通用零堆 BLE GATT 服务端（[sdk/include/common/s5_ble_gatt.h](../../sdk/include/common/s5_ble_gatt.h)）**：
   - 运行在 `s5_bt` 原始 HCI H4 通道之上，实现完整 L2CAP ACL 分片重组与 ATT/GATT 外设服务端（纯通用 GATT 层，零厂商私有编解码耦合），供上层无线插件与自定义 BLE 外设插件直接复用。
2. **远程调试蓝牙命令（[plugins/netssh_inc/s5_ssh_bt.h](../../plugins/netssh_inc/s5_ssh_bt.h)）**：
   - `bt_on [wmt]` / `bt_off` / `bt_status`：开关 `/dev/stpbt` 桥接（加 `wmt` 参数可在未开原厂 Wi-Fi 时主动触发 `/etc/init.d/netdevstart` 初始化 WMT）并查询本机 BD_ADDR 与状态。
   - `bt_scan <start|stop|list|clear> [ble|classic|dual]`：启动/停止发现，按 RSSI 查看附近 BLE 与经典蓝牙设备清单。
   - `bt_adv <start [name]|stop>`：让 S5 作为 BLE 外设向手机/电脑广播自定义设备名（默认 `LumiMod-S5`）。
   - `bt_hci <hex>` / `bt_hci_log [--clear]`：直接向 MT6630 发送任意原始 HCI H4 命令并抓取最近 16 条 HCI 事件/ACL 报文，用于快速调试 BLE GATT/连接或自定义遥控协议。

### 6.4 蓝牙层功耗与实机共存说明 `[实机验证]`

- MT6630 开启 `/dev/stpbt` BLE 广播会令无线芯片维持较低频的广播发射唤醒；因此在不配对或仅需临时调试时，建议在不需要蓝牙的场景关闭 BLE 自动配对广播或关闭网络层总开关以彻底下电 MT6630 蓝牙核（`BT_close` 自动触发 `mtk_wcn_wmt_func_off(WMTDRV_TYPE_BT)`）。

---

## 七、跨核零拷贝网络层设计（方案 A 与 v2 方案 B）

原厂 CPU3 运行 **Linux 3.18.18**（不支持 Linux 4.14+ `MSG_ZEROCOPY` 或 4.18+ `AF_XDP`），因此不魔改 `29_zimage.bin` 内核时，用户态 `send/sendto/recv/recvfrom` 跨入内核 `sk_buff` 的 **1 次 CPU3 缓存内拷贝**属于硬边界；但原本跨核链路上的其余 **2～3 次非缓存字节环拷贝**完全可以彻底消除。

### 7.1 已落地：方案 A — 固定槽位零拷贝池（`S5_NET_ZC`） `[QEMU][Host]`

将共享内存窗口从 128 KiB 扩展至 **384 KiB（`0x87A00000..0x87A5FFFF`，仍完全位于 `07_postboot3` 4.935 MiB 纯净空洞内，0 B 占用 `S5_DK.BIN` 与 `plugin_arena`）**：

| 偏移范围 | 物理 / High-VA（CPU3 非缓存） | Cached Low-VA（CPU0 高速缓存） | 用途 |
| :--- | :---: | :---: | :--- |
| `+0x00000..0x00FFF` (4 KiB) | `0x87A00000` | — | `S5NetShmHdr`（含 `zc_tx_owner[64]`、`zc_rx_owner[64]`、`zc_tx_pkts`、`zc_rx_pkts`） |
| `+0x01000..0x01FFF` (4 KiB) | `0x87A01000` | — | 控制帧 / 蓝牙 / 兼容字节环暂存区 |
| `+0x02000..0x0FFFF` (56 KiB) | `0x87A02000` | — | TX 描述符与控制环（`S5_NET_MSG_ZC_TX = 0x0030`，每包仅 16 B 描述符） |
| `+0x10000..0x1FFFF` (64 KiB) | `0x87A10000` | — | RX 描述符与控制环（`S5_NET_MSG_ZC_RX = 0x8030`，每包仅 16 B 描述符） |
| **`+0x20000..0x3FFFF` (128 KiB)** | **`0x87A20000`** | **`0x07A20000`** | **TX 零拷贝池：`64 × 2048 B` 固定槽位**（单槽覆盖 1472 B Wi-Fi MTU / KCP / SSH 包） |
| **`+0x40000..0x5FFFF` (128 KiB)** | **`0x87A40000`** | **`0x07A40000`** | **RX 零拷贝池：`64 × 2048 B` 固定槽位**（CPU3 `read/recvfrom` 直写槽位） |

- **严格 SPSC 单字节所有权状态机（零跨核原子争用）**：
  - `0 (FREE)` → 生产者占用 `1 (PRODUCER)` → 推送 16 B `S5NetZcDesc` 入环 `2 (INFLIGHT)` → 消费者处理完归零 `0 (FREE)`。
  - **严格顺序保持**：`S5_NET_MSG_ZC_TX` / `S5_NET_MSG_ZC_RX` 复用现有 FIFO 环，与 `CLOSE_CONN`、`UDP_CLOSE` 严格保序，不存在乱序竞态。
- **缓存一致性与高速访问**：
  - **TX**：插件通过 `net_zc_tx_alloc(&slot)` 直接拿到 **Cached Low-VA（`0x07A2xxxx`）**，在 L1/L2 Cache 满速原地组包（如 KCP 帧或 ChaCha20 加密），调用 `net_zc_tx_send_tcp / net_zc_tx_send_udp` 时仅做一次 `s5_dcache_clean()` + 16 B 描述符入环；CPU3 `s5netd` 直接把 `0x87A2xxxx` 传入 `sys_send/sys_sendto` 并释放槽位。
  - **RX**：CPU3 `s5netd` 自动优先将所有 TCP/UDP 入包通过 `sys_read/sys_recvfrom` **直接读入 `0x87A4xxxx` 空闲槽**并仅推 16 B 描述符；RTOS `s5_net_poll()` 对 `0x07A4xxxx` 执行 `s5_dcache_clean_inv()` 后直接把指针交给插件回调（**0 字节暂存拷贝**）。回调返回后默认自动回收槽位；若插件需要异步持有（如 KCP 重排队列），可在回调内调用 `int slot = api->net_zc_rx_retain(buf)`，用完再调用 `api->net_zc_rx_release(slot)`。
- **零拷贝插件接入示例（如未来 KCP 协议）**：
  ```c
  /* KCP output 回调：原地填槽 -> 零跨核拷贝直发 UDP */
  static int kcp_output_zc(const char *buf, int len, ikcpcb *kcp, void *user) {
      KcpCtx *c = (KcpCtx *)user;
      if (len <= (int)S5_NET_ZC_SLOT_SIZE) {
          int32_t slot = -1;
          void *dst = s_api->net_zc_tx_alloc(&slot);
          if (dst && slot >= 0) {
              memcpy(dst, buf, (uint32_t)len); /* 或直接让上层原地编码至 dst */
              if (s_api->net_zc_tx_send_udp(slot, c->udp_id, c->peer_ip, c->peer_port, (uint32_t)len) >= 0)
                  return 0;
              s_api->net_zc_tx_free(slot);
          }
      }
      return s_api->net_udp_sendto(c->udp_id, c->peer_ip, c->peer_port, buf, (uint32_t)len);
  }
  ```

### 7.2 v2 网络栈能力升级（`S5_NET_SHM_VERSION = 2`）

为一次性封板 CPU3 `s5netd`（避免未来为 LUMIX Lab / 无线图传 / TLS 服务器重刷 `rootfs1`），v2 将以下能力全部内置至 `s5netd` + `s5_net` + `s5_bt`：

1. **并发容量扩容与真实 UDP 绑定端口回传**：
   - TCP 槽位扩至 **`S5_NET_MAX_CONNS = 12`**（入站 `0..7`、出站 `8..11`），UDP 槽位扩至 **`S5_NET_MAX_UDP = 6`**。
   - `S5_NET_MSG_UDP_ACK (0x8010u)` 升级为 8 字节 `S5NetUdpAck { rc, bound_port, reserved }`：`s5netd` 绑定后调用 `getsockname()` 回传实际 OS 分配端口，供插件通过 `api->net_udp_get_port(udp_id)` 告知对端（如 DTLS-SRTP 动态端口协商）。
2. **MT6630 原始 31B BLE 广播 + 扫描响应（`S5_NET_MSG_BT_ADV_RAW = 0x0024u`）**：
   - 通过 `api->bt_adv_raw(connectable, interval_ms, adv_data, adv_len, scan_rsp, scan_rsp_len)` 完整下发 31B `ADV_IND`（`0x2008`）与 31B `ScanRsp`（`0x2009`），同时 `bt_open_dev()` 主动查询 `HCI_LE_Read_Buffer_Size (0x2002)`，使 RTOS 侧自定义 BLE L2CAP/ATT/GATT Server 可直接完成第三方 App（如 LUMIX Lab）配对广播与 ACL 通信。
3. **独立 MT6630 `ap0` Wi-Fi AP 控制器（`S5_NET_MSG_WIFI_CTRL = 0x0007u`，[s5netd_wifi.h](../../linux/s5netd_wifi.h)）**：
   - 通过 `api->net_wifi_ctrl(&req)` 复现 `libnetutil.so @ 0x414b21fc` 合成 `/lib/firmware/WIFI_org → /tmp/mediatek/WIFI`（置 `nv[0xCA] = 1` 信道表有效位，必要时回退 `/usr/pvc/bin/wmt_tool /dev/stpwmt 1`），向 `/dev/wmtWifi` 写 `"1"`→**`"AP"`**，按需加载 `s5_sae.ko` 并执行 **4 级 AP 降级阶梯**（5 GHz 非 DFS VHT80 `hostapd_sae` → 5 GHz 11n → 2.4 GHz HT20 WPA2/WPA3-Trans → 2.4 GHz HT20 WPA2 原厂 `/usr/pvc/bin/hostapd`，实时遥测回填 `S5NetShmHdr.ap_{band,channel,bw_mhz,sec,state,err}`，`/tmp/s5_hostapd.conf` 严格 `0600`）+ `/sbin/ifconfig ap0` + `/usr/sbin/dhcpd`（DHCP 池与网关 IP 严格不相交），**不启动原厂 `lighttpd`（释放 80/443 端口）且不启动原厂 `mtkbt`（保持 `/dev/stpbt` 可用）**；所有参数经严格可打印 ASCII 校验并直接 `fork+execve`（零 shell 注入，关闭多余 FD）；`wifi_ctrl_teardown()` 刻意不向 `/dev/wmtWifi` 写 `"0"` 以免破坏后续 `ap0` 重启或活跃 BLE。
4. **方案 B — 物理地址直发大块零拷贝与 `/proc/s5_dma` 缓存快路径（`S5_NET_MSG_SEND_PHYS = 0x0031u` / `DONE = 0x8031u`）**：
   - 支持从安全 DRAM 物理地址单次直发最高 **2 MiB** 大缓冲（TCP 流式或 UDP 按 `chunk_mtu` 切片、可选 8B `{token, offset}` 头），完成后通过 `S5_NET_EV_PHYS_DONE`（携带 `proto` 精确区分 TCP/UDP 句柄）通知 RTOS。
   - **`/proc/s5_dma` 缓存快路径**：对于 `<= 1056 KiB` 的双向大块零拷贝传输，`s5netd` 优先向只写 procfs 节点 `/proc/s5_dma`（`0200`）提交 12/16 字节请求 `{phys_addr, len, user_va[, dir]}`，由 `s5_sae.ko` 经 `__arm_ioremap(MT_DEVICE_CACHED)` + `DCCIMVAC`（绝不使用裸 `DCIMVAC`）完成高速缓存拷贝（较非缓存 `/dev/mem` 降 CPU3 拷贝开销 ~80%），超长或无模块时无缝回退 `/dev/mem` 映射。
   - **双端严格物理总线白名单**：RTOS 侧自动将 Bank-0 低 VA / Bank-1 `dram_alloc` 地址归一化为 MN2WS0310 物理总线地址并执行 Bank-0 D-Cache 刷写；Linux `s5netd` 与 `s5_sae.ko` 独立强校验仅放行 PB3 兜底堆洞（`0x87A60000..0x87EE6FFF`）、Bank-0 RTOS 数据/OSD/`s5_heap`（只读放行 `0x88A67000..0x8EFFFFFF` 与 `0x8FA00000..0xBFFFFFFF`，写入仅放行 `0x8FC00000..0xBFFFFFFF`）与 Bank-1 高端 DRAM（`0xC0000000..0xFFFDFFFF`），**硬拒绝** MMIO/SRAM（`0x40000000..0x7FFFFFFF`）、Linux 47 MiB RAM（`0x80200000..0x83DFFFFF`）、EEPROM / `history` / `lens_hist` 镜像区（`0x862A0000..0x863AFFFF`）、`20_osdover`（`0x8F000000..0x8F9FFFFF`）、固件代码区与 `s5_net` SHM。

5. **v3 扩展 — 对称零拷贝接收（`recv_phys`）、可靠大块 UDP（`BUDP`）与统一「原厂 / 高速(耗电)」性能模式（`S5NetSvc v3`）**：
   - `S5NetSvc v3` 新增 `recv_phys` 及 `budp_open / budp_send_phys / budp_recv_phys / budp_close / budp_get_port`，在 CPU3 Linux 侧通过 `sendmmsg`/`recvmmsg` + 256-bit 稀疏位图 SACK + 双向 `/proc/s5_dma` 实现最高 **~8.5 MiB/s 100% 无损零拷贝大块传输**（空闲时 0 B 驻留内存）。
   - Wi-Fi 菜单统一为单一「Wi-Fi 性能模式」（`原厂` 默认 / `高速(耗电)` 按需切换），经 `S5_NET_WIFI_MODE_PERF` + `/proc/s5_perf` 原子切换 STA PS、SDIO0 49.5 MHz、RX GRO、TX 聚合、WMM AC_VI 与 `rWifiVar`/`rQM` 参数。
   - 完整开发与高效调用指南见 [docs/guides/bulk-udp-transport.md](../guides/bulk-udp-transport.md)。

---

## 八、`lumixlab.s5p` 三路由协议与原厂 CPU3 守护进程参考

### 8.1 `lumixlab.s5p` 三路由实现摘要 `[实机验证]`
- **Route A — 44 特征值 BLE GATT（`plugins/lumixlab_inc/s5_lab_ble.h`）**：Service `1fe71b85-...`，4 步 XOR 扰码配对，基于 `eep_adj` SHA-256 派生机身稳定 SSID/PSK/序列号，37 活跃特征 + 7 项 iOS 防强解包 Notify 占位（`#38..#44`），`S5_GATT_SERVER_MTU=185` / 27 B ACL 分片。
- **Route B — USB-C PTP 有线隧道（`plugins/lumixlab.c`）**：零改写 EEPROM，重定向 `09_postboot5` 5 处型号常量池（`0x07F70134`..`0x07F810A0`）+ PID 钩子（`0x07F75902`/`0x07F75AEE`）模拟 `"DC-S9"` / PID `0x2387`，处理操作码 `0x9402..9419`、`0x9911..9931` 及中断事件 `0xC221`/`0xC222`。
- **Route C — 独立 HTTPS `:443` + 自研 TLS 1.2（`s5_lab_tls.h` / `s5_lab_http.h`）**：100% 独立零依赖 TLS 1.2（`TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256 0xCCA9`、X25519、Montgomery P-256、16 槽会话恢复），提供 17 项 REST 接口（`/auth`、`/media/gallery/*`、`/media/image` 16 MiB Range + 双缓冲 Plan B DMA、`/media/transfer/*`、`/lut/*`、`/remote/get-state`），含 32×16 KiB 缩略图 LRU 与每启动随机 16-hex `AuthToken`。

### 8.2 原厂 CPU3 Linux 内核与被绕过的原厂守护进程参考 `[反汇编]`

> Luminol 刻意绕过原厂 CPU3 守护进程套件以实现零冲突与可控安全边界；以下为来自 `lumix_s5_research` 的已验证原厂协议与内核参考，供未来扩展 STA 联网、相机远控或直播流功能时查阅：

1. **Linux 3.18.18 内核关键符号与板级映射**：可写 `sys_call_table @ 0xC000DB64`（388 项、无 seccomp）、`vector_swi @ 0xC000DAA0`、`call_usermodehelper @ 0xC0029294`、`commit_creds @ 0xC0030F80`、`prepare_kernel_cred @ 0xC0031304`、`request_firmware_direct @ 0xC01AF5F0`；板级静态映射 `pvc_map_io @ 0xC0453194` 将 `0xFE001000 → 0x7F038000`（4 KiB SoC sysctl）、`0xFE000000 → 0x80200000`、`0xFE002000 → 0x00060000`（8 KiB 低 SRAM）。
2. **`psm` / `cam.fcgi` 238 项原厂控制总线**：原厂 `lighttpd → cam.fcgi → /tmp/unix_sockstream_psm_cgi → psm` 采用 488 B (`0x1E8`) 固定帧（GET `0x6000` / POST `0x601E`），覆盖 28 个 `mode`（`getsetting`/`setsetting`/`getstate`/`getinfo`/`camcmd`/`camctrl`/`playcmd`/`editcmd` 等）与 **238 个 NetType**（高像素 `hrs_*`、RAW 12/14-bit、`slow_quick`、`hlg`、`shtrspeed_angle`、`bracket_focus_*`、`peaking`、`twoslotfunc`、`NET_EVT_SERVICE_MENU_*` 等）。CPU3 本机进程直连 `/tmp/unix_sockstream_psm_cgi` 且填 `REMOTE_ADDR="127.0.0.1"` 可无条件绕过配对鉴权与单客户端踢出。
3. **LVDP 实时取景流与 PTP/IP**：
   - **`lvdp`**：通过 POSIX MQ `/mq_jpeg`（12 B `{shm_id, pts}`）与 `/dev/mem` 物理环 `lvdp_ring_t @ 0x2c488` 输出无水印原始取景 MJPEG 帧，6 通道 UDP 推流（MJPEG 48 B 头 / AV 56 B 头，90 kHz PTS），并支持 `app_frame_request_recv` 按 PTS 反向抓帧。
   - **`ptpip`**：监听 TCP **`15740`**（无认证），支持松下专有包类型映射表 `gPtpFuncTable @ 0x29114` 与 `SendObject` 文件上传（IPC `/tmp/unix_sockstream_ptpip`）。
4. **`link` 联网能力、UPnP/DLNA 与安全注记**：
   - 原厂 `/usr/pvc/bin/link` 除 SoftAP 外还内置 **`wpa_supplicant` Wi-Fi STA 客户端模式**（`/tmp/wpa_supplicant.conf`、扫描/RSSI/WPS/MAC 过滤）、外接 USB Wi-Fi 驱动（`rt3070` / `rtl8821au`）与有线以太网（`/lib/modules/3.18.18/extra/syeth.ko` + LLDP 供电协商）。
   - `/usr/pvc/bin/dlna` 实现松下 NCE UPnP SDK 5 大服务（`ContentDirectory:1` 含 `X_GetDLNAUploadProfiles` 扩展、`ConnectionManager:1`、`AVTransport:1`、`WANIPConnection:1`、PictBridge `DPSConnectionManager:1`），内部通过 `/tmp/unix_sockstream_psm_dlna` 与 `127.0.0.1:55300/55301` 联动。
   - **安全注记**：原厂 `link` 含出厂射频测试事件 `NET_EVT_WIFI_RADIOLAW_TEST (0x3015)`（硬编码开放 SSID `"test_ap_movie"` / 静态 IP `192.168.0.2`），`linuxutil` 接受 `/tmp/unix_sockstream_nwa` 事件 `0x13000/13001` 对未校验物理地址执行 AES-256-CBC/PBKDF2 `/dev/mem` 读写；Luminol 因不启动原厂 `net` 套件而天然隔离上述攻击面。
