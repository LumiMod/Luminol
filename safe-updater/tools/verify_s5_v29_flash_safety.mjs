#!/usr/bin/env node
/**
 * Panasonic Lumix DC-S5 (MC801) 官方 V2.9 基线防变砖、防校准破坏与通道 4 安全校验工具 (v2)
 *
 * 设计原则:
 *   - 零第三方 Mod 耦合、零外部依赖（仅使用 Node.js 内置 fs / crypto / zlib）。
 *   - 100% 基于松下官方 S5 V2.9 (S5___V29.bin) 硬件与固件基线，与机内 Safe-To-Flash 硬门禁 v2 同口径：
 *       1. 容器头与结构全字段硬锁（fmt_ver==0x200、MC801 全 16B、合法 BCD、hdr[0x20..0x23]==0x00010004
 *          防破坏 Phase C 校准保活与 bit17 整片擦除、count==48、填充区全 0）。
 *       2. 全 48 分区不可变元数据硬锁（name[12] / rel_off / size / flash_addr / enc / rsv[16]==0），
 *          彻底封死 flash_addr 改写覆写校准区、name 伪造与 rel_off 重叠二次解密破坏。
 *       3. 默认严格锁住全部 47 个非 program 分区：
 *            - 23 个不可解锁硬锁分区（loader1~3, storage, postboot2/4, dram_sleep, eep_*,
 *              history, lens_hist, fileinfo, ninsho_db, koutei_kao, wifi_info, menu_save, zboot, dtb, usbcharge）
 *            - 24 个受限分区（默认拦截；仅可通过 --allow-partition <name,...> 显式白名单放行，且强制校验头魔数/LOAD 段表）
 *       4. 03_program.bin 5 处更新器守卫 + 48 个核心保护区 (1,965,678 B，覆盖 RTOS 内核/IRQ/SMP、事件 125 生产者、
 *          Phase C 校准保活与 EEPROM 管理器/哨兵表、加解密/NAND/SD 驱动、.data 镜像与 24B 活代码缺口) +
 *          3 处必检开关 + 0x0681E9DE==0xE009 Bug 拦截 + 机内硬门禁完整性校验（默认强制，支持 --allow-no-gate 显式放行原厂门禁）。
 *
 * 用法:
 *   node tools/verify_s5_v29_flash_safety.mjs <待检固件.bin> [选项]
 *
 * 选项:
 *   --strict                              将所有 WARN 也视为不通过（退出码 1）
 *   --allow-no-gate                       显式放行未安装机内硬门禁的原厂 0x068C7274 指令 (41 98 64 23)
 *   --allow-partition <p1[,p2,...]>       显式白名单允许修改指定的非硬锁分区（如 postboot3,osdover），可重复传入
 *
 * 退出码:
 *   0 = SAFE TO FLASH
 *   1 = DO NOT FLASH
 */

import fs from 'fs';
import path from 'path';
import crypto from 'crypto';
import zlib from 'zlib';

// ============================================================================
// 1. 官方松下 Lumix DC-S5 (MC801) V2.9 硬编码基线 (v2)
//    官方原包 SHA-256: b2ec4aeec209693b874df8dfdf11fc85b38fa4675b44ec554b7a167f430827e1
// ============================================================================
const EXPECTED_MODEL = 'MC801';
const EXPECTED_FILE_SIZE = 90238464;
const MAX_READ_SIZE = 200 * 1024 * 1024;
const TABLE_BASE = 0x2EC;
const ENTRY_SIZE = 0x5C;
const DATA_BASE = 0x200;
const COMPONENT_COUNT = 48;
const PROG_BASE_LOW = 0x06280000;
const GATE_CAVE_VA = 0x070F8000;
const GATE_CAVE_LIMIT_VA = 0x070FA000;
const AES5_KEY = Buffer.from('194364775255595d04e48de2b15e5c2c', 'hex');

// 官方 V2.9 容器头不可变字段（0x000..0x01B 与 0x020..0x03F）
const STOCK_HDR_A_28B = Buffer.from('5550440000020000000200004d433830310000000000000000000000', 'hex');
const STOCK_HDR_B_32B = Buffer.from('0400010050141007000000000300000000000000030000000002000000ec6005', 'hex');
const EXPECTED_FIRST_REL_OFF = 0x00001400;
const EXPECTED_DATA_TOTAL_LEN = 0x0560D800;

// 已知合法机内 Safe-To-Flash 硬门禁载荷指纹（均位于 0x070F8000）
const KNOWN_GATES = [
  { id: 'v2.2',      label: 'Safe-To-Flash 硬门禁 v2.2 (52 保护区: 补齐通道 4 活动 VFS/SDD/硬件延时底层驱动)', size: 5384, sha256: '360cba9def93f1cdf01578fd28b6705411480c98121deb14b9d5993fe375efc8', legacy: false },
  { id: 'v2.1',      label: 'Safe-To-Flash 硬门禁 v2.1 (通道 4 与附件直通 + 0x063B0000 机身显示版本校验)', size: 5224, sha256: '592421bf06e434da079623a1dba3c44259d3acd6ccdf3c3a1016778d7d9f5668', legacy: false },
  { id: 'v2',        label: 'Safe-To-Flash 硬门禁 v2 (通道 4 与附件直通，无门禁自保限制)',                  size: 5144, sha256: 'ef2559ce686d67843234b2c1ea8f4ebaf6a0fe452d1588df4466b4073b4951e1', legacy: false },
  { id: 'v1-legacy', label: 'Safe-To-Flash 硬门禁 v1 (旧版，建议升级 v2)',                                 size: 1340, sha256: '7633946aebd3b5dc166708b5920f52f97b685f8ba005a208f469c83fb3a990f1', legacy: true  },
];

// lock:
//   'BOOT'       = 核心引导与 NAND 布局锚点（loader1~3, storage，绝对不可解锁）
//   'HW_CAL'     = 休眠/工厂校准 EEPROM/开机魔数资产/Linux 引导与设备树/postboot 空桩（绝对不可解锁）
//   'HW_MCU'     = 外部 STM32 USB-PD 充电 MCU 固件（写 NAND 前直接烧录芯片，绝对不可解锁）
//   'PERSIST_DB' = 机身与用户持久化数据库（history/lens_hist/fileinfo/ninsho_db/wifi_info/menu_save，绝对不可解锁）
//   'CORE'       = 主程序 03_program.bin（允许受控修改，强制通过 47 保护区 + 5 守卫 + 开关 + 门禁校验）
//   'RESTRICTED' = 其余 24 个分区（默认严格锁定；仅可通过 --allow-partition 显式放行，且强制校验头魔数）
const HARD_LOCK_TYPES = new Set(['BOOT', 'HW_CAL', 'HW_MCU', 'PERSIST_DB']);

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

// 运行期头魔数 / LOAD 段表强校验（即使白名单允许修改分区，也绝对禁止破坏这些头！）
const V29_PARTITION_MAGIC_CHECKS = new Map([
  [5,  { label: 'postboot1 28B LOAD 头 (防事件 125 死锁通道 4)', off: 0x00, bytes: Buffer.from('4c4f414414d01c0b34543c0b0070140b14d01c0b50de5b07643e6407', 'hex') }],
  [7,  { label: 'postboot3 28B LOAD 头 (防事件 125 死锁通道 4)', off: 0x00, bytes: Buffer.from('4c4f414424423d0b605bfa0b00903c0b24423d0bc4c69e07e8789f07', 'hex') }],
  [9,  { label: 'postboot5 28B LOAD 头 (防事件 125 死锁通道 4)', off: 0x00, bytes: Buffer.from('4c4f41448471120c7454220c00b0110c8471120cd03dfb0754fffb07', 'hex') }],
  [20, { label: 'osdover "FDL Font\\0" 头 (开机 0x06867C8C 强检)', off: 0x00, bytes: Buffer.from('46444c20466f6e7400', 'hex') }],
  [29, { label: 'zimage ARM zImage 魔数 (0x016F2818)',            off: 0x24, bytes: Buffer.from('18286f01', 'hex') }],
  [30, { label: 'rootfs1 SquashFS "hsqs" 魔数',                    off: 0x00, bytes: Buffer.from('68737173', 'hex') }],
  [31, { label: 'rootfs2 SquashFS "hsqs" 魔数',                    off: 0x00, bytes: Buffer.from('68737173', 'hex') }],
  [43, { label: 'hm_d_nw "CDNN" 魔数 (0x067E087C 强检)',           off: 0x00, bytes: Buffer.from('43444e4e', 'hex') }],
  [44, { label: 'hm_d_nw_sng "CDNN" 魔数 (0x067E087C 强检)',       off: 0x00, bytes: Buffer.from('43444e4e', 'hex') }],
]);

