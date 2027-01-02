#!/usr/bin/env node
/**
 * Panasonic Lumix DC-S5 (MC801) 官方 V2.9 -> 机内自带 Safe-To-Flash 硬门禁 v2 构建工具
 *
 * 严格从官方原厂 S5___V29.bin 出发，仅做最小化修改（47/48 分区与官方 0 字节差异）：
 *   1. 关闭 ECDSA P-256 验签，强制保留逐组件 SHA-256 + 外层 CRC32 + MC801 机型校验 (0x068C704E: 0xD021 -> 0xE023)
 *   2. 解除菜单/服务模式版本检查与底层版本递增限制（0x0681E9DE 保持官方 0xD009 不动）：
 *        - 0x0681E9A2: 0xD100 -> 0xBF00 (菜单/服务模式固件版本检查放行，恒置 r0=0x33，支持同版/降级/升级识别)
 *        - 0x06867D12: 0xDA0B -> 0xBF00 (UPD 头版本比较放行，确保升级/同版重刷/降级均可自由刷入)
 *   3. 在 0x068C7274（全 48 组件在 DRAM 原地解密且通过松下自身 SHA-256 校验后、写 NAND 前）植入
 *      机内 Safe-To-Flash 硬门禁 v2 (B.W 0x070F8000，位于 0x070F8000..0x070FA000 安全保留槽)：
 *        - 【通道 4 盲刷直通 & 附件 UPD v2 直通】：入口自动识别调用栈帧：
 *            • [sp+0x13C]==0x068C749B（0x068C73D0 附件 UPD v2 解包器，不触碰机身 NAND）-> 直接放行；
 *            • [sp+0x13C]==0x068675B3 且 [sp+0x2CC]==0x063CA895（0x063CA7A6 通道 4 盲刷路径）-> 直接跳过本门禁
 *              放行无限制写入（保留松下原生 CRC32、MC801 与 48/48 SHA-256，支持纯离线通过通道 4 随时恢复纯官方
 *              S5___V29.bin 或应急刷入任意救砖包）。
 *        - 【常规菜单/服务模式更新】：由相机 CPU 亲自强制执行 8 重防变砖与防校准破坏校验（不限制门禁自身去留/升级）：
 *            [1] 校验 DRAM 内层容器头 0x2A0..0x2EC（fmt_ver==0x200、MC801 全 16B、hdr[0x20..0x23]==0x00010004
 *                防止破坏 Phase C 校准保活或触发 bit17 整片擦除、crc_alg==3、enc_alg==3、count==48、合法 BCD）
 *            [2] 校验全 48 分区不可变元数据（name[12] / rel_off / size / flash_addr / enc / rsv[16]==0），
 *                彻底封死 name 后匹配绕过、flash_addr 越界覆写校准区、以及 rel_off 重叠原地二次解密破坏
 *            [3] 校验 23 个硬锁底层/校准/充电 MCU/持久化库分区（loader1~3, storage, postboot2/4, dram_sleep,
 *                eep_*, history, lens_hist, fileinfo, ninsho_db, koutei_kao, wifi_info, menu_save, zboot, dtb,
 *                usbcharge）明文 SHA-256 与官方 V2.9 0 字节差异
 *            [4] 校验 9 个可编辑分区运行期头魔数（postboot1/3/5 完整 28B LOAD 头防事件 125 死锁通道 4、
 *                osdover "FDL Font\0"、zimage 魔数、rootfs1/2 "hsqs"、hm_d_nw* "CDNN"）
 *            [5] 校验 03_program.bin 5 处官方更新器结构守卫
 *            [6] 实时调用松下原生 SHA-256 (0x068C3384) 校验 47 个核心保护区 (~1.97 MB：早启动、RTOS 内核/IRQ/SMP、
 *                事件 125 生产者、Phase C 校准保活与 EEPROM 管理器/哨兵表、加解密/NAND/SD 驱动、.data 镜像等)
 *            [7] 强制校验 3 处必要开关（0x068C704E==0xE023, 0x0681E9A2==0xBF00, 0x06867D12==0xBF00）
 *                与镜头更新开关白名单（0x0681E9DE 必须为 0xD009 或 0xE00A）
 *            [8] 去除门禁自保限制，仅做共享钩子防崩守卫：放行原厂 41 98 64 23（允许移除门禁）或指向非全 FF 空洞的
 *                B.W 0x070F8000（允许任意升级/替换门禁），防止误刷损坏 0x068C7274 导致通道 4 崩溃
 *          任意一项失配即跳转 0x068C7236 (装载 r6=0x80000066)，零字节写入 NAND 安全中止！
 *
 * 用法:
 *   node tools/build_s5_v29_safe_updater.mjs [--official S5___V29.bin] [--out S5___V29_SAFE_UPDATER.bin] [--version-bcd 0x0300]
 */

import fs from 'fs';
import path from 'path';
import crypto from 'crypto';
import zlib from 'zlib';
import { execFileSync } from 'child_process';
import { fileURLToPath } from 'url';

const __filename = fileURLToPath(import.meta.url);
const __dirname = path.dirname(__filename);
const REPO_ROOT = path.resolve(__dirname, '..');

const OFFICIAL_SHA256 = 'b2ec4aeec209693b874df8dfdf11fc85b38fa4675b44ec554b7a167f430827e1';
// v2.2 Safe Updater 确定性期望校验值（v2.1 + 4 处通道 4 活动 VFS/SDD/硬件延时保护区，合计 52 区 / 1,995,604 B）
const EXPECTED_GATE_V2_SHA256 = '360cba9def93f1cdf01578fd28b6705411480c98121deb14b9d5993fe375efc8';
const EXPECTED_PROG_V2_SHA256 = '57be67daa7dc4166fd998a3bea8031e7243177cdd7cba666a7991508c7652522';
const EXPECTED_V300_V2_CRC32 = 0x73B306F1;
const EXPECTED_V300_V2_PKG_SHA256 = 'fa58ee2896346b6334446057d5a23a831d76012298bc14cd6c7797258f206bb0';

const PROG_BASE_LOW = 0x06280000;
const GATE_CAVE_VA = 0x070F8000;
const GATE_CAVE_LIMIT_VA = 0x070FA000; // DevKit 保留给 Safe Updater 的 8 KB 专属槽位
const HOOK_VA = 0x068C7274;
const HOOK_PASS_CONT_VA = 0x068C7278;
const HOOK_FAIL_ABORT_VA = 0x068C7236;
const FN_MEMCMP_THUMB = 0x0672D661;
const FN_SHA256_THUMB = 0x068C3385;
// 调用栈识别常量（清除 bit31 后比对，同时兼容 0x06xxxxxx 与 0x86xxxxxx）
const LR_ACC_UNPACK_RET = 0x068C749B; // 0x068C6DFA 返回至 0x068C73D0 附件 UPD v2 解包器 (0x068C749A | 1)
const LR_UPD_ENGINE_RET = 0x068675B3; // 0x068C6DFA 返回至 0x0686749E 机身更新引擎 (0x068675B2 | 1)
const LR_CH4_CALLER_RET = 0x063CA895; // 0x0686749E 返回至通道 4 0x063CA7A6 (0x063CA894 | 1)

const AES5_KEY = Buffer.from('194364775255595d04e48de2b15e5c2c', 'hex');

// 官方 V2.9 内层容器头不可变区段（DRAM 中位于 base + 0xA0 与 base + 0xC0）
const STOCK_INNER_HDR_A_28B = Buffer.from(
  '5550440000020000000200004d433830310000000000000000000000',
  'hex',
);
const STOCK_INNER_HDR_B_44B = Buffer.from(
  '0400010050141007000000000300000000000000030000000002000000ec60050014000000d8600530000000',
  'hex',
);

