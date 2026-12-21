#!/usr/bin/env node
/**
 * 生成用于实机验证机内 Safe-To-Flash 硬门禁的“救砖区单 bit 篡改测试包”。
 *
 * 原理与双重防砖设计：
 *   - 基于已生成的 S5___V29_SAFE_UPDATER.bin，仅在 03_program.bin 内的受保护救砖区 #3
 *     (ch4_sd_mount_and_flash_launcher, 0x063CA778..0x063CA960) 翻转 1 个 bit：
 *       VA 0x063CA951 (偏移 0x14A951): 0x65 ('e') -> 0x64 ('d')，即 "b:\%se.upd" -> "b:\%sd.upd"
 *   - 按 5 轮 AES-128-CBC 重新加密并更新组件 #3 明文 SHA-256 与容器外层 CRC32，
 *     使松下原生更新器前段校验全部通过，从而证明实机拒刷 (0x80000066) 100% 由机内安全门触发。
 *   - 即使误刷到未安装安全门的机身，修改卡槽 2 未使用的 MC801e.upd 格式串也不会变砖或影响卡槽 1 MC801.upd 救砖。
 *
 * 用法:
 *   node tools/make_1bit_reject_test.mjs [--in S5___V29_SAFE_UPDATER.bin] [--out S5___V29_TEST_CH4_1BIT_REJECT.bin]
 */

import fs from 'fs';
import path from 'path';
import crypto from 'crypto';
import zlib from 'zlib';
import { fileURLToPath } from 'url';

const __filename = fileURLToPath(import.meta.url);
const __dirname = path.dirname(__filename);
const REPO_ROOT = path.resolve(__dirname, '..');

const PROG_BASE_LOW = 0x06280000;
const GATE_CAVE_VA = 0x070F8000;
const FLIP_VA = 0x063CA951; // "b:\\%se.upd" 中的 'e' (0x65 -> 0x64, XOR 0x01)
const AES5_KEY = Buffer.from('194364775255595d04e48de2b15e5c2c', 'hex');
// 兼容 v2.0 (5,144 B)、v2.1 (5,224 B) 与 v2.2 (5,384 B) 机内 Safe-To-Flash 硬门禁底座
const KNOWN_GATES = [
  { id: 'v2.2', size: 5384, sha256: '360cba9def93f1cdf01578fd28b6705411480c98121deb14b9d5993fe375efc8' },
  { id: 'v2.1', size: 5224, sha256: '592421bf06e434da079623a1dba3c44259d3acd6ccdf3c3a1016778d7d9f5668' },
  { id: 'v2.0', size: 5144, sha256: 'ef2559ce686d67843234b2c1ea8f4ebaf6a0fe452d1588df4466b4073b4951e1' },
];
const DEFAULT_SAFE_UPDATER_V2_SHA256 = 'c276590c4cba42de5b8e36a36313a8130924399df730ea20c8423e1d54729bd3';
const EXPECTED_1BIT_V2_CRC32 = 0x63C086EE;
const EXPECTED_1BIT_V2_SHA256 = '5c112144236376bb26391833ae1b2fe5c99b7efa6d7a299baf2f1ed5ed1f9a4b';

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

const sha256 = (b) => crypto.createHash('sha256').update(b).digest('hex');

function parseArgs(argv) {
  let input = path.join(REPO_ROOT, 'S5___V29_SAFE_UPDATER.bin');
  let output = path.join(REPO_ROOT, 'S5___V29_TEST_CH4_1BIT_REJECT.bin');
  for (let i = 2; i < argv.length; i++) {
    const a = argv[i];
    if (a === '--in') {
      if (i + 1 >= argv.length || argv[i + 1].startsWith('--')) throw new Error('--in 缺少输入文件路径');
      input = argv[++i];
    } else if (a === '--out') {
      if (i + 1 >= argv.length || argv[i + 1].startsWith('--')) throw new Error('--out 缺少输出文件路径');
      output = argv[++i];
    } else {
      throw new Error(`未知参数: ${a}`);
    }
  }
  return { input, output };
}