// 官方 V2.9 03_program.bin 中 52 个核心受保护代码/数据区间（合计 1,995,604 B）
const V29_PROTECTED_PROGRAM_REGIONS = [
  { name: 'rtos_boot_vectors_pre_ver',        desc: 'ARM 异常向量、EEPROM 模板与早启动初始化 (0x063B0000 机身版本前)', lo: 0x06280000, hi: 0x063B0000, sha256: 'c651a8f9443a363b65ec831ba50da3550087e54ad2e2b287fbb33ce152e618c5' },
  { name: 'rtos_boot_early_post_ver',         desc: 'RTOS 早启动初始化 (0x063B0004 机身版本后)',                       lo: 0x063B0004, hi: 0x063C88AE, sha256: '64b7dd938d940b5319e10948898fa7c80f54909f1d9cd877374edd57f5971ad2' },
  { name: 'uiTSK001_early_boot_ch4_gate',     desc: 'uiTSK001 入口与通道 4 早期门控 (0x063C8BE2)',                     lo: 0x063C88AE, hi: 0x063C9000, sha256: '137c96a01c6e09720d259618590d78a5b26926213ce7b27960ae1d187f7c3c13' },
  { name: 'ch4_slot1_sdd_wrapper',            desc: '卡槽 1 SDD 初始化/块封装 (通道 4 依赖)',                          lo: 0x063CA2D6, hi: 0x063CA778, sha256: 'c69820fc70f767e8d06c2ae2c444fe5d3101582861ea0d6aa2200a054522f1a3' },
  { name: 'ch4_sd_mount_and_flash_launcher',  desc: '通道 4 进度回调、挂起任务/挂载 SD/选包启动 (0x063CA778)',         lo: 0x063CA778, hi: 0x063CA960, sha256: '1f48102f066cd81dd740361f9ace91139219bdae73d629d2b84b9f98f913432e' },
  { name: 'ch4_active_vfs_mount_drv',         desc: '通道 4 活动 VFS 挂载/卸载实现与卷表驱动 (0x063E5264/0x063EA55C)', lo: 0x063E374A, hi: 0x063EA750, sha256: 'e63ddbc4ddcd1ba18e8879b77ec46f0332653443d0168d343a983e5a3f32d007' },
  { name: 'nand_emmc_ll_driver',              desc: 'NAND/eMMC 底层块/ECC/BBT 硬件驱动',                              lo: 0x06403540, hi: 0x06407820, sha256: '4efd122bc2826f6fa11273f20a70b9b9209f4676303fc02b8d0e59e7a43ad893' },
  { name: 'cpu_cache_maint_driver',           desc: 'L1/L2 D-Cache Clean 与 I-Cache Invalidate 核心驱动',              lo: 0x0640FDC8, hi: 0x064100B4, sha256: 'b499e7c8c47821ee7723b170682533165af6d255d527d54048e2d990f089fe16' },
  { name: 'sdmmc_host_ctrl_driver',           desc: 'SD/MMC 主控底层驱动 A',                                          lo: 0x06415B30, hi: 0x0641BA00, sha256: '64a055938d629b231ec31e1a4a4aeea67d67b26511d94fdf997f3f921999717d' },
  { name: 'sdmmc_host_ctrl_driver_ext',       desc: 'SD/MMC 主控底层驱动 B',                                          lo: 0x0641DC4E, hi: 0x06423400, sha256: '748bf906226df7372a182185c4b8528359395105b94250eafa689d7a8d6ca50a' },
  { name: 'fs_parse_path_and_read',           desc: 'SD 预备与路径解析/FAT/exFAT 读取核心驱动',                        lo: 0x06426004, hi: 0x06433350, sha256: '95678cc28f0cc15e57b036427a7ef1e49eb40e500d7d8e98a4a9cae96baacb08' },
  { name: 'ev124_ev125_sync_api',             desc: '通道 4 与事件 124/125 同步原语封装',                              lo: 0x06469E08, hi: 0x06469F28, sha256: '54d25214dd69547b4b00cbd9a922407994beaa217bf1af13701ac3e1b899519a' },
  { name: 'ch4_kept_alive_uart_tasks',        desc: '通道 4 刷写期间保活任务 TID 8/9 串口驱动',                        lo: 0x0648F380, hi: 0x0648F620, sha256: '8eb811482ad553482f522c21ffe905353f5dad83431b647253672f0d707a4b24' },
  { name: 'ch4_gpio_adc_hw_sense',            desc: '通道 4 底层硬件 GPIO 检测 (0x065007A0)',                          lo: 0x06500780, hi: 0x06500820, sha256: 'ecd4c160d23dd0316216ecd0e1acc8d2b5c8248198e1fa0ad11daded7ed41356' },
  { name: 'rtos_sus_tsk_api',                 desc: 'RTOS 任务挂起 API (sus_tsk)',                                     lo: 0x06535968, hi: 0x06535A00, sha256: 'b4d0c06c33d3f8b76e6a46980f25250ec8037eb34c1c4f2ce94720106118e95b' },
  { name: 'ch4_dial_key_sd_and_ev125_prod',   desc: 'AF-ON/PLAY/拨盘/SD 检测 + 事件 125 生产者 TID 254/postboot 加载', lo: 0x065439C0, hi: 0x06549620, sha256: '7a8221f7ca6ffe386a462c6c187138bcfaf05916cd85bcfdcf752d5375c72a11' },
  { name: 'ch4_early_key_helpers',            desc: '通道 4 早启动按键辅助硬件检测',                                   lo: 0x06549D20, hi: 0x06549E80, sha256: '5cf4065819f81996f8a5101ca94eaa5158e52c1fb7b5cd7a22955fdb485113e5' },
  { name: 'ch4_hw_timer_read',                desc: '通道 4 硬件定时器底层读数驱动 (0x06554D72)',                      lo: 0x06554D72, hi: 0x06554DA0, sha256: 'bc495b63d01bebf0e47a2625dac1ece73b9725daa9b692e322d8b65ab74cb0c8' },
  { name: 'sd_file_exists_api',               desc: 'SD 文件存在检查 (file_exists)',                                   lo: 0x065C6C60, hi: 0x065C6CE0, sha256: 'f5c618efb0e2f7fa34febbef68b39f0e3b149fce52abb7dc86ba03398e4c458b' },
  { name: 'sd_mount_unmount_api',             desc: 'SD 卡挂载/卸载与文件系统分发',                                    lo: 0x065D2F20, hi: 0x065D4480, sha256: '5730a2f549ad23dd37898de7f500863b01eae09885def9e1abec11e322a569ff' },
  { name: 'irq_c_dispatcher',                 desc: 'C 语言主中断分发器 (ARM IRQ 入口直调)',                           lo: 0x065DD080, hi: 0x065DD180, sha256: '710abde900a53087b162bed8fb33edabc76d1af30e1cd1ff0ad9379492b634a3' },
  { name: 'hw_reset_power_ctrl',              desc: '硬件电源与复位控制器 (0x7C0151F0)',                               lo: 0x066806C0, hi: 0x06680740, sha256: '4f30b415e7dfcb3f59515100b20992f8ccf7c102de6849150b213082b494259e' },
  { name: 'libc_strcmp_arm',                  desc: 'ARM strcmp/strncmp (MC801 机型与分区名匹配)',                     lo: 0x066BDD24, hi: 0x066BDDF0, sha256: '8998df176f4806967bba838608d14d83a5c074bbde72e2dd678278a53d6eb002' },
  { name: 'libc_mem_cache_rtos_helpers',      desc: 'memcpy/memset/memclr4/sprintf/dly_tsk/缓存封装/DMA 分配',         lo: 0x066C1A60, hi: 0x066C2670, sha256: 'c19c075284a19a10b8a6dd98d0e8d39255d23599076ada20984d7ad68c833cdb' },
  { name: 'ch4_delay_timer_poll',             desc: '通道 4 延时轮询封装 (0x067076D4 -> 0x06554D72)',                  lo: 0x067076D4, hi: 0x067076E4, sha256: 'ceef95c02c345e381841886d47c1e4a21ac9900108d0ea34dafee3aa2a9b17d6' },
  { name: 'libc_memcmp',                      desc: 'memcmp (SHA-256/头校验与机内门禁直调)',                           lo: 0x0672D660, hi: 0x0672D6C0, sha256: '2ed209dd9134ce533d532d258fb3ed35ab71974e942a9a255627d9b3a67f791d' },
  { name: 'fs_close_and_open_fat_exfat',      desc: 'FAT/exFAT 打开与关闭核心驱动',                                    lo: 0x067DA140, hi: 0x067DC2A0, sha256: '0fb0581d9e6383ddf31aa9af82463dadaa8b5f596eabc392497ff21157c4531a' },
  { name: 'model_id_mc801_getter',            desc: '机型字符串 MC801 获取函数',                                       lo: 0x067FF130, hi: 0x067FF180, sha256: 'f6a3843e1847b8d627cbebbda7a8af77e649a31ffd29ed1723c9e350237d8888' },
  { name: 'nand_block_io_wrapper',            desc: 'NAND 逻辑擦除/写入/读取块封装 (0x068096DA..0x06809B30)',          lo: 0x068096DA, hi: 0x06809B30, sha256: 'e1875715cd1ad2e16b390b4238221e90a38ea5212796ccb5b62304f89b540bb9' },
  { name: 'menu_service_update_pre_switch',   desc: '菜单与服务模式更新前置逻辑 (0x0681E9A2 前)',                      lo: 0x0681E84E, hi: 0x0681E9A2, sha256: 'f3e3f3cd2db76530d79099983f3e855696d731a10f59667080d4fe5c3fa98448' },
  { name: 'menu_service_update_mid',          desc: '菜单更新防变灰后逻辑 (0x0681E9A4..0x0681E9DE)',                   lo: 0x0681E9A4, hi: 0x0681E9DE, sha256: '3b53846a3e314f6dbc109128851fb867b13fb165d0e6eb589b57cb09408e9457' },
  { name: 'menu_service_update_post',         desc: '菜单与子版本更新收尾 (0x0681E9E0..0x0681EA00)',                   lo: 0x0681E9E0, hi: 0x0681EA00, sha256: '4bafa470fbb70ba1ba079912d6f6472aa2c333044397b8247179d1dd55ecef21' },
  { name: 'eeprom_cal_nvram_manager',         desc: 'EEPROM/机身校准开机加载、A/B 切换与落盘管理器',                   lo: 0x06832104, hi: 0x06832650, sha256: '0d1ed3026744336d88cc9f799b3a92bcad2e134c92ee1ea3aae399c651a0e57a' },
  { name: 'outer_crc32_core',                 desc: 'IEEE CRC32 核心算法',                                             lo: 0x06844438, hi: 0x068444CC, sha256: '81f3e239844941a027a492ccd1e5a7055c6c7a3a5dedaa949a2a8e3fceea73c9' },
  { name: 'crypto_stream_crc_aes_wrap',       desc: '流式 CRC32/MD5/AES-5 解密封装',                                   lo: 0x06854F7C, hi: 0x06855660, sha256: '9a80b9016aa9ae2749a0496f890bdebe9676bea0bfcd959c4955ec828b4eebbf' },
  { name: 'nand_hal_and_led_ctrl',            desc: '更新 LED 指示与 NAND HAL 锁/读写擦接口',                          lo: 0x068604FE, hi: 0x06860A90, sha256: 'f4cdd0529d70699670af6477879b103f421141b9447da4c26fee2786e9121fed' },
  { name: 'nand_updater_core_engine',         desc: 'NAND 核心刷写引擎、进度回调、Phase C 调度与 MC801 机型校验',      lo: 0x06867476, hi: 0x06867D12, sha256: '4e41fe527c47264b7353e61a9e03c08d827db01e44f4d67d334b4b766b7980ae' },
  { name: 'upd_hdr_usbcharge_eepfix_post',    desc: 'mode==3 拒载、外部充电 MCU 刷写与 eep_fix 扇区保活',              lo: 0x06867D14, hi: 0x06867EC0, sha256: '3aec4e436ff49d801d3805dd5b795d0a65f4120444ff3fd814aae777ea9ba5dd' },
  { name: 'hw_reboot_caller',                 desc: '刷写完成后硬重启触发路径 (0x06878F74)',                           lo: 0x06878F60, hi: 0x06878FC0, sha256: 'b29a0914d9def7fc4d9b46cd8d6e3bd657d9860a117992643a5bed65c4c21c92' },
  { name: 'aes5_ecdsa_core_cipher',           desc: '软件 5 轮 AES-128-CBC 解密核心与 ECDSA 封装',                     lo: 0x068C0400, hi: 0x068C0928, sha256: 'eb7259b27fcbd7cb2878a18924018d7c3fac00193bc9ccb06bb5cdf750b9ed50' },
  { name: 'sha256_engine_and_phase_c_merge',  desc: 'SHA-256 引擎 + Phase C 校准(eep_ow/eep_act)/6 持久库保活',        lo: 0x068C3264, hi: 0x068C38EC, sha256: '8ee849d3ce09cd2a3fe923a2a9f7bddd895934252bfec541a7a558f2bc08085b' },
  { name: 'upd_open_verify_pre_dispatch',     desc: 'UPD 拆包、外层 CRC32、AES-5 调度与内外头一致性检查',              lo: 0x068C697C, hi: 0x068C704E, sha256: '5cf0b6b6ee81afbb3e95de26fb5a06a6a9cb9034007e0f8cdd82678f36ed80bf' },
  { name: 'pkg_verify_sha256_loop_full',      desc: '跳签后活代码 (0x068C7098) 与逐组件 SHA-256 强制校验循环',         lo: 0x068C7098, hi: 0x068C7274, sha256: 'e6561e2b9a998de33ff19326d1f640e60129d468feb440e919a1253d760d9988' },
  { name: 'pkg_verify_post_commit_helpers',   desc: '验证后就绪提交、清理释放、组件查询与 0x80000066 常量',            lo: 0x068C7278, hi: 0x068C7388, sha256: '1c817df3135026adfb1416c073a541dd0bfd5e8a4e8fca74c0271815590980ba' },
  { name: 'arm32_rtos_kernel_irq_smp',        desc: 'ARM32 RTOS 内核、启动入口、调度器、GIC、IRQ 入口与 SMP',          lo: 0x068E4684, hi: 0x068F9CFC, sha256: '6592e67d318cc367be40dc18a612bd30bef80b290306f80768252c2a3fc17f9a' },
  { name: 'rodata_eeprom_magic_table',        desc: '198 项 EEPROM 扇区哨兵校验表 (.rodata)',                          lo: 0x06F0D9D8, hi: 0x06F0DCF0, sha256: 'b1628d3e264c6fc3cc2703a6f7f72f8ebee0c7c8fff1f696da4b994e49404f81' },
  { name: 'rodata_rtos_id_tables',            desc: 'RTOS 任务 ID (TID 8/9/254) 与事件标志 ID (124/125) 表',           lo: 0x06F48EB0, hi: 0x06F49900, sha256: '6095e7253109e129210dd7a37fdb55c683c1e1b90d9038a46fc8fcaaea0b05e6' },
  { name: 'rodata_aes_sbox_vtable',           desc: '加解密虚表与 AES S-Box / Inv S-Box 常量表',                       lo: 0x06F503DC, hi: 0x06F50654, sha256: '6e55c5ad0ca27d2b07f8fd3d244180301d987bff0c5109ac16aa3aa7116b7c7c' },
  { name: 'rodata_crc32_sha256_pb_tbl',       desc: 'CRC32 查表、SHA-256 K[64] 与 postboot1..5 NAND 映射表',           lo: 0x06F526B0, hi: 0x06F52D70, sha256: 'f615ecc661d594c8f38e080a599233fc55e623ab924e7480fc2d61c469185e4d' },
  { name: 'rodata_ecdsa_keys_nand_map',       desc: 'ECDSA 公钥与 11 项 NAND 存储分区表 (0x06F53860)',                 lo: 0x06F53700, hi: 0x06F538C0, sha256: '1d207a2ae65f1e9e93f5f2d0f5b6e28982d9b6490b53cb064924dde5c92b74ed' },
  { name: 'data_init_pre_vidtbl',             desc: '.data 初始化镜像前段 (避让 0x07089500..0x07089800 视频表)',       lo: 0x070879B8, hi: 0x07089500, sha256: '615f12da909dd55ea2b9ef413ba8416cb469e3e829b02fab610ee3726a34ded8' },
  { name: 'data_init_post_vidtbl',            desc: '.data 初始化镜像主段 (含 AES-5 密钥 0x070D5840 与 RTOS 全局)',    lo: 0x07089800, hi: 0x070DC95C, sha256: 'ce176f9a65d896ed2bd4a40282ce1716bf2b65b00f0e0ddc34589192fc557a09' },
];