// ============================================================================
// 全 48 分区官方 V2.9 完整元数据（用于生成 48x28 B 机内不可变元数据表与 23 硬锁表）
// ============================================================================
const V29_STOCK_COMPONENTS = [
  { idx:  0, name: 'loader1',     relOff: 0x00001400, bytes:     4096, flashAddr: 0x00000000, enc: 3, lock: 'BOOT',       sha256: 'e009d688fb152a70d90fb4df88705b29f441e3dc50c57e4ea1fddf1a49c19d32' },
  { idx:  1, name: 'loader2',     relOff: 0x00002400, bytes:    38912, flashAddr: 0x00001000, enc: 3, lock: 'BOOT',       sha256: '4a925f2e019310a9a8f2029df652cc7a5e93be5fb8ee4b6b29c6c6d3805cea85' },
  { idx:  2, name: 'loader3',     relOff: 0x0000BC00, bytes:    49152, flashAddr: 0x0000A800, enc: 3, lock: 'BOOT',       sha256: '67d44d7c2bb2091b7a56ca5118345e0ee604e6b2c6c31769cd6de06ae752d838' },
  { idx:  3, name: 'program',     relOff: 0x00017C00, bytes: 16674816, flashAddr: 0x00080000, enc: 3, lock: 'CORE',       sha256: 'fc496d62a91f6e9b1b84807183bb805bc546c9105d2938546b58a66ad9d132fe' },
  { idx:  4, name: 'storage',     relOff: 0x00FFEC00, bytes:        0, flashAddr: 0x01240000, enc: 2, lock: 'BOOT',       sha256: 'e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855' },
  { idx:  5, name: 'postboot1',   relOff: 0x00FFEC00, bytes:  4718592, flashAddr: 0x01240000, enc: 3, lock: 'RESTRICTED', sha256: 'e14b32e80c50d52e39edd6f7b725aba34b9f0a4ee12ad38987593f5cc8a8ec5f' },
  { idx:  6, name: 'postboot2',   relOff: 0x0147EC00, bytes:   131072, flashAddr: 0x016C0000, enc: 3, lock: 'HW_CAL',     sha256: '76a627dc813626668f242f3da0001e9c7df6cb6983a68093951b42d4b8a81284' },
  { idx:  7, name: 'postboot3',   relOff: 0x0149EC00, bytes:  8257536, flashAddr: 0x016E0000, enc: 3, lock: 'RESTRICTED', sha256: '435f3b6a4f2f3368107885025dc698acc333f6f048875727bed25b93d49b4dbc' },
  { idx:  8, name: 'postboot4',   relOff: 0x01C7EC00, bytes:   131072, flashAddr: 0x01EC0000, enc: 3, lock: 'HW_CAL',     sha256: 'a328d5508102bdb141469c4b6a6dc84b584f14dfbc34cfde54d5837a4f42f444' },
  { idx:  9, name: 'postboot5',   relOff: 0x01C9EC00, bytes:   917504, flashAddr: 0x01EE0000, enc: 3, lock: 'RESTRICTED', sha256: '8912a67ac38cba6edd4f15810322dd0142f3497c20cb077dbfaa203001896286' },
  { idx: 10, name: 'dram_sleep',  relOff: 0x01D7EC00, bytes:     6144, flashAddr: 0x01FC0000, enc: 3, lock: 'HW_CAL',     sha256: 'd2bc9022b49fd9bfd908e5e95039604ab925d143b568ffc2964ed0355681bbee' },
  { idx: 11, name: 'eep_ow_a',    relOff: 0x01D80400, bytes:   131072, flashAddr: 0x01FE0000, enc: 3, lock: 'HW_CAL',     sha256: '6c4be51bd4c8fb00919ba3460313f31ea2f69bbc107ec4ce5f26ec1ab44ed013' },
  { idx: 12, name: 'eep_ow_b',    relOff: 0x01DA0400, bytes:   131072, flashAddr: 0x02000000, enc: 3, lock: 'HW_CAL',     sha256: '6c4be51bd4c8fb00919ba3460313f31ea2f69bbc107ec4ce5f26ec1ab44ed013' },
  { idx: 13, name: 'eep_adj',     relOff: 0x01DC0400, bytes:   131072, flashAddr: 0x02020000, enc: 3, lock: 'HW_CAL',     sha256: '3a611abac2442339574ace1c359b801de15ba2c0c5cde42ed4471597505d204b' },
  { idx: 14, name: 'eep_fix',     relOff: 0x01DE0400, bytes:   131072, flashAddr: 0x02040000, enc: 3, lock: 'HW_CAL',     sha256: '725b5876e98704a75d0395cb97bf7e68d4e1a2ef5014b30ea5990792074e5d04' },
  { idx: 15, name: 'eep_act_a',   relOff: 0x01E00400, bytes:     2048, flashAddr: 0x02060000, enc: 3, lock: 'HW_CAL',     sha256: '59aa79d1fdaa9ed58e3eb53b3bad24ca7301ad21fd2f967af4ec8a7c518ecf4a' },
  { idx: 16, name: 'eep_act_b',   relOff: 0x01E00C00, bytes:     2048, flashAddr: 0x02080000, enc: 3, lock: 'HW_CAL',     sha256: '59aa79d1fdaa9ed58e3eb53b3bad24ca7301ad21fd2f967af4ec8a7c518ecf4a' },
  { idx: 17, name: 'history',     relOff: 0x01E01400, bytes:   262144, flashAddr: 0x020A0000, enc: 2, lock: 'PERSIST_DB', sha256: '8a39d2abd3999ab73c34db2476849cddf303ce389b35826850f9a700589b4a90' },
  { idx: 18, name: 'lens_hist',   relOff: 0x01E41400, bytes:   393216, flashAddr: 0x020E0000, enc: 2, lock: 'PERSIST_DB', sha256: 'a6619f482fee91a315f76cdcd8705d39b6ce11077c435ccc696142e130c27762' },
  { idx: 19, name: 'music',       relOff: 0x01EA1400, bytes:  3538944, flashAddr: 0x02140000, enc: 3, lock: 'RESTRICTED', sha256: '5dcc34ae10f9d7be2150752d7fbf4e7bae58d585ea3b3eeff93e985cf557c723' },
  { idx: 20, name: 'osdover',     relOff: 0x02201400, bytes: 10485760, flashAddr: 0x024A0000, enc: 3, lock: 'RESTRICTED', sha256: 'f0305598ea9cac9ba916e5a8a6d0c4f62aad590f181b1908937676743ac15ab8' },
  { idx: 21, name: 'osddata',     relOff: 0x02C01400, bytes: 11010048, flashAddr: 0x02EA0000, enc: 3, lock: 'RESTRICTED', sha256: '9581b1d535c8f3eb20f5f51d7d33c4c5e4106a3024c0ba7bf2b231a480e29f5b' },
  { idx: 22, name: 'fileinfo',    relOff: 0x03681400, bytes:   917504, flashAddr: 0x03920000, enc: 2, lock: 'PERSIST_DB', sha256: '03cdeacb6a286652f8b3a2e4a6d6a3f81d4952762eb12b1659338722c7ab4a5b' },
  { idx: 23, name: 'ninsho_db',   relOff: 0x03761400, bytes:   655360, flashAddr: 0x03A00000, enc: 2, lock: 'PERSIST_DB', sha256: 'ff6335069b6e140eb47149d847aea80bf7e2b06bd80ae9708aa382efb3ae21ee' },
  { idx: 24, name: 'koutei_kao',  relOff: 0x03801400, bytes:   114688, flashAddr: 0x03AA0000, enc: 3, lock: 'HW_CAL',     sha256: '0fb19aef2e26fbb568abce93c300cb41b2754c6e309726c880fd11c2a1f7776d' },
  { idx: 25, name: 'wifi_info',   relOff: 0x0381D400, bytes:   131072, flashAddr: 0x03AC0000, enc: 2, lock: 'PERSIST_DB', sha256: 'fa43239bcee7b97ca62f007cc68487560a39e19f74f3dde7486db3f98df8e471' },
  { idx: 26, name: 'menu_save',   relOff: 0x0383D400, bytes:   131072, flashAddr: 0x03AE0000, enc: 2, lock: 'PERSIST_DB', sha256: 'b5a41c3758763bbec72769fab4a2533bf2db0b6312d93d25a695f9e4b9e02260' },
  { idx: 27, name: 'zboot',       relOff: 0x0385D400, bytes:     2048, flashAddr: 0x03B00000, enc: 3, lock: 'HW_CAL',     sha256: '014dad699b15c269e9905ccfbffe1f73963bbef1301298ba230bb9cf8b34fd9f' },
  { idx: 28, name: 'dtb',         relOff: 0x0385DC00, bytes:     4096, flashAddr: 0x03B00800, enc: 3, lock: 'HW_CAL',     sha256: 'f1a4d16edaadbda1940fa95994acd5d69a3e90f5c25daaa68c7151535df8e188' },
  { idx: 29, name: 'zimage',      relOff: 0x0385EC00, bytes:  2621440, flashAddr: 0x03B20000, enc: 3, lock: 'RESTRICTED', sha256: '72b6633d7f20009c5067af6faa5549d52a581c4a55915695e616d666220f7ef0' },
  { idx: 30, name: 'rootfs1',     relOff: 0x03ADEC00, bytes:  3145728, flashAddr: 0x03DA0000, enc: 3, lock: 'RESTRICTED', sha256: '4a41552e007d5048e32c542899324935c762ae8583b818712cb78b028ba49bf0' },
  { idx: 31, name: 'rootfs2',     relOff: 0x03DDEC00, bytes: 10485760, flashAddr: 0x040A0000, enc: 3, lock: 'RESTRICTED', sha256: '4121e7d7503c68d108453ece3016553f5d1ec90cf7bcc79aaf5e3b4234147215' },
  { idx: 32, name: 'usbcharge',   relOff: 0x047DEC00, bytes:   131072, flashAddr: 0x04AA0000, enc: 3, lock: 'HW_MCU',     sha256: 'fc6d177cdc31bd35c45e964617eda6c630423657c89794bccaaff2cbd31a89a7' },
  { idx: 33, name: 'ipu_data',    relOff: 0x047FEC00, bytes:   262144, flashAddr: 0x04AC0000, enc: 3, lock: 'RESTRICTED', sha256: '8a39d2abd3999ab73c34db2476849cddf303ce389b35826850f9a700589b4a90' },
  { idx: 34, name: 'ipu_code',    relOff: 0x0483EC00, bytes:    65536, flashAddr: 0x04B00000, enc: 3, lock: 'RESTRICTED', sha256: 'c8958782feff19752e0b81122b79f742d06d102343f08a2101fa4e8b1e2f572c' },
  { idx: 35, name: 'rc_data',     relOff: 0x0484EC00, bytes:   262144, flashAddr: 0x04B20000, enc: 3, lock: 'RESTRICTED', sha256: '736424438c98bbe9fde213cc237c09aff94003fa1b62bf39d80bf7a854eda718' },
  { idx: 36, name: 'rc_code',     relOff: 0x0488EC00, bytes:    65536, flashAddr: 0x04B60000, enc: 3, lock: 'RESTRICTED', sha256: 'fc306a4463c9784a2f8f7f16f473bacc6f75ae0f49a69357c8d6c2cd805918c2' },
  { idx: 37, name: 'nr_data',     relOff: 0x0489EC00, bytes:   262144, flashAddr: 0x04B80000, enc: 3, lock: 'RESTRICTED', sha256: 'e235e38856489970ba0cff0a6128391b7e56aa0f13f65ca06d2f2ce9b96ac76a' },
  { idx: 38, name: 'nr_code',     relOff: 0x048DEC00, bytes:    65536, flashAddr: 0x04BC0000, enc: 3, lock: 'RESTRICTED', sha256: '2553aa1d7cc21e0750d81b0c671abbf361acd35d69d96b9d2f6ba47c52c434cf' },
  { idx: 39, name: 'hm_c_prog',   relOff: 0x048EEC00, bytes:    65536, flashAddr: 0x04BE0000, enc: 3, lock: 'RESTRICTED', sha256: '06e44fbb2c38f7b389ff71a85dd66ebf06ad1138e2fd8f4aebf3bfc6a97a0d47' },
  { idx: 40, name: 'hm_d_prog',   relOff: 0x048FEC00, bytes:   262144, flashAddr: 0x04C00000, enc: 3, lock: 'RESTRICTED', sha256: 'dc4064303a8eab1bd7f374aa8d8df52834ace9873dce1f1087458ff2ff75beaf' },
  { idx: 41, name: 'hm_c_ddr',    relOff: 0x0493EC00, bytes:  3145728, flashAddr: 0x04C40000, enc: 3, lock: 'RESTRICTED', sha256: 'b26f3b3d07c411f1b7e641b03aec415f8ae2068edd8746b8ac71d50db143415f' },
  { idx: 42, name: 'hm_d_ddr',    relOff: 0x04C3EC00, bytes:  1048576, flashAddr: 0x04F40000, enc: 3, lock: 'RESTRICTED', sha256: 'e9688a52f4371814874321f244516d809d36d8fa16f1895b26a6e0224de734e2' },
  { idx: 43, name: 'hm_d_nw',     relOff: 0x04D3EC00, bytes:  4194304, flashAddr: 0x05040000, enc: 3, lock: 'RESTRICTED', sha256: 'd74e1f38fa7ce7a40ed49e6ffc3fd65bae70ae77eb9d37add2f896abc52897d6' },
  { idx: 44, name: 'hm_d_nw_sng', relOff: 0x0513EC00, bytes:  4194304, flashAddr: 0x05440000, enc: 3, lock: 'RESTRICTED', sha256: 'b510989f1e12fd1e6a2efbc5306b125289cb796c48e5ffefe7e4d4ce26390a50' },
  { idx: 45, name: 'hr_c_prog',   relOff: 0x0553EC00, bytes:    65536, flashAddr: 0x05840000, enc: 3, lock: 'RESTRICTED', sha256: '79ea2664e742c6a0bc7005052473c7c4f04292eaafab625b2774ffad0e8db9aa' },
  { idx: 46, name: 'hr_d_prog',   relOff: 0x0554EC00, bytes:   262144, flashAddr: 0x05860000, enc: 3, lock: 'RESTRICTED', sha256: '805be6894a099e740c4aac0931db28f2fcfa0f105b0bc3fe448c0354174cc586' },
  { idx: 47, name: 'hr_c_ddr',    relOff: 0x0558EC00, bytes:   524288, flashAddr: 0x058A0000, enc: 3, lock: 'RESTRICTED', sha256: 'd4478e26b8b7b385f5f1483bba7d4a89a51005be45c07d280ba270b9996963c6' },
];