function main() {
  const { input, output } = parseArgs(process.argv);
  const raw = fs.readFileSync(input);
  if (raw.length !== 90238464) {
    throw new Error(`输入固件大小异常: ${raw.length} B（必须为 S5 V2.9 标准 90238464 B）`);
  }
  const model = raw.subarray(0x00C, 0x01C).toString('ascii').split('\0')[0];
  if (model !== 'MC801') {
    throw new Error(`输入固件机型错误: "${model}"（仅支持 MC801）`);
  }
  const o3 = 0x2EC + 3 * 0x5C;
  const off3 = raw.readUInt32LE(o3 + 0x0C) + 0x200;
  const size3 = raw.readUInt32LE(o3 + 0x10);
  const sha3In = raw.subarray(o3 + 0x1C, o3 + 0x3C).toString('hex');
  const iv3 = raw.subarray(o3 + 0x3C, o3 + 0x4C);

  const prog = aes5CbcDecrypt(raw.subarray(off3, off3 + size3), AES5_KEY, iv3);
  if (sha256(prog) !== sha3In) {
    throw new Error('输入固件组件 [3] program 明文 SHA-256 与容器表不符，拒绝生成测试包');
  }
  const gateOff = GATE_CAVE_VA - PROG_BASE_LOW;
  const matchedGate = KNOWN_GATES.find(
    (g) => sha256(prog.subarray(gateOff, gateOff + g.size)) === g.sha256
  );
  const gateTag = matchedGate ? `${matchedGate.id} (${matchedGate.size} B)` : 'unknown/stock (未识别 v2.0/v2.1 门禁)';
  const flipOff = FLIP_VA - PROG_BASE_LOW;
  if (prog[flipOff] !== 0x65) {
    throw new Error(`预期 VA 0x${FLIP_VA.toString(16)} 为 0x65 ('e')，实得 0x${prog[flipOff].toString(16)}`);
  }

  prog[flipOff] ^= 0x01; // 0x65 ('e') -> 0x64 ('d'), 恰好翻转 1 bit

  const inSha = sha256(raw);
  const cipherNew = aes5CbcEncrypt(prog, AES5_KEY, iv3);
  if (!aes5CbcDecrypt(cipherNew, AES5_KEY, iv3).equals(prog)) {
    throw new Error('AES-5 加密回环校验失败');
  }
  const pkg = Buffer.from(raw);
  cipherNew.copy(pkg, off3);
  const sha3New = sha256(prog);
  Buffer.from(sha3New, 'hex').copy(pkg, o3 + 0x1C);
  const crcNew = (zlib.crc32(pkg.subarray(0x200)) >>> 0);
  pkg.writeUInt32LE(crcNew, 0x40);

  const outSha = sha256(pkg);
  if (inSha === DEFAULT_SAFE_UPDATER_V2_SHA256) {
    if (crcNew !== EXPECTED_1BIT_V2_CRC32 || outSha !== EXPECTED_1BIT_V2_SHA256) {
      throw new Error(`v2 单 bit 测试包校验值偏离预期！crc=0x${crcNew.toString(16)}, sha256=${outSha}`);
    }
  }

  fs.writeFileSync(output, pkg);
  console.log(`已生成单 bit 救砖区拦截测试包: ${output}`);
  console.log(`  底座门禁 : ${gateTag}`);
  console.log(`  翻转位点 : VA 0x${FLIP_VA.toString(16).toUpperCase()} (0x65 -> 0x64, XOR 0x01)`);
  console.log(`  外层 CRC32: 0x${crcNew.toString(16).toUpperCase().padStart(8, '0')}`);
  console.log(`  文件 SHA-256: ${outSha}${inSha === DEFAULT_SAFE_UPDATER_V2_SHA256 ? ' (精确匹配 v2.0 预期值)' : ''}`);
}

main();