const V29_UPDATER_GUARDS = [
  [0x0681E9A0, 0x2901, 'ui_ver_flag_cmp_r1_1'],
  [0x06867D0A, 0x8BA0, 'upd_ver_ldrh_r0_1c'],
  [0x06867D10, 0x4281, 'upd_ver_cmp_r1_r0'],
  [0x068C704A, 0x8B40, 'pkg_tbl_flag_ldrh_1a'],
  [0x068C704C, 0x2801, 'pkg_tbl_flag_cmp_1'],
];

// ============================================================================
// 2. 5-Round AES-128-CBC 高速 T-Table 解密引擎（对齐松下硬件解密）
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

function xtime(a) { return ((a << 1) ^ ((a & 0x80) ? 0x1b : 0)) & 0xff; }
function gmul(a, b) {
  let r = 0;
  for (let i = 0; i < 8; i++) {
    if (b & 1) r ^= a;
    a = xtime(a);
    b >>= 1;
  }
  return r;
}

const Td0 = new Uint32Array(256), Td1 = new Uint32Array(256), Td2 = new Uint32Array(256), Td3 = new Uint32Array(256);
for (let i = 0; i < 256; i++) {
  const inv = INV_SBOX[i];
  const e = gmul(inv, 0x0e), b = gmul(inv, 0x0b), d = gmul(inv, 0x0d), n = gmul(inv, 0x09);
  Td0[i] = ((e << 24) | (n << 16) | (d << 8) | b) >>> 0;
  Td1[i] = ((b << 24) | (e << 16) | (n << 8) | d) >>> 0;
  Td2[i] = ((d << 24) | (b << 16) | (e << 8) | n) >>> 0;
  Td3[i] = ((n << 24) | (d << 16) | (b << 8) | e) >>> 0;
}