const HARD_LOCK_TYPES = new Set(['BOOT', 'HW_CAL', 'HW_MCU', 'PERSIST_DB']);
const LOCKED_PARTITIONS = V29_STOCK_COMPONENTS.filter((c) => HARD_LOCK_TYPES.has(c.lock)); // 23 个硬锁分区

// 9 个可编辑分区运行期头魔数 / LOAD 段表校验（直接在 DRAM 解密明文中核对，防通道 4 死锁与开机自检失败）
const MAGIC_CHECKS = [
  { idx:  5, off: 0x00, bytes: Buffer.from('4c4f414414d01c0b34543c0b0070140b14d01c0b50de5b07643e6407', 'hex') }, // postboot1 28B LOAD
  { idx:  7, off: 0x00, bytes: Buffer.from('4c4f414424423d0b605bfa0b00903c0b24423d0bc4c69e07e8789f07', 'hex') }, // postboot3 28B LOAD
  { idx:  9, off: 0x00, bytes: Buffer.from('4c4f41448471120c7454220c00b0110c8471120cd03dfb0754fffb07', 'hex') }, // postboot5 28B LOAD
  { idx: 20, off: 0x00, bytes: Buffer.from('46444c20466f6e7400', 'hex') },                                         // osdover "FDL Font\0"
  { idx: 29, off: 0x24, bytes: Buffer.from('18286f01', 'hex') },                                                   // zimage ARM magic
  { idx: 30, off: 0x00, bytes: Buffer.from('68737173', 'hex') },                                                   // rootfs1 "hsqs"
  { idx: 31, off: 0x00, bytes: Buffer.from('68737173', 'hex') },                                                   // rootfs2 "hsqs"
  { idx: 43, off: 0x00, bytes: Buffer.from('43444e4e', 'hex') },                                                   // hm_d_nw "CDNN"
  { idx: 44, off: 0x00, bytes: Buffer.from('43444e4e', 'hex') },                                                   // hm_d_nw_sng "CDNN"
];

const UPDATER_GUARDS = [
  [0x0681E9A0 - PROG_BASE_LOW, 0x2901],
  [0x06867D0A - PROG_BASE_LOW, 0x8BA0],
  [0x06867D10 - PROG_BASE_LOW, 0x4281],
  [0x068C704A - PROG_BASE_LOW, 0x8B40],
  [0x068C704C - PROG_BASE_LOW, 0x2801],
];

// 52 个官方 V2.9 核心受保护区（合计 1,995,604 B，精确避让 0x063B0000..0x063B0004 4B 机身显示版本号并单独强检合法性）
const PROTECTED_REGIONS = [
  { lo: 0x06280000, hi: 0x063B0000, sha256: 'c651a8f9443a363b65ec831ba50da3550087e54ad2e2b287fbb33ce152e618c5' },
  { lo: 0x063B0004, hi: 0x063C88AE, sha256: '64b7dd938d940b5319e10948898fa7c80f54909f1d9cd877374edd57f5971ad2' },
  { lo: 0x063C88AE, hi: 0x063C9000, sha256: '137c96a01c6e09720d259618590d78a5b26926213ce7b27960ae1d187f7c3c13' },
  { lo: 0x063CA2D6, hi: 0x063CA778, sha256: 'c69820fc70f767e8d06c2ae2c444fe5d3101582861ea0d6aa2200a054522f1a3' },
  { lo: 0x063CA778, hi: 0x063CA960, sha256: '1f48102f066cd81dd740361f9ace91139219bdae73d629d2b84b9f98f913432e' },
  { lo: 0x063E374A, hi: 0x063EA750, sha256: 'e63ddbc4ddcd1ba18e8879b77ec46f0332653443d0168d343a983e5a3f32d007' },
  { lo: 0x06403540, hi: 0x06407820, sha256: '4efd122bc2826f6fa11273f20a70b9b9209f4676303fc02b8d0e59e7a43ad893' },
  { lo: 0x0640FDC8, hi: 0x064100B4, sha256: 'b499e7c8c47821ee7723b170682533165af6d255d527d54048e2d990f089fe16' },
  { lo: 0x06415B30, hi: 0x0641BA00, sha256: '64a055938d629b231ec31e1a4a4aeea67d67b26511d94fdf997f3f921999717d' },
  { lo: 0x0641DC4E, hi: 0x06423400, sha256: '748bf906226df7372a182185c4b8528359395105b94250eafa689d7a8d6ca50a' },
  { lo: 0x06426004, hi: 0x06433350, sha256: '95678cc28f0cc15e57b036427a7ef1e49eb40e500d7d8e98a4a9cae96baacb08' },
  { lo: 0x06469E08, hi: 0x06469F28, sha256: '54d25214dd69547b4b00cbd9a922407994beaa217bf1af13701ac3e1b899519a' },
  { lo: 0x0648F380, hi: 0x0648F620, sha256: '8eb811482ad553482f522c21ffe905353f5dad83431b647253672f0d707a4b24' },
  { lo: 0x06500780, hi: 0x06500820, sha256: 'ecd4c160d23dd0316216ecd0e1acc8d2b5c8248198e1fa0ad11daded7ed41356' },
  { lo: 0x06535968, hi: 0x06535A00, sha256: 'b4d0c06c33d3f8b76e6a46980f25250ec8037eb34c1c4f2ce94720106118e95b' },
  { lo: 0x065439C0, hi: 0x06549620, sha256: '7a8221f7ca6ffe386a462c6c187138bcfaf05916cd85bcfdcf752d5375c72a11' },
  { lo: 0x06549D20, hi: 0x06549E80, sha256: '5cf4065819f81996f8a5101ca94eaa5158e52c1fb7b5cd7a22955fdb485113e5' },
  { lo: 0x06554D72, hi: 0x06554DA0, sha256: 'bc495b63d01bebf0e47a2625dac1ece73b9725daa9b692e322d8b65ab74cb0c8' },
  { lo: 0x065C6C60, hi: 0x065C6CE0, sha256: 'f5c618efb0e2f7fa34febbef68b39f0e3b149fce52abb7dc86ba03398e4c458b' },
  { lo: 0x065D2F20, hi: 0x065D4480, sha256: '5730a2f549ad23dd37898de7f500863b01eae09885def9e1abec11e322a569ff' },
  { lo: 0x065DD080, hi: 0x065DD180, sha256: '710abde900a53087b162bed8fb33edabc76d1af30e1cd1ff0ad9379492b634a3' },
  { lo: 0x066806C0, hi: 0x06680740, sha256: '4f30b415e7dfcb3f59515100b20992f8ccf7c102de6849150b213082b494259e' },
  { lo: 0x066BDD24, hi: 0x066BDDF0, sha256: '8998df176f4806967bba838608d14d83a5c074bbde72e2dd678278a53d6eb002' },
  { lo: 0x066C1A60, hi: 0x066C2670, sha256: 'c19c075284a19a10b8a6dd98d0e8d39255d23599076ada20984d7ad68c833cdb' },
  { lo: 0x067076D4, hi: 0x067076E4, sha256: 'ceef95c02c345e381841886d47c1e4a21ac9900108d0ea34dafee3aa2a9b17d6' },
  { lo: 0x0672D660, hi: 0x0672D6C0, sha256: '2ed209dd9134ce533d532d258fb3ed35ab71974e942a9a255627d9b3a67f791d' },
  { lo: 0x067DA140, hi: 0x067DC2A0, sha256: '0fb0581d9e6383ddf31aa9af82463dadaa8b5f596eabc392497ff21157c4531a' },
  { lo: 0x067FF130, hi: 0x067FF180, sha256: 'f6a3843e1847b8d627cbebbda7a8af77e649a31ffd29ed1723c9e350237d8888' },
  { lo: 0x068096DA, hi: 0x06809B30, sha256: 'e1875715cd1ad2e16b390b4238221e90a38ea5212796ccb5b62304f89b540bb9' },
  { lo: 0x0681E84E, hi: 0x0681E9A2, sha256: 'f3e3f3cd2db76530d79099983f3e855696d731a10f59667080d4fe5c3fa98448' },
  { lo: 0x0681E9A4, hi: 0x0681E9DE, sha256: '3b53846a3e314f6dbc109128851fb867b13fb165d0e6eb589b57cb09408e9457' },
  { lo: 0x0681E9E0, hi: 0x0681EA00, sha256: '4bafa470fbb70ba1ba079912d6f6472aa2c333044397b8247179d1dd55ecef21' },
  { lo: 0x06832104, hi: 0x06832650, sha256: '0d1ed3026744336d88cc9f799b3a92bcad2e134c92ee1ea3aae399c651a0e57a' },
  { lo: 0x06844438, hi: 0x068444CC, sha256: '81f3e239844941a027a492ccd1e5a7055c6c7a3a5dedaa949a2a8e3fceea73c9' },
  { lo: 0x06854F7C, hi: 0x06855660, sha256: '9a80b9016aa9ae2749a0496f890bdebe9676bea0bfcd959c4955ec828b4eebbf' },
  { lo: 0x068604FE, hi: 0x06860A90, sha256: 'f4cdd0529d70699670af6477879b103f421141b9447da4c26fee2786e9121fed' },
  { lo: 0x06867476, hi: 0x06867D12, sha256: '4e41fe527c47264b7353e61a9e03c08d827db01e44f4d67d334b4b766b7980ae' },
  { lo: 0x06867D14, hi: 0x06867EC0, sha256: '3aec4e436ff49d801d3805dd5b795d0a65f4120444ff3fd814aae777ea9ba5dd' },
  { lo: 0x06878F60, hi: 0x06878FC0, sha256: 'b29a0914d9def7fc4d9b46cd8d6e3bd657d9860a117992643a5bed65c4c21c92' },
  { lo: 0x068C0400, hi: 0x068C0928, sha256: 'eb7259b27fcbd7cb2878a18924018d7c3fac00193bc9ccb06bb5cdf750b9ed50' },
  { lo: 0x068C3264, hi: 0x068C38EC, sha256: '8ee849d3ce09cd2a3fe923a2a9f7bddd895934252bfec541a7a558f2bc08085b' },
  { lo: 0x068C697C, hi: 0x068C704E, sha256: '5cf0b6b6ee81afbb3e95de26fb5a06a6a9cb9034007e0f8cdd82678f36ed80bf' },
  { lo: 0x068C7098, hi: 0x068C7274, sha256: 'e6561e2b9a998de33ff19326d1f640e60129d468feb440e919a1253d760d9988' },
  { lo: 0x068C7278, hi: 0x068C7388, sha256: '1c817df3135026adfb1416c073a541dd0bfd5e8a4e8fca74c0271815590980ba' },
  { lo: 0x068E4684, hi: 0x068F9CFC, sha256: '6592e67d318cc367be40dc18a612bd30bef80b290306f80768252c2a3fc17f9a' },
  { lo: 0x06F0D9D8, hi: 0x06F0DCF0, sha256: 'b1628d3e264c6fc3cc2703a6f7f72f8ebee0c7c8fff1f696da4b994e49404f81' },
  { lo: 0x06F48EB0, hi: 0x06F49900, sha256: '6095e7253109e129210dd7a37fdb55c683c1e1b90d9038a46fc8fcaaea0b05e6' },
  { lo: 0x06F503DC, hi: 0x06F50654, sha256: '6e55c5ad0ca27d2b07f8fd3d244180301d987bff0c5109ac16aa3aa7116b7c7c' },
  { lo: 0x06F526B0, hi: 0x06F52D70, sha256: 'f615ecc661d594c8f38e080a599233fc55e623ab924e7480fc2d61c469185e4d' },
  { lo: 0x06F53700, hi: 0x06F538C0, sha256: '1d207a2ae65f1e9e93f5f2d0f5b6e28982d9b6490b53cb064924dde5c92b74ed' },
  { lo: 0x070879B8, hi: 0x07089500, sha256: '615f12da909dd55ea2b9ef413ba8416cb469e3e829b02fab610ee3726a34ded8' },
  { lo: 0x07089800, hi: 0x070DC95C, sha256: 'ce176f9a65d896ed2bd4a40282ce1716bf2b65b00f0e0ddc34589192fc557a09' },
];

const REQUIRED_SWITCHES = [
  [0x068C704E - PROG_BASE_LOW, 0xE023], // 关闭 ECDSA 验签并保留逐组件 SHA-256
  [0x0681E9A2 - PROG_BASE_LOW, 0xBF00], // 解除服务模式/菜单固件更新按钮变灰
  [0x06867D12 - PROG_BASE_LOW, 0xBF00], // 解除底层 UPD 版本递增限制
];

// ============================================================================
// 5-Round AES-128-CBC 加密与解密引擎
// ============================================================================
const SBOX = new Uint8Array([
  0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
  0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
  0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
  0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
  0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
  0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
  0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
  0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
  0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
  0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
  0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
  0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
  0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
  0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
  0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
  0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16,
]);
const INV_SBOX = new Uint8Array(256);
for (let i = 0; i < 256; i++) INV_SBOX[SBOX[i]] = i;
const RCON = [0x01, 0x02, 0x04, 0x08, 0x10];
const xtime = (a) => ((a << 1) ^ ((a & 0x80) ? 0x1b : 0)) & 0xff;
function gmul(a, b) {
  let r = 0;
  for (let i = 0; i < 8; i++) { if (b & 1) r ^= a; a = xtime(a); b >>= 1; }
  return r;
}
const Te0 = new Uint32Array(256), Te1 = new Uint32Array(256), Te2 = new Uint32Array(256), Te3 = new Uint32Array(256);
const Td0 = new Uint32Array(256), Td1 = new Uint32Array(256), Td2 = new Uint32Array(256), Td3 = new Uint32Array(256);
for (let i = 0; i < 256; i++) {
  const s = SBOX[i], s2 = xtime(s), s3 = s2 ^ s;
  Te0[i] = ((s2 << 24) | (s << 16) | (s << 8) | s3) >>> 0;
  Te1[i] = ((s3 << 24) | (s2 << 16) | (s << 8) | s) >>> 0;
  Te2[i] = ((s << 24) | (s3 << 16) | (s2 << 8) | s) >>> 0;
  Te3[i] = ((s << 24) | (s << 16) | (s3 << 8) | s2) >>> 0;
  const inv = INV_SBOX[i];
  const e = gmul(inv, 0x0e), b = gmul(inv, 0x0b), d = gmul(inv, 0x0d), n = gmul(inv, 0x09);
  Td0[i] = ((e << 24) | (n << 16) | (d << 8) | b) >>> 0;
  Td1[i] = ((b << 24) | (e << 16) | (n << 8) | d) >>> 0;
  Td2[i] = ((d << 24) | (b << 16) | (e << 8) | n) >>> 0;
  Td3[i] = ((n << 24) | (d << 16) | (b << 8) | e) >>> 0;
}
function expandKey5(keyBuf) {
  const rk = new Uint32Array(24);
  for (let i = 0; i < 4; i++) rk[i] = keyBuf.readUInt32BE(i * 4);
  for (let r = 0; r < 5; r++) {
    let t = rk[r * 4 + 3];
    t = ((SBOX[(t >>> 16) & 0xff] << 24) | (SBOX[(t >>> 8) & 0xff] << 16) | (SBOX[t & 0xff] << 8) | SBOX[(t >>> 24) & 0xff]) >>> 0;
    t = (t ^ (RCON[r] << 24)) >>> 0;
    rk[(r + 1) * 4 + 0] = (rk[r * 4 + 0] ^ t) >>> 0;
    rk[(r + 1) * 4 + 1] = (rk[r * 4 + 1] ^ rk[(r + 1) * 4 + 0]) >>> 0;
    rk[(r + 1) * 4 + 2] = (rk[r * 4 + 2] ^ rk[(r + 1) * 4 + 1]) >>> 0;
    rk[(r + 1) * 4 + 3] = (rk[r * 4 + 3] ^ rk[(r + 1) * 4 + 2]) >>> 0;
  }
  return rk;
}
function invMixWord(w) {
  const b0 = (w >>> 24) & 0xff, b1 = (w >>> 16) & 0xff, b2 = (w >>> 8) & 0xff, b3 = w & 0xff;
  return (((gmul(b0,14)^gmul(b1,11)^gmul(b2,13)^gmul(b3,9)) << 24) |
          ((gmul(b0,9)^gmul(b1,14)^gmul(b2,11)^gmul(b3,13)) << 16) |
          ((gmul(b0,13)^gmul(b1,9)^gmul(b2,14)^gmul(b3,11)) << 8) |
          (gmul(b0,11)^gmul(b1,13)^gmul(b2,9)^gmul(b3,14))) >>> 0;
}
function makeDecKeys5(rk) {
  const drk = new Uint32Array(24);
  for (let i = 0; i < 4; i++) drk[i] = rk[20 + i];
  for (let r = 1; r <= 4; r++) for (let i = 0; i < 4; i++) drk[r * 4 + i] = invMixWord(rk[(5 - r) * 4 + i]);
  for (let i = 0; i < 4; i++) drk[20 + i] = rk[i];
  return drk;
}
function aes5CbcEncrypt(plain, keyBuf, ivBuf) {
  const rk = expandKey5(keyBuf);
  const out = Buffer.allocUnsafe(plain.length);
  let c0 = ivBuf.readUInt32BE(0), c1 = ivBuf.readUInt32BE(4), c2 = ivBuf.readUInt32BE(8), c3 = ivBuf.readUInt32BE(12);
  for (let off = 0; off < plain.length; off += 16) {
    let s0 = (plain.readUInt32BE(off) ^ c0 ^ rk[0]) >>> 0;
    let s1 = (plain.readUInt32BE(off + 4) ^ c1 ^ rk[1]) >>> 0;
    let s2 = (plain.readUInt32BE(off + 8) ^ c2 ^ rk[2]) >>> 0;
    let s3 = (plain.readUInt32BE(off + 12) ^ c3 ^ rk[3]) >>> 0;
    for (let r = 1; r <= 4; r++) {
      const b = r * 4;
      const t0 = (Te0[s0 >>> 24] ^ Te1[(s1 >>> 16) & 0xff] ^ Te2[(s2 >>> 8) & 0xff] ^ Te3[s3 & 0xff] ^ rk[b]) >>> 0;
      const t1 = (Te0[s1 >>> 24] ^ Te1[(s2 >>> 16) & 0xff] ^ Te2[(s3 >>> 8) & 0xff] ^ Te3[s0 & 0xff] ^ rk[b + 1]) >>> 0;
      const t2 = (Te0[s2 >>> 24] ^ Te1[(s3 >>> 16) & 0xff] ^ Te2[(s0 >>> 8) & 0xff] ^ Te3[s1 & 0xff] ^ rk[b + 2]) >>> 0;
      const t3 = (Te0[s3 >>> 24] ^ Te1[(s0 >>> 16) & 0xff] ^ Te2[(s1 >>> 8) & 0xff] ^ Te3[s2 & 0xff] ^ rk[b + 3]) >>> 0;
      s0 = t0; s1 = t1; s2 = t2; s3 = t3;
    }
    c0 = (((SBOX[s0 >>> 24] << 24) | (SBOX[(s1 >>> 16) & 0xff] << 16) | (SBOX[(s2 >>> 8) & 0xff] << 8) | SBOX[s3 & 0xff]) ^ rk[20]) >>> 0;
    c1 = (((SBOX[s1 >>> 24] << 24) | (SBOX[(s2 >>> 16) & 0xff] << 16) | (SBOX[(s3 >>> 8) & 0xff] << 8) | SBOX[s0 & 0xff]) ^ rk[21]) >>> 0;
    c2 = (((SBOX[s2 >>> 24] << 24) | (SBOX[(s3 >>> 16) & 0xff] << 16) | (SBOX[(s0 >>> 8) & 0xff] << 8) | SBOX[s1 & 0xff]) ^ rk[22]) >>> 0;
    c3 = (((SBOX[s3 >>> 24] << 24) | (SBOX[(s0 >>> 16) & 0xff] << 16) | (SBOX[(s1 >>> 8) & 0xff] << 8) | SBOX[s2 & 0xff]) ^ rk[23]) >>> 0;
    out.writeUInt32BE(c0, off); out.writeUInt32BE(c1, off + 4); out.writeUInt32BE(c2, off + 8); out.writeUInt32BE(c3, off + 12);
  }
  return out;
}
function aes5CbcDecrypt(cipher, keyBuf, ivBuf) {
  const drk = makeDecKeys5(expandKey5(keyBuf));
  const out = Buffer.allocUnsafe(cipher.length);
  let p0 = ivBuf.readUInt32BE(0), p1 = ivBuf.readUInt32BE(4), p2 = ivBuf.readUInt32BE(8), p3 = ivBuf.readUInt32BE(12);
  for (let off = 0; off < cipher.length; off += 16) {
    const c0 = cipher.readUInt32BE(off), c1 = cipher.readUInt32BE(off + 4), c2 = cipher.readUInt32BE(off + 8), c3 = cipher.readUInt32BE(off + 12);
    let s0 = (c0 ^ drk[0]) >>> 0, s1 = (c1 ^ drk[1]) >>> 0, s2 = (c2 ^ drk[2]) >>> 0, s3 = (c3 ^ drk[3]) >>> 0;
    for (let r = 1; r <= 4; r++) {
      const b = r * 4;
      const t0 = (Td0[s0 >>> 24] ^ Td1[(s3 >>> 16) & 0xff] ^ Td2[(s2 >>> 8) & 0xff] ^ Td3[s1 & 0xff] ^ drk[b]) >>> 0;
      const t1 = (Td0[s1 >>> 24] ^ Td1[(s0 >>> 16) & 0xff] ^ Td2[(s3 >>> 8) & 0xff] ^ Td3[s2 & 0xff] ^ drk[b + 1]) >>> 0;
      const t2 = (Td0[s2 >>> 24] ^ Td1[(s1 >>> 16) & 0xff] ^ Td2[(s0 >>> 8) & 0xff] ^ Td3[s3 & 0xff] ^ drk[b + 2]) >>> 0;
      const t3 = (Td0[s3 >>> 24] ^ Td1[(s2 >>> 16) & 0xff] ^ Td2[(s1 >>> 8) & 0xff] ^ Td3[s0 & 0xff] ^ drk[b + 3]) >>> 0;
      s0 = t0; s1 = t1; s2 = t2; s3 = t3;
    }
    out.writeUInt32BE((((INV_SBOX[s0 >>> 24] << 24) | (INV_SBOX[(s3 >>> 16) & 0xff] << 16) | (INV_SBOX[(s2 >>> 8) & 0xff] << 8) | INV_SBOX[s1 & 0xff]) ^ drk[20] ^ p0) >>> 0, off);
    out.writeUInt32BE((((INV_SBOX[s1 >>> 24] << 24) | (INV_SBOX[(s0 >>> 16) & 0xff] << 16) | (INV_SBOX[(s3 >>> 8) & 0xff] << 8) | INV_SBOX[s2 & 0xff]) ^ drk[21] ^ p1) >>> 0, off + 4);
    out.writeUInt32BE((((INV_SBOX[s2 >>> 24] << 24) | (INV_SBOX[(s1 >>> 16) & 0xff] << 16) | (INV_SBOX[(s0 >>> 8) & 0xff] << 8) | INV_SBOX[s3 & 0xff]) ^ drk[22] ^ p2) >>> 0, off + 8);
    out.writeUInt32BE((((INV_SBOX[s3 >>> 24] << 24) | (INV_SBOX[(s2 >>> 16) & 0xff] << 16) | (INV_SBOX[(s1 >>> 8) & 0xff] << 8) | INV_SBOX[s0 & 0xff]) ^ drk[23] ^ p3) >>> 0, off + 12);
    p0 = c0; p1 = c1; p2 = c2; p3 = c3;
  }
  return out;
}