function invMixWord(w) {
  const b0 = (w >>> 24) & 0xff, b1 = (w >>> 16) & 0xff, b2 = (w >>> 8) & 0xff, b3 = w & 0xff;
  return (((gmul(b0,14)^gmul(b1,11)^gmul(b2,13)^gmul(b3,9)) << 24) |
          ((gmul(b0,9)^gmul(b1,14)^gmul(b2,11)^gmul(b3,13)) << 16) |
          ((gmul(b0,13)^gmul(b1,9)^gmul(b2,14)^gmul(b3,11)) << 8) |
          (gmul(b0,11)^gmul(b1,13)^gmul(b2,9)^gmul(b3,14))) >>> 0;
}

function buildDecKeys5(keyBuf) {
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
  const drk = new Uint32Array(24);
  for (let i = 0; i < 4; i++) drk[i] = rk[20 + i];
  for (let r = 1; r <= 4; r++) {
    for (let i = 0; i < 4; i++) drk[r * 4 + i] = invMixWord(rk[(5 - r) * 4 + i]);
  }
  for (let i = 0; i < 4; i++) drk[20 + i] = rk[i];
  return drk;
}

const DEC_KEYS = buildDecKeys5(AES5_KEY);

function decryptAes5Cbc(raw, offset, size, ivBuf) {
  const out = Buffer.allocUnsafe(size);
  let p0 = ivBuf.readUInt32BE(0), p1 = ivBuf.readUInt32BE(4), p2 = ivBuf.readUInt32BE(8), p3 = ivBuf.readUInt32BE(12);
  for (let pos = 0; pos < size; pos += 16) {
    const o = offset + pos;
    const c0 = raw.readUInt32BE(o), c1 = raw.readUInt32BE(o + 4), c2 = raw.readUInt32BE(o + 8), c3 = raw.readUInt32BE(o + 12);
    let s0 = (c0 ^ DEC_KEYS[0]) >>> 0, s1 = (c1 ^ DEC_KEYS[1]) >>> 0, s2 = (c2 ^ DEC_KEYS[2]) >>> 0, s3 = (c3 ^ DEC_KEYS[3]) >>> 0;
    for (let r = 1; r <= 4; r++) {
      const b = r * 4;
      const t0 = (Td0[s0 >>> 24] ^ Td1[(s3 >>> 16) & 0xff] ^ Td2[(s2 >>> 8) & 0xff] ^ Td3[s1 & 0xff] ^ DEC_KEYS[b]) >>> 0;
      const t1 = (Td0[s1 >>> 24] ^ Td1[(s0 >>> 16) & 0xff] ^ Td2[(s3 >>> 8) & 0xff] ^ Td3[s2 & 0xff] ^ DEC_KEYS[b + 1]) >>> 0;
      const t2 = (Td0[s2 >>> 24] ^ Td1[(s1 >>> 16) & 0xff] ^ Td2[(s0 >>> 8) & 0xff] ^ Td3[s3 & 0xff] ^ DEC_KEYS[b + 2]) >>> 0;
      const t3 = (Td0[s3 >>> 24] ^ Td1[(s2 >>> 16) & 0xff] ^ Td2[(s1 >>> 8) & 0xff] ^ Td3[s0 & 0xff] ^ DEC_KEYS[b + 3]) >>> 0;
      s0 = t0; s1 = t1; s2 = t2; s3 = t3;
    }
    out.writeUInt32BE((((INV_SBOX[s0 >>> 24] << 24) | (INV_SBOX[(s3 >>> 16) & 0xff] << 16) | (INV_SBOX[(s2 >>> 8) & 0xff] << 8) | INV_SBOX[s1 & 0xff]) ^ DEC_KEYS[20] ^ p0) >>> 0, pos);
    out.writeUInt32BE((((INV_SBOX[s1 >>> 24] << 24) | (INV_SBOX[(s0 >>> 16) & 0xff] << 16) | (INV_SBOX[(s3 >>> 8) & 0xff] << 8) | INV_SBOX[s2 & 0xff]) ^ DEC_KEYS[21] ^ p1) >>> 0, pos + 4);
    out.writeUInt32BE((((INV_SBOX[s2 >>> 24] << 24) | (INV_SBOX[(s1 >>> 16) & 0xff] << 16) | (INV_SBOX[(s0 >>> 8) & 0xff] << 8) | INV_SBOX[s3 & 0xff]) ^ DEC_KEYS[22] ^ p2) >>> 0, pos + 8);
    out.writeUInt32BE((((INV_SBOX[s3 >>> 24] << 24) | (INV_SBOX[(s2 >>> 16) & 0xff] << 16) | (INV_SBOX[(s1 >>> 8) & 0xff] << 8) | INV_SBOX[s0 & 0xff]) ^ DEC_KEYS[23] ^ p3) >>> 0, pos + 12);
    p0 = c0; p1 = c1; p2 = c2; p3 = c3;
  }
  return out;
}