// ============================================================================
// 符号化 ARMv7 Thumb-2 汇编器（生成机内 Safe-To-Flash 硬门禁 v2 载荷）
// ============================================================================
function encodeBW(src, tgt) {
  const disp = tgt - (src + 4);
  if ((disp & 1) !== 0 || disp < -(1 << 24) || disp >= (1 << 24)) {
    throw new Error(`B.W out of range: 0x${src.toString(16)} -> 0x${tgt.toString(16)}`);
  }
  const val = disp & 0x1FFFFFF;
  const s = (val >> 24) & 1, i1 = (val >> 23) & 1, i2 = (val >> 22) & 1;
  const hw1 = 0xF000 | (s << 10) | ((val >> 12) & 0x3FF);
  const hw2 = 0x9000 | ((1 ^ s ^ i1) << 13) | ((1 ^ s ^ i2) << 11) | ((val >> 1) & 0x7FF);
  const b = Buffer.alloc(4);
  b.writeUInt16LE(hw1, 0); b.writeUInt16LE(hw2, 2);
  return b;
}

function encodeBCondW(src, tgt, cond) {
  // Thumb-2 B<cond>.W (Encoding T3): 11110 S cond[3:0] imm6 | 10 J1 0 J2 imm11
  const disp = tgt - (src + 4);
  if ((disp & 1) !== 0 || disp < -(1 << 20) || disp >= (1 << 20)) {
    throw new Error(`B<cond>.W out of range: 0x${src.toString(16)} -> 0x${tgt.toString(16)}`);
  }
  const val = disp & 0x1FFFFF;
  const s = (val >> 20) & 1;
  const j2 = (val >> 19) & 1;
  const j1 = (val >> 18) & 1;
  const imm6 = (val >> 12) & 0x3F;
  const imm11 = (val >> 1) & 0x7FF;
  const hw1 = 0xF000 | (s << 10) | ((cond & 0xF) << 6) | imm6;
  const hw2 = 0x8000 | (j1 << 13) | (j2 << 11) | imm11;
  const b = Buffer.alloc(4);
  b.writeUInt16LE(hw1, 0); b.writeUInt16LE(hw2, 2);
  return b;
}

function buildInCameraGatePayloadV2(baseVa) {
  const bytes = [];
  const labels = new Map();
  const fixups = [];

  const curVa = () => baseVa + bytes.length;
  const emit16 = (hw) => { bytes.push(hw & 0xFF, (hw >> 8) & 0xFF); };
  const emit32 = (w) => { bytes.push(w & 0xFF, (w >> 8) & 0xFF, (w >> 16) & 0xFF, (w >>> 24) & 0xFF); };
  const emitW = (hw1, hw2) => { emit16(hw1); emit16(hw2); };
  const emitBuf = (buf) => { for (const x of buf) bytes.push(x); };
  const label = (name) => { labels.set(name, curVa()); };
  const align4 = () => { while (bytes.length % 4 !== 0) emit16(0xBF00); };

  const ldrLit = (rt, sym) => {
    const pos = bytes.length;
    fixups.push({ kind: 'ldr_pc', pos, va: curVa(), rt, sym });
    emit16(0x4800 | (rt << 8));
  };
  const bCond = (cond, sym) => {
    const pos = bytes.length;
    fixups.push({ kind: 'bcond_w', pos, va: curVa(), cond, sym });
    emitW(0, 0);
  };
  const beq = (sym) => bCond(0, sym); // EQ
  const bne = (sym) => bCond(1, sym); // NE
  const bhi = (sym) => bCond(8, sym); // HI (unsigned >)
  const bwAbs = (targetVa) => emitBuf(encodeBW(curVa(), targetVa));

  // 16-bit Thumb helpers
  const movsImm = (rd, imm8) => emit16(0x2000 | (rd << 8) | (imm8 & 0xFF));
  const cmpImm  = (rn, imm8) => emit16(0x2800 | (rn << 8) | (imm8 & 0xFF));
  const addsImm = (rd, imm8) => emit16(0x3000 | (rd << 8) | (imm8 & 0xFF));
  const subsImm = (rd, imm8) => emit16(0x3800 | (rd << 8) | (imm8 & 0xFF));
  const lslsImm = (rd, rm, imm5) => emit16(0x0000 | ((imm5 & 0x1F) << 6) | (rm << 3) | rd);
  const lsrsImm = (rd, rm, imm5) => emit16(0x0800 | ((imm5 & 0x1F) << 6) | (rm << 3) | rd);
  const andsReg = (rdn, rm) => emit16(0x4000 | (rm << 3) | rdn);
  const ldrImm  = (rt, rn, off) => emit16(0x6800 | (((off >> 2) & 0x1F) << 6) | (rn << 3) | rt);
  const ldrSp   = (rt, off) => emit16(0x9800 | (rt << 8) | ((off >> 2) & 0xFF));
  const cmpReg  = (rn, rm) => emit16(0x4280 | (rm << 3) | rn);
  const mulsReg = (rdm, rn) => emit16(0x4340 | (rn << 3) | rdm);
  const movHi   = (rd, rm) => emit16(0x4600 | (((rd >> 3) & 1) << 7) | ((rm & 0xF) << 3) | (rd & 7));
  const addHi   = (rdn, rm) => emit16(0x4400 | (((rdn >> 3) & 1) << 7) | ((rm & 0xF) << 3) | (rdn & 7));
  const blxReg  = (rm) => emit16(0x4780 | ((rm & 0xF) << 3));

  // 32-bit Thumb-2 helpers
  const addRegW = (rd, rn, rm) => emitW(0xEB00 | rn, (rd << 8) | rm);
  const addwImm = (rd, rn, imm12) => {
    const i = (imm12 >> 11) & 1, imm3 = (imm12 >> 8) & 7, imm8 = imm12 & 0xFF;
    emitW(0xF200 | (i << 10) | rn, (imm3 << 12) | (rd << 8) | imm8);
  };
  const ldrImmW = (rt, rn, imm12) => emitW(0xF8D0 | rn, (rt << 12) | (imm12 & 0xFFF));
  const ldrRegW = (rt, rn, rm) => emitW(0xF850 | rn, (rt << 12) | rm);
  const ldrhImmW = (rt, rn, imm12) => emitW(0xF8B0 | rn, (rt << 12) | (imm12 & 0xFFF));
  const ldrhRegW = (rt, rn, rm) => emitW(0xF830 | rn, (rt << 12) | rm);

  // ==========================================================================
  // 入口: s5_safe_flash_gate_v2 @ 0x070F8000 (由 0x068C7274 B.W 跳入)
  // ==========================================================================
  label('entry');
  // 调用栈直通检测（r0/r1/r2/r3/APSR 在 0x068C7274 均为死寄存器）:
  //   0x068C6DFA 帧长 0x140 (sub sp,#0x114 + push 11 regs), 其 LR 位于 [sp + 0x13C]：
  //     - 0x068C749B (0x068C73D0 附件 UPD v2 解包器，不触碰机身 NAND) ==> 直接放行！
  //     - 0x068675B3 (0x0686749E 机身更新引擎，帧长 0x190，上层 LR 在 [sp + 0x2CC])：
  //         • 通道 4 (0x063CA890: bl #0x686749e) -> 0x063CA895  ==> 直接跳过本门禁，无限制放行！
  //         • 常规菜单 (0x0681E8EC: bl #0x686749e) -> 0x0681E8F1 ==> 进入完整 v2 门禁校验！
  ldrImmW(0, 13, 0x13C);           // r0 = [sp, #0x13C] (0x068C6DFA saved LR)
  lslsImm(0, 0, 1);                // 清除 bit31（兼容低/高 VA 别名）
  lsrsImm(0, 0, 1);
  ldrLit(1, 'lit_lr_acc');         // 0x068C749B (附件 UPD v2 解包器)
  cmpReg(0, 1);
  beq('fast_pass');
  ldrLit(1, 'lit_lr_upd');         // 0x068675B3 (机身更新引擎)
  cmpReg(0, 1);
  bne('run_gate');
  ldrImmW(0, 13, 0x2CC);           // r0 = [sp, #0x2CC] (0x0686749E saved LR)
  lslsImm(0, 0, 1);
  lsrsImm(0, 0, 1);
  ldrLit(1, 'lit_lr_ch4');         // 0x063CA895 (通道 4 盲刷路径)
  cmpReg(0, 1);
  bne('run_gate');
  // 命中通道 4 或附件 UPD v2：直接补执行原指令回 0x068C7278，不经过本门禁任何限制！
  label('fast_pass');
  ldrSp(0, 0x104);                 // ldr r0, [sp, #0x104] (orig @ 0x068C7274)
  movsImm(3, 0x64);                // movs r3, #0x64       (orig @ 0x068C7276)
  bwAbs(HOOK_PASS_CONT_VA);        // b.w 0x068C7278

  label('run_gate');
  ldrSp(0, 0xE8);                  // r0 = [sp, #0xE8] = in-DRAM base (file 0x200)
  ldrSp(1, 0x104);                 // r1 = [sp, #0x104] = tbl (file 0x2E8 = &count)
  emitW(0xE92D, 0x5FF0);           // push.w {r4-r11, ip, lr} (40 B)
  emit16(0xB088);                  // sub sp, #0x20 (32 B digest buffer @ sp; 8B aligned)
  movHi(4, 0);                     // r4 = base
  movHi(5, 1);                     // r5 = tbl

  // 0. 校验 tbl == base + 0xE8（防止基址/表指针错位）
  addwImm(0, 4, 0xE8);
  cmpReg(0, 5);
  bne('fail_exit');

  // 1. 校验 DRAM 内层头 0x2A0..0x2EC（含 fmt_ver==0x200、MC801、hdr[0x20..0x23]==0x00010004、count==48）
  // 1a. 0x2A0..0x2BB (base + 0xA0, 28 B)
  addwImm(0, 4, 0xA0);
  ldrLit(1, 'lit_hdr_a');
  movsImm(2, 28);
  ldrLit(3, 'lit_memcmp');
  blxReg(3);
  cmpImm(0, 0);
  bne('fail_exit');

  // 1b. 0x2C0..0x2EB (base + 0xC0, 44 B: 0x00010004, build_id, crc_alg=3, enc_alg=3, 0x200, len, 0x1400, total, count=48)
  addwImm(0, 4, 0xC0);
  ldrLit(1, 'lit_hdr_b');
  movsImm(2, 44);
  ldrLit(3, 'lit_memcmp');
  blxReg(3);
  cmpImm(0, 0);
  bne('fail_exit');

  // 1c. 校验 BCD 版本 (base + 0xBC == base + 0xBE, 非零, 且 4 个半字节均为合法 0..9 BCD)
  ldrhImmW(0, 4, 0xBC);
  ldrhImmW(1, 4, 0xBE);
  cmpReg(0, 1);
  bne('fail_exit');
  cmpImm(0, 0);
  beq('fail_exit');
  movsImm(1, 4);
  label('loop_bcd');
  movsImm(2, 0x0F);
  andsReg(2, 0);
  cmpImm(2, 9);
  bhi('fail_exit');
  lsrsImm(0, 0, 4);
  subsImm(1, 1);
  bne('loop_bcd');

  // 2. 校验全 48 组件不可变元数据（name[12] + rel_off + size + flash_addr + enc = 28 B）及 rsv[16] == 0
  addwImm(8, 5, 4);                // r8 = &entry[0]
  ldrLit(6, 'lit_meta_tbl');       // r6 = &STOCK_META_48x28
  movsImm(7, 48);
  label('loop_meta');
  movHi(0, 8);                     // r0 = &entry[i] (+0x00..+0x1B)
  movHi(1, 6);                     // r1 = expected 28 B
  movsImm(2, 28);
  ldrLit(3, 'lit_memcmp');
  blxReg(3);
  cmpImm(0, 0);
  bne('fail_exit');
  addwImm(0, 8, 0x4C);             // r0 = &entry[i].rsv[0]
  ldrLit(1, 'lit_zero16');
  movsImm(2, 16);
  ldrLit(3, 'lit_memcmp');
  blxReg(3);
  cmpImm(0, 0);
  bne('fail_exit');
  addwImm(8, 8, 0x5C);
  addsImm(6, 28);
  subsImm(7, 1);
  bne('loop_meta');

  // 3. 校验 23 个硬锁分区（BOOT / HW_CAL / HW_MCU / PERSIST_DB）明文 SHA-256 与官方 V2.9 一致
  ldrLit(6, 'lit_part_tbl');       // r6 = &LOCKED_PART_23 (每项 36 B: idx + sha256[32])
  movsImm(7, LOCKED_PARTITIONS.length);
  label('loop_part');
  ldrImm(0, 6, 0);                 // idx
  movsImm(1, 0x5C);
  mulsReg(0, 1);
  addsImm(0, 4);
  addRegW(8, 5, 0);                // r8 = &entry[idx]
  addwImm(0, 8, 0x1C);             // entry[idx].sha256
  addwImm(1, 6, 4);                // expected sha256
  movsImm(2, 32);
  ldrLit(3, 'lit_memcmp');
  blxReg(3);
  cmpImm(0, 0);
  bne('fail_exit');
  addsImm(6, 36);
  subsImm(7, 1);
  bne('loop_part');

  // 4. 校验 9 个可编辑分区运行期头魔数 / LOAD 段表（防事件 125 死锁通道 4 与开机自检失败）
  ldrLit(6, 'lit_magic_tbl');      // 每项 40 B: { idx, byte_off, len, expected[28] }
  movsImm(7, MAGIC_CHECKS.length);
  label('loop_magic');
  ldrImm(0, 6, 0);                 // idx
  movsImm(1, 0x5C);
  mulsReg(0, 1);
  addsImm(0, 4);
  addRegW(8, 5, 0);                // r8 = &entry[idx]
  ldrImmW(0, 8, 0x0C);             // entry[idx].rel_off
  addHi(0, 4);                     // base + rel_off
  ldrImm(1, 6, 4);                 // byte_off
  addHi(0, 1);                     // base + rel_off + byte_off
  addwImm(1, 6, 12);               // expected bytes
  ldrImm(2, 6, 8);                 // len
  ldrLit(3, 'lit_memcmp');
  blxReg(3);
  cmpImm(0, 0);
  bne('fail_exit');
  addsImm(6, 40);
  subsImm(7, 1);
  bne('loop_magic');

  // 5. 定位 DRAM 中已解密的 [3] 03_program.bin (entry[3] 元数据已在步骤 2 锁死)
  addwImm(8, 5, 0x118);            // &entry[3] = tbl + 4 + 3*0x5C
  ldrImmW(0, 8, 0x0C);             // entry[3].rel_off (0x00017C00)
  addRegW(9, 4, 0);                // r9 = prog_dram_ptr

  // 6. 校验 5 处官方 V2.9 更新器结构守卫
  ldrLit(6, 'lit_guard_tbl');
  movsImm(7, UPDATER_GUARDS.length);
  label('loop_guard');
  ldrImm(0, 6, 0);                 // file_off
  ldrhRegW(0, 9, 0);               // *(u16*)(prog + file_off)
  ldrImm(1, 6, 4);                 // expected_u16
  cmpReg(0, 1);
  bne('fail_exit');
  addsImm(6, 8);
  subsImm(7, 1);
  bne('loop_guard');

  // 7. 实时调用松下原生 SHA-256 (0x068C3384) 校验全部 47 个核心受保护区 (1.97 MB)
  ldrLit(6, 'lit_reg_tbl');
  movsImm(7, PROTECTED_REGIONS.length);
  label('loop_reg');
  ldrImm(0, 6, 0);                 // file_off
  addHi(0, 9);                     // r0 = prog + file_off
  ldrImm(1, 6, 4);                 // r1 = len
  movHi(2, 13);                    // r2 = sp (32 B digest buffer)
  ldrLit(3, 'lit_sha256');
  blxReg(3);
  cmpImm(0, 0);
  bne('fail_exit');
  movHi(0, 13);                    // r0 = computed digest
  addwImm(1, 6, 8);                // r1 = expected sha256
  movsImm(2, 32);
  ldrLit(3, 'lit_memcmp');
  blxReg(3);
  cmpImm(0, 0);
  bne('fail_exit');
  addsImm(6, 40);
  subsImm(7, 1);
  bne('loop_reg');

  // 8. 强制校验 3 处必要开关 + 拦截已知 0x0681E9DE == 0xE009 镜头固件更新失效 Bug
  ldrLit(6, 'lit_sw_tbl');
  movsImm(7, REQUIRED_SWITCHES.length);
  label('loop_sw');
  ldrImm(0, 6, 0);                 // file_off
  ldrhRegW(0, 9, 0);               // actual_u16
  ldrImm(1, 6, 4);                 // required_u16
  cmpReg(0, 1);
  bne('fail_exit');
  addsImm(6, 8);
  subsImm(7, 1);
  bne('loop_sw');

  // 8b. 镜头/附件子固件开关白名单（0x0681E9DE 仅允许官方 0xD009 或合法修复值 0xE00A）
  ldrLit(0, 'lit_subver_off');     // 0x0681E9DE - 0x06280000
  ldrhRegW(0, 9, 0);
  ldrLit(1, 'lit_d009');           // 0x0000D009
  cmpReg(0, 1);
  beq('subver_ok');
  ldrLit(1, 'lit_e00a');           // 0x0000E00A
  cmpReg(0, 1);
  bne('fail_exit');
  label('subver_ok');

  // 8b2. 机身显示版本号校验（0x063B0000 == 0x063B0002、非零、且 <= 0x0290，允许 0x0200 Ver.2.0 便于原生过版本门回刷官方 V2.9）
  ldrLit(0, 'lit_bodyver_off');    // 0x063B0000 - 0x06280000 = 0x130000
  ldrRegW(0, 9, 0);                // r0 = (ver1 << 16) | ver0
  lsrsImm(1, 0, 16);               // r1 = ver1
  lslsImm(0, 0, 16);
  lsrsImm(0, 0, 16);               // r0 = ver0
  cmpReg(0, 1);
  bne('fail_exit');
  cmpImm(0, 0);
  beq('fail_exit');
  ldrLit(1, 'lit_0290');           // 0x00000290
  cmpReg(0, 1);
  bhi('fail_exit');

  // 8c. 共享钩子防崩守卫（不设门禁自保限制：允许移除门禁还原 41 98 64 23，也允许任意升级/替换
  //     0x070F8000 门禁，但禁止损坏 0x068C7274 指令或跳转至未写入的全 FF 空洞导致通道 4 崩溃）
  ldrLit(0, 'lit_hook_off');       // 0x068C7274 - 0x06280000
  ldrRegW(0, 9, 0);                // *(u32*)(prog + 0x647274)
  ldrLit(1, 'lit_stock_hook');     // 0x23649841 (41 98 64 23 原厂无门禁直通 -> 放行)
  cmpReg(0, 1);
  beq('pass_exit');
  ldrLit(1, 'lit_gate_bw');        // B.W 0x070F8000 (0x9EC4F030)
  cmpReg(0, 1);
  bne('fail_exit');
  ldrLit(0, 'lit_cave_off');       // 0x070F8000 - 0x06280000
  ldrRegW(0, 9, 0);                // *(u32*)(prog + 0xE78000)
  ldrLit(1, 'lit_ffffffff');       // 0xFFFFFFFF (未写入空洞 -> 拒绝)
  cmpReg(0, 1);
  beq('fail_exit');

  // 9. PASS 出口: 恢复寄存器，执行被替换的两条原指令，回到 0x068C7278 继续写盘！
  label('pass_exit');
  emit16(0xB008);                  // add sp, #0x20
  emitW(0xE8BD, 0x5FF0);           // pop.w {r4-r11, ip, lr}
  ldrSp(0, 0x104);                 // ldr r0, [sp, #0x104] (orig @ 0x068C7274)
  movsImm(3, 0x64);                // movs r3, #0x64       (orig @ 0x068C7276)
  bwAbs(HOOK_PASS_CONT_VA);        // b.w 0x068C7278

  // 10. FAIL 出口: 恢复寄存器，跳转 0x068C7236 (装载 r6=0x80000066) 零写盘安全中止！
  label('fail_exit');
  emit16(0xB008);                  // add sp, #0x20
  emitW(0xE8BD, 0x5FF0);           // pop.w {r4-r11, ip, lr}
  bwAbs(HOOK_FAIL_ABORT_VA);       // b.w 0x068C7236

  // ==========================================================================
  // 文字池 (Literal Pool, 4 字节对齐，紧随代码段确保所有 LDR PC-relative < 1020 B)
  // ==========================================================================
  align4();
  const codeEndBytes = bytes.length;
  const emitLit = (name, val) => { label(name); emit32(val); };
  emitLit('lit_lr_acc', LR_ACC_UNPACK_RET);
  emitLit('lit_lr_upd', LR_UPD_ENGINE_RET);
  emitLit('lit_lr_ch4', LR_CH4_CALLER_RET);
  emitLit('lit_memcmp', FN_MEMCMP_THUMB);
  emitLit('lit_sha256', FN_SHA256_THUMB);
  emitLit('lit_subver_off', 0x0681E9DE - PROG_BASE_LOW);
  emitLit('lit_d009', 0x0000D009);
  emitLit('lit_e00a', 0x0000E00A);
  emitLit('lit_bodyver_off', 0x063B0000 - PROG_BASE_LOW);
  emitLit('lit_0290', 0x00000290);
  emitLit('lit_hook_off', HOOK_VA - PROG_BASE_LOW);
  emitLit('lit_stock_hook', 0x23649841);
  emitLit('lit_gate_bw', encodeBW(HOOK_VA, GATE_CAVE_VA).readUInt32LE(0));
  emitLit('lit_cave_off', GATE_CAVE_VA - PROG_BASE_LOW);
  emitLit('lit_ffffffff', 0xFFFFFFFF);

  const symLitPos = {};
  const deferredLits = [
    'lit_hdr_a', 'lit_hdr_b', 'lit_zero16',
    'lit_meta_tbl', 'lit_part_tbl', 'lit_magic_tbl',
    'lit_guard_tbl', 'lit_reg_tbl', 'lit_sw_tbl',
  ];
  for (const s of deferredLits) {
    label(s);
    symLitPos[s] = bytes.length;
    emit32(0);
  }

  // ==========================================================================
  // 常量校验表（全部 4 字节对齐）
  // ==========================================================================
  align4();
  const hdrAVa = curVa();
  emitBuf(STOCK_INNER_HDR_A_28B);

  align4();
  const hdrBVa = curVa();
  emitBuf(STOCK_INNER_HDR_B_44B);

  align4();
  const zero16Va = curVa();
  emitBuf(Buffer.alloc(16, 0));

  // 全 48 组件不可变元数据表: 48 * 28 B = 1,344 B (name[12] + relOff + bytes + flashAddr + enc)
  align4();
  const metaTblVa = curVa();
  for (const c of V29_STOCK_COMPONENTS) {
    const nb = Buffer.alloc(12, 0);
    nb.write(c.name, 0, 'ascii');
    emitBuf(nb);
    emit32(c.relOff);
    emit32(c.bytes);
    emit32(c.flashAddr);
    emit32(c.enc);
  }

  // 23 硬锁分区 SHA-256 表: 23 * 36 B = 828 B
  align4();
  const partTblVa = curVa();
  for (const p of LOCKED_PARTITIONS) {
    emit32(p.idx);
    emitBuf(Buffer.from(p.sha256, 'hex'));
  }

  // 9 运行期头魔数 / LOAD 表: 9 * 40 B = 360 B
  align4();
  const magicTblVa = curVa();
  for (const m of MAGIC_CHECKS) {
    if (m.bytes.length > 28) throw new Error(`Magic check too long for idx ${m.idx}`);
    emit32(m.idx);
    emit32(m.off);
    emit32(m.bytes.length);
    const padded = Buffer.alloc(28, 0);
    m.bytes.copy(padded, 0);
    emitBuf(padded);
  }

  // 5 更新器守卫表: 5 * 8 B = 40 B
  align4();
  const guardTblVa = curVa();
  for (const [off, u16] of UPDATER_GUARDS) {
    emit32(off);
    emit32(u16);
  }

  // 47 受保护代码/数据区间表: 47 * 40 B = 1,880 B
  align4();
  const regTblVa = curVa();
  for (const r of PROTECTED_REGIONS) {
    emit32(r.lo - PROG_BASE_LOW);
    emit32(r.hi - r.lo);
    emitBuf(Buffer.from(r.sha256, 'hex'));
  }

  // 3 强制开关表: 3 * 8 B = 24 B
  align4();
  const swTblVa = curVa();
  for (const [off, reqVal] of REQUIRED_SWITCHES) {
    emit32(off);
    emit32(reqVal);
  }
  align4();

  const out = Buffer.from(bytes);
  if (baseVa + out.length > GATE_CAVE_LIMIT_VA) {
    throw new Error(`机内门禁 v2 体积超限: ${out.length} B > ${GATE_CAVE_LIMIT_VA - baseVa} B (0x070F8000..0x070FA000)`);
  }

  // 回填表指针
  out.writeUInt32LE(hdrAVa, symLitPos.lit_hdr_a);
  out.writeUInt32LE(hdrBVa, symLitPos.lit_hdr_b);
  out.writeUInt32LE(zero16Va, symLitPos.lit_zero16);
  out.writeUInt32LE(metaTblVa, symLitPos.lit_meta_tbl);
  out.writeUInt32LE(partTblVa, symLitPos.lit_part_tbl);
  out.writeUInt32LE(magicTblVa, symLitPos.lit_magic_tbl);
  out.writeUInt32LE(guardTblVa, symLitPos.lit_guard_tbl);
  out.writeUInt32LE(regTblVa, symLitPos.lit_reg_tbl);
  out.writeUInt32LE(swTblVa, symLitPos.lit_sw_tbl);

  // 回填全部指令跳转与 PC-relative LDR
  for (const fx of fixups) {
    const tgtVa = labels.get(fx.sym);
    if (tgtVa === undefined) throw new Error(`Undefined label: ${fx.sym}`);
    if (fx.kind === 'ldr_pc') {
      const pcAligned = (fx.va + 4) & ~3;
      const diff = tgtVa - pcAligned;
      if (diff < 0 || diff % 4 !== 0 || diff > 1020) {
        throw new Error(`LDR literal out of range for ${fx.sym}: diff=${diff}`);
      }
      out.writeUInt16LE(0x4800 | (fx.rt << 8) | (diff >> 2), fx.pos);
    } else if (fx.kind === 'bcond_w') {
      encodeBCondW(fx.va, tgtVa, fx.cond).copy(out, fx.pos);
    }
  }

  return { payload: out, codeBytes: codeEndBytes };
}