// ============================================================================
// 3. 辅助与日志
// ============================================================================
const sha256 = (b) => crypto.createHash('sha256').update(b).digest('hex');
const hex32 = (v) => '0x' + (v >>> 0).toString(16).toUpperCase().padStart(8, '0');
const hex16 = (v) => '0x' + (v & 0xFFFF).toString(16).toUpperCase().padStart(4, '0');

function isAllByte(buf, byteVal) {
  for (let i = 0; i < buf.length; i++) if (buf[i] !== byteVal) return false;
  return true;
}
const isAllZero = (buf) => isAllByte(buf, 0);

const CRC32_TABLE = (() => {
  const t = new Uint32Array(256);
  for (let i = 0; i < 256; i++) {
    let c = i;
    for (let k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320 ^ (c >>> 1)) : (c >>> 1);
    t[i] = c >>> 0;
  }
  return t;
})();

function computeCrc32(buf) {
  if (typeof zlib.crc32 === 'function') return zlib.crc32(buf) >>> 0;
  let crc = 0xFFFFFFFF;
  for (let i = 0; i < buf.length; i++) crc = CRC32_TABLE[(crc ^ buf[i]) & 0xFF] ^ (crc >>> 8);
  return (~crc) >>> 0;
}

function isValidBcd16(v) {
  if (v <= 0 || v > 0x9999) return false;
  for (let shift = 0; shift < 16; shift += 4) {
    if (((v >> shift) & 0xF) > 9) return false;
  }
  return true;
}

function formatBcd16(v) {
  const n3 = (v >> 12) & 0xF, n2 = (v >> 8) & 0xF, n1 = (v >> 4) & 0xF, n0 = v & 0xF;
  const maj = n3 ? `${n3}${n2}` : `${n2}`;
  return `V${maj}.${n1}${n0 ? '.' + n0 : ''}`;
}

const issues = { fail: [], warn: [], info: [] };
function ok(msg)   { console.log(`  [PASS] ${msg}`); }
function info(msg) { issues.info.push(msg); console.log(`  [INFO] ${msg}`); }
function warn(msg) { issues.warn.push(msg); console.log(`  [WARN] ${msg}`); }
function fail(msg) { issues.fail.push(msg); console.log(`  [FAIL] ${msg}`); }

function parseArgs(argv) {
  let fwPath = null;
  let strict = false;
  let allowNoGate = false;
  const allowPartitions = new Set();
  for (let i = 2; i < argv.length; i++) {
    const a = argv[i];
    if (a === '--strict') strict = true;
    else if (a === '--allow-no-gate') allowNoGate = true;
    else if (a === '--allow-partition') {
      if (i + 1 >= argv.length || argv[i + 1].startsWith('-')) {
        console.error('错误: --allow-partition 缺少分区名称列表参数（例如 --allow-partition postboot3,osdover）');
        process.exit(1);
      }
      for (const p of argv[++i].split(',')) {
        const trimmed = p.trim();
        if (trimmed) allowPartitions.add(trimmed);
      }
    } else if (a.startsWith('-')) {
      console.error(`错误: 未知参数 ${a}`);
      process.exit(1);
    } else if (!fwPath) {
      fwPath = a;
    } else {
      console.error(`错误: 多余的位置参数 ${a}`);
      process.exit(1);
    }
  }
  return { fwPath, strict, allowNoGate, allowPartitions };
}