// ============================================================================
// 主构建与自检流程
// ============================================================================
const sha256 = (b) => crypto.createHash('sha256').update(b).digest('hex');

function isValidBcd16(v) {
  if (!Number.isInteger(v) || v <= 0 || v > 0x9999) return false;
  for (let shift = 0; shift < 16; shift += 4) {
    if (((v >> shift) & 0xF) > 9) return false;
  }
  return true;
}

function parseArgs(argv) {
  let official = path.join(REPO_ROOT, 'S5___V29.bin');
  let out = path.join(REPO_ROOT, 'S5___V29_SAFE_UPDATER.bin');
  let versionBcd = 0x0300;
  for (let i = 2; i < argv.length; i++) {
    const a = argv[i];
    if (a === '--official') {
      if (i + 1 >= argv.length || argv[i + 1].startsWith('--')) throw new Error('--official 缺少文件路径参数');
      official = argv[++i];
    } else if (a === '--out') {
      if (i + 1 >= argv.length || argv[i + 1].startsWith('--')) throw new Error('--out 缺少输出路径参数');
      out = argv[++i];
    } else if (a === '--version-bcd') {
      if (i + 1 >= argv.length) throw new Error('--version-bcd 缺少参数（必须为 0xXXXX 格式，如 0x0300）');
      const rawVer = argv[++i].trim();
      if (!/^0x[0-9]{4}$/i.test(rawVer)) {
        throw new Error(`--version-bcd 格式无效: "${rawVer}"（必须为 0xXXXX 四位十进制 BCD，例如 0x0300 或 0x0290，禁止省略 0x 前缀）`);
      }
      versionBcd = parseInt(rawVer, 16);
    } else {
      throw new Error(`未知参数: ${a}`);
    }
  }
  return { official, out, versionBcd };
}