// ============================================================================
// 4. 主核验流程（纯官方 V2.9 基线 v2）
// ============================================================================
function main() {
  const { fwPath, strict, allowNoGate, allowPartitions } = parseArgs(process.argv);
  if (!fwPath) {
    console.log('用法: node tools/verify_s5_v29_flash_safety.mjs <固件.bin> [--strict] [--allow-no-gate] [--allow-partition p1,p2]');
    process.exit(1);
  }
  let stat;
  try {
    stat = fs.statSync(fwPath);
  } catch {
    console.error(`错误: 找不到固件文件 ${fwPath}`);
    process.exit(1);
  }
  if (!stat.isFile()) {
    console.error(`错误: 路径不是有效文件 ${fwPath}`);
    process.exit(1);
  }
  if (stat.size > MAX_READ_SIZE) {
    console.error(`错误: 文件过大 (${stat.size.toLocaleString()} B)，超过安全读取上限 ${MAX_READ_SIZE.toLocaleString()} B`);
    process.exit(1);
  }

  // 预检白名单参数（严禁尝试解锁 23 个不可解锁硬锁分区，也禁止误传 CORE 分区 program）
  const compByName = new Map(V29_STOCK_COMPONENTS.map((c) => [c.name, c]));
  for (const pname of allowPartitions) {
    const spec = compByName.get(pname);
    if (!spec) {
      fail(`--allow-partition 指定了未知分区名: "${pname}"`);
    } else if (HARD_LOCK_TYPES.has(spec.lock)) {
      fail(`禁止通过 --allow-partition 解锁硬红线分区: [${spec.idx}] ${spec.name} (${spec.lock})！`);
    } else if (spec.lock === 'CORE') {
      fail(`--allow-partition 仅用于 24 个受限分区，[${spec.idx}] ${spec.name} 默认允许受控修改，无需加入白名单`);
    }
  }

  const t0 = Date.now();
  const raw = fs.readFileSync(fwPath);

  console.log('========================================================================');
  console.log(' Panasonic Lumix DC-S5 (MC801) 官方 V2.9 防变砖与校准保护安全核验 (v2)');
  console.log('========================================================================');
  console.log(`目标固件 : ${path.resolve(fwPath)}`);
  console.log(`文件大小 : ${raw.length.toLocaleString()} bytes`);
  console.log(`SHA-256  : ${sha256(raw)}`);
  if (allowNoGate) console.log('显式策略 : --allow-no-gate (允许原厂无门禁指令 41 98 64 23)');
  if (allowPartitions.size > 0) console.log(`白名单区 : ${[...allowPartitions].join(', ')}`);

  // --------------------------------------------------------------------------
  // 阶段 1: UPD 容器头全字段硬锁、校准保活标志、组件总数与外层 CRC32
  // --------------------------------------------------------------------------
  console.log('\n[阶段 1] 官方 UPD 容器全字段结构、校准保活标志、组件计数与外层 CRC32 校验');
  if (raw.length !== EXPECTED_FILE_SIZE) {
    fail(`文件大小错误: ${raw.length} B（S5 V2.9 必须严格为 ${EXPECTED_FILE_SIZE} B）`);
    return finish(strict, t0);
  }
  ok(`容器大小精确匹配官方 V2.9 (${EXPECTED_FILE_SIZE} B)`);

  if (!raw.subarray(0x000, 0x040).equals(raw.subarray(0x2A0, 0x2E0))) {
    fail('外层 0x000..0x040 与内层 0x2A0..0x2E0 UPD 头不一致（相机 0x068C702E 将拒绝）');
  } else {
    ok('外层/内层 0x40 字节 UPD 头逐字节一致');
  }

  // 检查 0x000..0x01B (magic + hdr_size=0x200 + fmt_ver=0x200 + "MC801"+11*\0)
  if (!raw.subarray(0x000, 0x01C).equals(STOCK_HDR_A_28B)) {
    const magic = raw.subarray(0, 4).toString('ascii');
    const hdrSz = raw.readUInt32LE(0x04);
    const fmtVer = raw.readUInt32LE(0x08);
    const model = raw.subarray(0x00C, 0x01C).toString('ascii').split('\0')[0];
    fail(`外层头 0x000..0x01B 偏离官方 V2.9！magic="${magic}", hdr_size=${hex32(hdrSz)}, fmt_ver=${hex32(fmtVer)}, model="${model}"（fmt_ver<0x200 可绕过机内门禁）`);
  } else {
    ok('外层头 0x000..0x01B 精确匹配（UPD\\0, hdr_size=0x200, fmt_ver=0x200, MC801 全 16B）');
  }

  // 检查 4 处 BCD 版本号
  const verFields = [0x01C, 0x01E, 0x2BC, 0x2BE].map((o) => raw.readUInt16LE(o));
  if (new Set(verFields).size !== 1) {
    fail(`4 处 BCD 版本号不一致: ${verFields.map(hex16).join(', ')}`);
  } else {
    const v = verFields[0];
    if (!isValidBcd16(v)) {
      fail(`容器 BCD 版本号非法: ${hex16(v)}（必须非零且每 4 位均为 0..9 合法 BCD）`);
    } else if (v > 0x0290) {
      ok(`容器 BCD 版本 ${hex16(v)} (${formatBcd16(v)})，官方 V2.9 机身与已解锁机身均可识别`);
    } else {
      info(`容器 BCD 版本 ${hex16(v)} (${formatBcd16(v)} <= V2.9)，仅通道 4 盲刷或已解锁版本的机身可刷入`);
    }
  }

  // 检查 0x020..0x03F（核心：hdr[0x20..0x23]===0x00010004 防校准被毁与 bit17 整片擦除、crc_alg=3、enc_alg=3、data_off=0x200、payload_len）
  const hdr20u32 = raw.readUInt32LE(0x20);
  if (hdr20u32 !== 0x00010004) {
    const uType = hdr20u32 & 0x0F;
    const forceErase = (hdr20u32 >>> 17) & 1;
    fail(`高危头标志 hdr[0x20..0x23]=${hex32(hdr20u32)}（必须严格为 0x00010004！u_type=${uType}!=4 会破坏 Phase C 校准/持久库保活，bit17=${forceErase} 会触发 0x068096DA 整片 NAND 擦除）`);
  } else {
    ok('校准保活与擦除标志 hdr[0x20..0x23]=0x00010004 严格匹配（u_type=4 保活生效，bit17 整片擦除=0）');
  }
  if (!raw.subarray(0x024, 0x040).equals(STOCK_HDR_B_32B.subarray(4))) {
    fail(`外层头 0x024..0x03F 偏离官方 V2.9（crc_alg=${raw.readUInt32LE(0x2C)}, rsv30=${raw.readUInt32LE(0x30)}, enc_alg=${raw.readUInt32LE(0x34)}, data_off=${hex32(raw.readUInt32LE(0x38))}, payload_len=${hex32(raw.readUInt32LE(0x3C))}）`);
  } else {
    ok('外层头 0x024..0x03F 全字段精确匹配（crc_alg=3, enc_alg=3, data_off=0x200, payload_len=0x0560EC00）');
  }

  // 外层 CRC32 + 0x044..0x1FF 零填充 + 内层表头 0x2E0..0x2EB (含 count==48) + 0x142C..0x1600 零填充
  const storedCrc = raw.readUInt32LE(0x40);
  const calcCrc = computeCrc32(raw.subarray(0x200));
  if (storedCrc !== calcCrc) {
    fail(`外层 CRC32 不匹配: 头部=${hex32(storedCrc)}, 实算=${hex32(calcCrc)}（文件已损坏）`);
  } else {
    ok(`外层 CRC32 校验通过 (${hex32(calcCrc)})`);
  }

  if (!isAllZero(raw.subarray(0x044, 0x200))) {
    fail('外层头保留填充区 0x044..0x1FF 存在非零字节（不在 CRC32 保护范围内，禁止写入杂项数据）');
  } else {
    ok('外层头填充区 0x044..0x1FF 全零正常');
  }

  const firstRelOff = raw.readUInt32LE(0x2E0);
  const dataTotalLen = raw.readUInt32LE(0x2E4);
  const entryCount = raw.readUInt32LE(0x2E8);
  if (firstRelOff !== EXPECTED_FIRST_REL_OFF || dataTotalLen !== EXPECTED_DATA_TOTAL_LEN || entryCount !== COMPONENT_COUNT) {
    fail(`内层表头 0x2E0..0x2EB 异常: first_rel=${hex32(firstRelOff)}, total_len=${hex32(dataTotalLen)}, count=${entryCount}（必须为 0x1400 / 0x0560D800 / 48）`);
  } else {
    ok('内层表头 0x2E0..0x2EB 精确匹配（first_rel=0x1400, total=0x0560D800, count=48）');
  }

  if (!isAllZero(raw.subarray(0x142C, 0x1600))) {
    fail('组件表尾部填充区 0x142C..0x1600 存在非零字节（禁止藏匿额外组件记录）');
  } else {
    ok('组件表尾部填充区 0x142C..0x1600 全零正常');
  }

  // --------------------------------------------------------------------------
  // 阶段 2: 全 48 组件不可变元数据硬锁 + AES-5 解密 + 23 硬锁 + 24 默认严锁 + 头魔数校验
  // --------------------------------------------------------------------------
  console.log('\n[阶段 2] 全 48 分区元数据硬锁、AES-5 解密、23 底层/校准/MCU 硬锁与默认严锁校验');
  let stockCount = 0;
  let shaTableOk = 0;
  let metaOk = 0;
  let magicOk = 0;
  const modified = [];
  let progPlain = null;

  for (let i = 0; i < COMPONENT_COUNT; i++) {
    const spec = V29_STOCK_COMPONENTS[i];
    const o = TABLE_BASE + i * ENTRY_SIZE;
    const rawNameBuf = raw.subarray(o, o + 12);
    const expNameBuf = Buffer.alloc(12, 0);
    expNameBuf.write(spec.name, 0, 'ascii');
    const relOff = raw.readUInt32LE(o + 0x0C);
    const size = raw.readUInt32LE(o + 0x10);
    const flashAddr = raw.readUInt32LE(o + 0x14);
    const enc = raw.readUInt32LE(o + 0x18);
    const tblSha = raw.subarray(o + 0x1C, o + 0x3C).toString('hex');
    const iv = raw.subarray(o + 0x3C, o + 0x4C);
    const rsv = raw.subarray(o + 0x4C, o + 0x5C);
    const off = relOff + DATA_BASE;

    let entryMetaGood = true;
    if (!rawNameBuf.equals(expNameBuf)) {
      fail(`组件 [${i}] 12B 名称槽偏离官方 V2.9: got=${rawNameBuf.toString('hex')}（应为 "${spec.name}"+NUL）`);
      entryMetaGood = false;
    }
    if (relOff !== spec.relOff) {
      fail(`组件 [${i}] ${spec.name} 容器偏移 rel_off 偏离官方 V2.9: got=${hex32(relOff)}, expected=${hex32(spec.relOff)}（禁止重叠/错位）`);
      entryMetaGood = false;
    }
    if (size !== spec.bytes) {
      fail(`组件 [${i}] ${spec.name} 大小偏离官方 V2.9: got=${size}, expected=${spec.bytes}`);
      entryMetaGood = false;
    }
    if (flashAddr !== spec.flashAddr) {
      fail(`硬红线触发：组件 [${i}] ${spec.name} NAND 写入地址 flash_addr 被篡改！got=${hex32(flashAddr)}, expected=${hex32(spec.flashAddr)}（可能直接覆写机身校准/引导 NAND！）`);
      entryMetaGood = false;
    }
    if (enc !== spec.enc) {
      fail(`组件 [${i}] ${spec.name} 加密标志偏离官方 V2.9: enc=${enc}（应为 ${spec.enc}）`);
      entryMetaGood = false;
    }
    if (!isAllZero(rsv)) {
      fail(`组件 [${i}] ${spec.name} 保留字段 rsv[16] 非零`);
      entryMetaGood = false;
    }
    if (!entryMetaGood) continue;
    metaOk++;

    const plain = (enc === 3 && size > 0) ? decryptAes5Cbc(raw, off, size, iv) : raw.subarray(off, off + size);
    const gotSha = sha256(plain);

    if (gotSha !== tblSha) {
      fail(`组件 [${i}] ${spec.name} 解密明文 SHA-256 与容器表不符（实机 0x068C71B4 必报 0x80000066 拒刷）`);
      continue;
    }
    shaTableOk++;

    // 运行期头魔数 / LOAD 段表强校验（9 个分区）
    const magicSpec = V29_PARTITION_MAGIC_CHECKS.get(i);
    if (magicSpec) {
      const slice = plain.subarray(magicSpec.off, magicSpec.off + magicSpec.bytes.length);
      if (!slice.equals(magicSpec.bytes)) {
        fail(`运行期头魔数损坏 [${i}] ${spec.name} (${magicSpec.label})！got=${slice.toString('hex')}`);
      } else if (i === 30) {
        // [30] rootfs1 额外强检 SquashFS 4.0 superblock（防 XZ/ZSTD 不兼容压缩或截断导致 CPU3 半砖）
        const compId = plain.readUInt16LE(20);
        const sMaj = plain.readUInt16LE(28);
        const sMin = plain.readUInt16LE(30);
        const bytesUsed = Number(plain.readBigUInt64LE(40));
        if (sMaj !== 4 || sMin !== 0 || (compId !== 1 && compId !== 3) || bytesUsed <= 96 || bytesUsed > spec.bytes - 4096) {
          fail(`[30] rootfs1 SquashFS superblock 非法: ver=${sMaj}.${sMin}, comp=${compId} (仅支持 gzip=1/lzo=3), bytes_used=${bytesUsed}`);
        } else {
          magicOk++;
        }
      } else {
        magicOk++;
      }
    }

    if (i === 3) progPlain = plain;

    if (gotSha === spec.sha256) {
      stockCount++;
    } else {
      modified.push({ idx: i, name: spec.name, lock: spec.lock, sha: gotSha });
      if (spec.lock === 'BOOT') {
        fail(`硬红线触发：引导/布局锚点分区 [${i}] ${spec.name} 被修改！该分区损坏可能导致不可逆硬砖或全盘偏移！`);
      } else if (spec.lock === 'HW_MCU') {
        fail(`硬红线触发：外部充电 MCU 固件 [${i}] ${spec.name} 被修改！更新器会在写 NAND 前直接烧录外部 STM32 芯片，损坏无法靠通道 4 救回！`);
      } else if (spec.lock === 'HW_CAL') {
        fail(`硬红线触发：底层校准/引导/设备树分区 [${i}] ${spec.name} 被修改！（严禁改动 dram_sleep / eep_* / koutei_kao / zboot / dtb / postboot2,4）`);
      } else if (spec.lock === 'PERSIST_DB') {
        fail(`硬红线触发：机身与用户持久库 [${i}] ${spec.name} 被修改！（严禁改动 history / lens_hist / fileinfo / ninsho_db / wifi_info / menu_save）`);
      } else if (spec.lock === 'RESTRICTED') {
        if (allowPartitions.has(spec.name)) {
          info(`受限分区 [${i}] ${spec.name} 已被修改（已通过 --allow-partition 显式白名单放行，且运行期头校验通过）`);
        } else {
          fail(`默认严格锁定拦截：受限分区 [${i}] ${spec.name} 被修改！若确需修改该分区，请显式传入 --allow-partition ${spec.name}`);
        }
      }
    }
  }

  if (metaOk === COMPONENT_COUNT) {
    ok('48/48 组件不可变元数据（name[12] / rel_off / size / flash_addr / enc / rsv[16]）与官方 V2.9 100% 一致');
  }
  if (shaTableOk === COMPONENT_COUNT) {
    ok('48/48 组件 AES-5 解密明文 SHA-256 与容器描述表 100% 匹配');
  }
  if (magicOk === V29_PARTITION_MAGIC_CHECKS.size) {
    ok(`全部 ${magicOk}/${V29_PARTITION_MAGIC_CHECKS.size} 项运行期头魔数/LOAD 段表完好（postboot1/3/5 LOAD、osdover、zimage、rootfs1/2、hm_d_nw*）`);
  }
  if (!modified.some((m) => HARD_LOCK_TYPES.has(m.lock))) {
    ok('全部 23 个不可解锁硬红线分区（引导/布局锚点/EEPROM 校准/6 持久库/外部充电 MCU/DTB/空桩）0 字节差异');
  }
  info(`与官方 V2.9 完全一致组件: ${stockCount}/48；已变更组件: ${modified.length === 0 ? '无（100% 纯官方 V2.9）' : modified.map((m) => `[${m.idx}]${m.name}`).join(', ')}`);

  // --------------------------------------------------------------------------
  // 阶段 3: 官方 V2.9 03_program.bin 核心受保护区、门禁完整性与策略开关核验
  // --------------------------------------------------------------------------
  if (progPlain) {
    console.log(`\n[阶段 3] 官方 V2.9 03_program.bin ${V29_PROTECTED_PROGRAM_REGIONS.length} 处核心保护区、机内硬门禁完整性与开关核验`);

    // 3.1 核验 5 处更新器结构守卫
    let guardOk = true;
    for (const [va, expU16, gname] of V29_UPDATER_GUARDS) {
      const got = progPlain.readUInt16LE(va - PROG_BASE_LOW);
      if (got !== expU16) {
        fail(`更新器结构守卫失配 ${gname} @ ${hex32(va)}: got=${hex16(got)}, expected=${hex16(expU16)}`);
        guardOk = false;
      }
    }
    if (guardOk) ok(`全部 ${V29_UPDATER_GUARDS.length} 处官方 V2.9 更新器结构守卫完整`);

    // 3.2 核验全部 48 个核心受保护区间 (1,965,678 B)
    let protectedOk = 0;
    let protectedBytes = 0;
    for (const reg of V29_PROTECTED_PROGRAM_REGIONS) {
      const slice = progPlain.subarray(reg.lo - PROG_BASE_LOW, reg.hi - PROG_BASE_LOW);
      protectedBytes += slice.length;
      const got = sha256(slice);
      if (got !== reg.sha256) {
        fail(`核心保护区被篡改 [${reg.name}] (${hex32(reg.lo)}..${hex32(reg.hi)}, ${reg.desc})！got=${got.slice(0, 16)}...`);
      } else {
        protectedOk++;
      }
    }
    if (protectedOk === V29_PROTECTED_PROGRAM_REGIONS.length) {
      ok(`全部 ${protectedOk}/${V29_PROTECTED_PROGRAM_REGIONS.length} 个官方 V2.9 核心保护区 (${protectedBytes.toLocaleString()} B) 0 字节差异：早启动、RTOS 内核/IRQ、事件 125 生产者、Phase C 校准保活与 EEPROM 管理器、加解密/NAND/SD 驱动及 .data 核心 100% 完好`);
    }

    // 3.2b 检查 0x068C7274 机内硬门禁钩子与 0x070F8000..0x070FA000 保留槽完整性
    const gateOff = 0x068C7274 - PROG_BASE_LOW;
    const caveStartOff = GATE_CAVE_VA - PROG_BASE_LOW;
    const caveEndOff = GATE_CAVE_LIMIT_VA - PROG_BASE_LOW;
    const gateHex = progPlain.subarray(gateOff, gateOff + 4).toString('hex');
    if (gateHex === '41986423') {
      if (allowNoGate) {
        info('0x068C7274 为官方原厂直通指令（未安装机内硬门禁；已通过 --allow-no-gate 显式放行）');
        if (!isAllByte(progPlain.subarray(caveStartOff, caveEndOff), 0xFF)) {
          warn('0x070F8000..0x070FA000 门禁保留槽存在非 0xFF 数据（疑似残留载荷或空洞碰撞，例如 s5_loader.c）');
        }
      } else {
        fail('机内硬门禁缺失：0x068C7274 为官方原厂直通指令 41 98 64 23（刷入会静默卸掉机内门禁！若确需放行原厂门禁请显式传入 --allow-no-gate）');
      }
    } else {
      const hw1 = progPlain.readUInt16LE(gateOff);
      const hw2 = progPlain.readUInt16LE(gateOff + 2);
      if ((hw1 & 0xF800) === 0xF000 && (hw2 & 0xD000) === 0x9000) {
        const s = (hw1 >> 10) & 1, j1 = (hw2 >> 13) & 1, j2 = (hw2 >> 11) & 1;
        const i1 = (1 ^ s ^ j1) & 1, i2 = (1 ^ s ^ j2) & 1;
        let disp = (s << 24) | (i1 << 23) | (i2 << 22) | ((hw1 & 0x3FF) << 12) | ((hw2 & 0x7FF) << 1);
        if (s) disp -= (1 << 25);
        const tgt = (0x068C7274 + 4 + disp) >>> 0;
        if (tgt !== GATE_CAVE_VA) {
          fail(`0x068C7274 跳转目标非法: ${hex32(tgt)}（机内门禁必须位于保留槽 ${hex32(GATE_CAVE_VA)}）`);
        } else {
          const matchedGate = KNOWN_GATES.find((g) => (
            caveStartOff + g.size <= progPlain.length &&
            sha256(progPlain.subarray(caveStartOff, caveStartOff + g.size)) === g.sha256
          ));
          if (!matchedGate) {
            fail('0x070F8000 机内门禁载荷 SHA-256 与已知官方门禁不匹配（疑似空洞碰撞如 s5_loader.c、门禁被篡改或已损坏！）');
          } else if (!isAllByte(progPlain.subarray(caveStartOff + matchedGate.size, caveEndOff), 0xFF)) {
            fail(`0x070F8000 保留槽尾部 ${hex32(GATE_CAVE_VA + matchedGate.size)}..${hex32(GATE_CAVE_LIMIT_VA)} 存在非 0xFF 杂项数据（疑似空洞碰撞！）`);
          } else if (matchedGate.legacy) {
            warn(`检测到旧版机内硬门禁 [${matchedGate.id}] @ ${hex32(tgt)} (${matchedGate.size} B)：${matchedGate.label}`);
          } else {
            ok(`机内硬门禁指纹校验通过 [${matchedGate.id}] @ ${hex32(tgt)} (${matchedGate.size} B, SHA-256 精确匹配且保留槽尾部干净)`);
          }
        }
      } else {
        fail(`0x068C7274 处指令非法: ${gateHex}（仅允许合法 B.W 0x070F8000 或在 --allow-no-gate 下允许官方 41986423）`);
      }
    }

    // 3.3 强制校验 3 处必要开关 + 镜头/附件子固件开关白名单 (0xD009 或 0xE00A)
    const u16At = (va) => progPlain.readUInt16LE(va - PROG_BASE_LOW);
    const vEcdsa  = u16At(0x068C704E);
    const vUiBtn  = u16At(0x0681E9A2);
    const vUpdVer = u16At(0x06867D12);
    const vSubVer = u16At(0x0681E9DE);

    if (vEcdsa !== 0xE023) {
      fail(`验签未正确处理: 0x068C704E=${hex16(vEcdsa)}（必须为 0xE023 以关闭 ECDSA 并保留逐组件 SHA-256）`);
    } else {
      ok('验签检查通过: 0x068C704E=0xE023（已关闭 ECDSA 验签并强制保留逐组件 SHA-256）');
    }

    if (vUiBtn !== 0xBF00) {
      fail(`菜单/服务模式版本放行开关未正确处理: 0x0681E9A2=${hex16(vUiBtn)}（必须为 0xBF00 恒置 r0=0x33 以允许同版/降级识别）`);
    } else {
      ok('菜单/服务模式版本放行检查通过: 0x0681E9A2=0xBF00（恒置 r0=0x33，支持同版/降级/升级识别）');
    }

    if (vUpdVer !== 0xBF00) {
      fail(`底层版本递增限制未正确处理: 0x06867D12=${hex16(vUpdVer)}（必须为 0xBF00 以允许同版重刷与自由升降级）`);
    } else {
      ok('底层版本放行检查通过: 0x06867D12=0xBF00（保留 MC801 机型校验，自由升降级/同版重刷有效）');
    }

    if (vSubVer !== 0xD009 && vSubVer !== 0xE00A) {
      fail(`镜头/附件子固件开关非法: 0x0681E9DE=${hex16(vSubVer)}（仅允许官方 0xD009 或合法修复值 0xE00A；0xE009 等异常值会破坏镜头更新）`);
    } else {
      ok(`镜头/附件子固件开关正常: 0x0681E9DE=${hex16(vSubVer)}`);
    }

    // 3.4 校验 03_program.bin 机身显示版本号 (0x063B0000 / 0x063B0002)
    const bodyVer0 = u16At(0x063B0000);
    const bodyVer1 = u16At(0x063B0002);
    if (bodyVer0 !== bodyVer1 || !isValidBcd16(bodyVer0) || bodyVer0 > 0x0290) {
      fail(`机身显示版本号非法: 0x063B0000=${hex16(bodyVer0)}, 0x063B0002=${hex16(bodyVer1)}（必须两处一致、非零合法 BCD 且 <= 0x0290）`);
    } else {
      const maj = (bodyVer0 >> 8) & 0xF;
      const min = (bodyVer0 >> 4) & 0xF;
      const note = bodyVer0 < 0x0290 ? '（< V2.9，应急可原生过版本门直刷官方 S5___V29.bin）' : '（官方 V2.9）';
      ok(`机身显示版本号检查通过: 0x063B0000/02=${hex16(bodyVer0)} (Ver.${maj}.${min}) ${note}`);
    }
  }

  finish(strict, t0);
}