function main() {
  const { official, out, versionBcd } = parseArgs(process.argv);
  if (!isValidBcd16(versionBcd)) {
    throw new Error(`--version-bcd 无效: ${versionBcd}（必须为非零合法 16 位 BCD，例如 0x0300）`);
  }

  console.log('========================================================================');
  console.log(' 构建 S5 V2.9 官方纯净底座 + 机内 Safe-To-Flash 硬门禁 v2 (通道 4 直通)');
  console.log('========================================================================');

  const raw = fs.readFileSync(official);
  const offSha = sha256(raw);
  if (offSha !== OFFICIAL_SHA256) {
    throw new Error(`输入文件不是官方原厂 S5___V29.bin！got=${offSha}, expected=${OFFICIAL_SHA256}`);
  }
  console.log(`[1/6] 已锁定官方原厂基线: ${official} (SHA-256 精确匹配)`);

  // 解析并解密 Component 3 (03_program.bin)
  const o3 = 0x2EC + 3 * 0x5C;
  const off3 = raw.readUInt32LE(o3 + 0x0C) + 0x200;
  const size3 = raw.readUInt32LE(o3 + 0x10);
  const sha3Stock = raw.subarray(o3 + 0x1C, o3 + 0x3C).toString('hex');
  const iv3 = raw.subarray(o3 + 0x3C, o3 + 0x4C);

  const cipherStock = raw.subarray(off3, off3 + size3);
  const progStock = aes5CbcDecrypt(cipherStock, AES5_KEY, iv3);
  if (sha256(progStock) !== sha3Stock) throw new Error('03_program.bin 解密 SHA-256 校验失败');

  const reEncCheck = aes5CbcEncrypt(progStock, AES5_KEY, iv3);
  if (!reEncCheck.equals(cipherStock)) throw new Error('5-round AES-128-CBC 加密回环测试失败');
  console.log('[2/6] AES-5 加密/解密 16.67 MB 逐字节回环自测 PASS');

  // 生成机内 Safe-To-Flash 硬门禁 v2 机器码
  const { payload: gatePayload, codeBytes } = buildInCameraGatePayloadV2(GATE_CAVE_VA);
  const gateSha = sha256(gatePayload);
  if (EXPECTED_GATE_V2_SHA256 && gateSha !== EXPECTED_GATE_V2_SHA256) {
    throw new Error(`机内门禁 v2 载荷 SHA-256 偏离预期！got=${gateSha}, expected=${EXPECTED_GATE_V2_SHA256}`);
  }
  console.log(`[3/6] 已生成机内 Safe-To-Flash 硬门禁 v2 @ 0x${GATE_CAVE_VA.toString(16).toUpperCase()} (${gatePayload.length} B: 代码 ${codeBytes} B + 官方校验表 ${gatePayload.length - codeBytes} B)`);
  console.log(`      门禁 v2 SHA-256: ${gateSha}`);

  const progNew = Buffer.from(progStock);

  // 核验 5 处官方守卫
  for (const [off, exp] of UPDATER_GUARDS) {
    if (progNew.readUInt16LE(off) !== exp) throw new Error(`守卫失配 @ off 0x${off.toString(16)}`);
  }

  // 应用 3 处必要开关（共 6 字节：关闭验签 + 解除服务模式/菜单更新变灰 + 底层版本放行）
  const patches = [
    [0x068C704E, 0xD021, 0xE023, 'pkg_skip_ecdsa_keep_sha256'],
    [0x0681E9A2, 0xD100, 0xBF00, 'ui_service_mode_update_ungray'],
    [0x06867D12, 0xDA0B, 0xBF00, 'upd_allow_any_version'],
  ];
  for (const [va, oldVal, newVal, name] of patches) {
    const off = va - PROG_BASE_LOW;
    if (progNew.readUInt16LE(off) !== oldVal) throw new Error(`预检失败 ${name} @ 0x${va.toString(16)}`);
    progNew.writeUInt16LE(newVal, off);
  }

  // 应用 0x068C7274 门禁钩子 (4 字节: 41986423 -> B.W 0x070F8000)
  const hookOff = HOOK_VA - PROG_BASE_LOW;
  if (progNew.subarray(hookOff, hookOff + 4).toString('hex') !== '41986423') {
    throw new Error('0x068C7274 原指令不符');
  }
  encodeBW(HOOK_VA, GATE_CAVE_VA).copy(progNew, hookOff);

  // 写入机内门禁 v2 到 0x070F8000 空洞（预检必须全为 0xFF）
  const caveOff = GATE_CAVE_VA - PROG_BASE_LOW;
  for (let i = 0; i < gatePayload.length; i++) {
    if (progNew[caveOff + i] !== 0xFF) throw new Error(`空洞 0x${(GATE_CAVE_VA + i).toString(16)} 非 0xFF！`);
  }
  gatePayload.copy(progNew, caveOff);

  let diffBytes = 0;
  for (let i = 0; i < progStock.length; i++) if (progStock[i] !== progNew[i]) diffBytes++;
  console.log(`[4/6] 03_program.bin 最小化修改完成: 改动 ${diffBytes} B（3 开关 6B + 1 钩子 4B + 门禁 v2 ${gatePayload.length}B），其余 47/48 分区 0 字节改动`);

  // 重新加密打包到官方容器副本
  const cipherNew = aes5CbcEncrypt(progNew, AES5_KEY, iv3);
  if (!aes5CbcDecrypt(cipherNew, AES5_KEY, iv3).equals(progNew)) throw new Error('新密文解密校验失败');

  const pkg = Buffer.from(raw);
  for (const vOff of [0x01C, 0x01E, 0x2BC, 0x2BE]) {
    if (pkg.readUInt16LE(vOff) !== 0x0290) throw new Error(`版本号预检失败 @ 0x${vOff.toString(16)}`);
    pkg.writeUInt16LE(versionBcd, vOff);
  }
  cipherNew.copy(pkg, off3);
  const sha3New = sha256(progNew);
  if (EXPECTED_PROG_V2_SHA256 && sha3New !== EXPECTED_PROG_V2_SHA256) {
    throw new Error(`03_program.bin 构建结果 SHA-256 偏离预期！got=${sha3New}, expected=${EXPECTED_PROG_V2_SHA256}`);
  }
  Buffer.from(sha3New, 'hex').copy(pkg, o3 + 0x1C);
  const crcNew = (zlib.crc32(pkg.subarray(0x200)) >>> 0);
  pkg.writeUInt32LE(crcNew, 0x40);

  const pkgSha = sha256(pkg);
  if (versionBcd === 0x0300) {
    if (EXPECTED_V300_V2_CRC32 !== null && crcNew !== EXPECTED_V300_V2_CRC32) {
      throw new Error(`默认 V3.00 外层 CRC32 偏离预期！got=0x${crcNew.toString(16).toUpperCase()}, expected=0x${EXPECTED_V300_V2_CRC32.toString(16).toUpperCase()}`);
    }
    if (EXPECTED_V300_V2_PKG_SHA256 && pkgSha !== EXPECTED_V300_V2_PKG_SHA256) {
      throw new Error(`默认 V3.00 整包 SHA-256 偏离预期！got=${pkgSha}, expected=${EXPECTED_V300_V2_PKG_SHA256}`);
    }
  }

  const tmpOut = out + '.tmp';
  fs.writeFileSync(tmpOut, pkg);
  console.log(`[5/6] 已加密写入临时镜像 (${pkg.length} B, prog SHA-256=${sha3New}, CRC32=0x${crcNew.toString(16).toUpperCase().padStart(8, '0')})`);

  console.log('[6/6] 自动触发官方 V2.9 安全门禁脚本 v2 进行验证后发布...\n');
  const verifier = path.join(__dirname, 'verify_s5_v29_flash_safety.mjs');
  try {
    execFileSync(process.execPath, [verifier, tmpOut, '--strict'], { stdio: 'inherit' });
  } catch (e) {
    fs.rmSync(tmpOut, { force: true });
    console.error('安全门禁未通过！已自动删除临时镜像，禁止发布！');
    process.exit(1);
  }

  fs.renameSync(tmpOut, out);
  console.log(`\n构建并验证通过！安全可刷入固件 v2 已输出至:\n  ${out}`);
  console.log(`  最终 SHA-256: ${pkgSha}`);
}

main();