function finish(strict, t0) {
  const elapsed = ((Date.now() - t0) / 1000).toFixed(2);
  const failed = issues.fail.length > 0 || (strict && issues.warn.length > 0);
  console.log('\n========================================================================');
  if (!failed) {
    console.log(` 最终结论: [SAFE TO FLASH / 可安全刷入]  (FAIL=0, WARN=${issues.warn.length}, 耗时 ${elapsed}s)`);
    console.log('========================================================================');
    if (issues.warn.length > 0) {
      console.log(' 注意事项 (WARN):');
      for (const w of issues.warn) console.log(`   ! ${w}`);
    }
    console.log(' 实机刷机铁律:');
    console.log('   1. 必须使用满电原厂电池，刷写前段优先写入 loader1~3 与 program，严禁断电或拔卡。');
    console.log('   2. 通道 4 应急盲刷：固件命名为 MC801.upd 放入【卡槽 1】（切勿保留 MC801e.upd），自拍拨盘 + AF-ON + PLAY 开机。');
    process.exit(0);
  } else {
    console.log(` 最终结论: [DO NOT FLASH / 禁止刷入!]  (FAIL=${issues.fail.length}, WARN=${issues.warn.length}, 耗时 ${elapsed}s)`);
    console.log('========================================================================');
    for (const f of issues.fail) console.log(`   × ${f}`);
    if (strict) {
      for (const w of issues.warn) console.log(`   ! (strict) ${w}`);
    }
    process.exit(1);
  }
}

main();
