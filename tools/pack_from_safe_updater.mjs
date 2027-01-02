#!/usr/bin/env node
/**
 * Zero-dependency Node.js AES-5 Unpacker & Packer built STRICTLY on top of
 * lumix-s5-safe-updater's S5___V29_SAFE_UPDATER.bin!
 *
 * Guarantees:
 *   1. Preserves 0x068C7274 -> B.W 0x070F8000 and all 5,224 B of the Safe-To-Flash v2.1 gate intact.
 *   2. Encrypts modified [3]program & [7]postboot3 with 5-round AES-128-CBC, updates table SHA-256
 *      and outer CRC32, round-trip decrypt verifies, then MANDATORILY runs
 *      safe-updater/tools/verify_s5_v29_flash_safety.mjs --strict.
 *   3. Fail-closed: deletes temporary output if the safety gate fails; promotes atomically on PASS.
 */

import fs from 'fs';
import path from 'path';
import crypto from 'crypto';
import zlib from 'zlib';
import { execFileSync } from 'child_process';
import { fileURLToPath } from 'url';

const __filename = fileURLToPath(import.meta.url);
const __dirname = path.dirname(__filename);
const DEVKIT_ROOT = path.resolve(__dirname, '..');
const DEFAULT_VERIFIER = path.resolve(DEVKIT_ROOT, 'safe-updater', 'tools', 'verify_s5_v29_flash_safety.mjs');

const TABLE_BASE = 0x2EC;
const ENTRY_SIZE = 0x5C;
const DATA_BASE = 0x200;
const PROG_BASE_LOW = 0x06280000;
const GATE_VA = 0x070F8000;
const KNOWN_GATES = [
  { id: 'v2.2', size: 5384, sha256: '360cba9def93f1cdf01578fd28b6705411480c98121deb14b9d5993fe375efc8' },
  { id: 'v2.1', size: 5224, sha256: '592421bf06e434da079623a1dba3c44259d3acd6ccdf3c3a1016778d7d9f5668' },
];
const AES5_KEY = Buffer.from('194364775255595d04e48de2b15e5c2c', 'hex');

// 5-Round AES-128-CBC T-table engine (matches lumix-s5-safe-updater byte-for-byte)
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
function gmul(a, b) { let r = 0; for (let i = 0; i < 8; i++) { if (b & 1) r ^= a; a = xtime(a); b >>= 1; } return r; }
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
const ENC_RK = expandKey5(AES5_KEY);
const DEC_RK = makeDecKeys5(ENC_RK);

function aes5Encrypt(plain, ivBuf) {
  const out = Buffer.allocUnsafe(plain.length);
  let c0 = ivBuf.readUInt32BE(0), c1 = ivBuf.readUInt32BE(4), c2 = ivBuf.readUInt32BE(8), c3 = ivBuf.readUInt32BE(12);
  for (let off = 0; off < plain.length; off += 16) {
    let s0 = (plain.readUInt32BE(off) ^ c0 ^ ENC_RK[0]) >>> 0;
    let s1 = (plain.readUInt32BE(off + 4) ^ c1 ^ ENC_RK[1]) >>> 0;
    let s2 = (plain.readUInt32BE(off + 8) ^ c2 ^ ENC_RK[2]) >>> 0;
    let s3 = (plain.readUInt32BE(off + 12) ^ c3 ^ ENC_RK[3]) >>> 0;
    for (let r = 1; r <= 4; r++) {
      const b = r * 4;
      const t0 = (Te0[s0 >>> 24] ^ Te1[(s1 >>> 16) & 0xff] ^ Te2[(s2 >>> 8) & 0xff] ^ Te3[s3 & 0xff] ^ ENC_RK[b]) >>> 0;
      const t1 = (Te0[s1 >>> 24] ^ Te1[(s2 >>> 16) & 0xff] ^ Te2[(s3 >>> 8) & 0xff] ^ Te3[s0 & 0xff] ^ ENC_RK[b + 1]) >>> 0;
      const t2 = (Te0[s2 >>> 24] ^ Te1[(s3 >>> 16) & 0xff] ^ Te2[(s0 >>> 8) & 0xff] ^ Te3[s1 & 0xff] ^ ENC_RK[b + 2]) >>> 0;
      const t3 = (Te0[s3 >>> 24] ^ Te1[(s0 >>> 16) & 0xff] ^ Te2[(s1 >>> 8) & 0xff] ^ Te3[s2 & 0xff] ^ ENC_RK[b + 3]) >>> 0;
      s0 = t0; s1 = t1; s2 = t2; s3 = t3;
    }
    c0 = (((SBOX[s0 >>> 24] << 24) | (SBOX[(s1 >>> 16) & 0xff] << 16) | (SBOX[(s2 >>> 8) & 0xff] << 8) | SBOX[s3 & 0xff]) ^ ENC_RK[20]) >>> 0;
    c1 = (((SBOX[s1 >>> 24] << 24) | (SBOX[(s2 >>> 16) & 0xff] << 16) | (SBOX[(s3 >>> 8) & 0xff] << 8) | SBOX[s0 & 0xff]) ^ ENC_RK[21]) >>> 0;
    c2 = (((SBOX[s2 >>> 24] << 24) | (SBOX[(s3 >>> 16) & 0xff] << 16) | (SBOX[(s0 >>> 8) & 0xff] << 8) | SBOX[s1 & 0xff]) ^ ENC_RK[22]) >>> 0;
    c3 = (((SBOX[s3 >>> 24] << 24) | (SBOX[(s0 >>> 16) & 0xff] << 16) | (SBOX[(s1 >>> 8) & 0xff] << 8) | SBOX[s2 & 0xff]) ^ ENC_RK[23]) >>> 0;
    out.writeUInt32BE(c0, off); out.writeUInt32BE(c1, off + 4); out.writeUInt32BE(c2, off + 8); out.writeUInt32BE(c3, off + 12);
  }
  return out;
}

function aes5Decrypt(cipher, ivBuf) {
  const out = Buffer.allocUnsafe(cipher.length);
  let p0 = ivBuf.readUInt32BE(0), p1 = ivBuf.readUInt32BE(4), p2 = ivBuf.readUInt32BE(8), p3 = ivBuf.readUInt32BE(12);
  for (let off = 0; off < cipher.length; off += 16) {
    const c0 = cipher.readUInt32BE(off), c1 = cipher.readUInt32BE(off + 4), c2 = cipher.readUInt32BE(off + 8), c3 = cipher.readUInt32BE(off + 12);
    let s0 = (c0 ^ DEC_RK[0]) >>> 0, s1 = (c1 ^ DEC_RK[1]) >>> 0, s2 = (c2 ^ DEC_RK[2]) >>> 0, s3 = (c3 ^ DEC_RK[3]) >>> 0;
    for (let r = 1; r <= 4; r++) {
      const b = r * 4;
      const t0 = (Td0[s0 >>> 24] ^ Td1[(s3 >>> 16) & 0xff] ^ Td2[(s2 >>> 8) & 0xff] ^ Td3[s1 & 0xff] ^ DEC_RK[b]) >>> 0;
      const t1 = (Td0[s1 >>> 24] ^ Td1[(s0 >>> 16) & 0xff] ^ Td2[(s3 >>> 8) & 0xff] ^ Td3[s2 & 0xff] ^ DEC_RK[b + 1]) >>> 0;
      const t2 = (Td0[s2 >>> 24] ^ Td1[(s1 >>> 16) & 0xff] ^ Td2[(s0 >>> 8) & 0xff] ^ Td3[s3 & 0xff] ^ DEC_RK[b + 2]) >>> 0;
      const t3 = (Td0[s3 >>> 24] ^ Td1[(s2 >>> 16) & 0xff] ^ Td2[(s1 >>> 8) & 0xff] ^ Td3[s0 & 0xff] ^ DEC_RK[b + 3]) >>> 0;
      s0 = t0; s1 = t1; s2 = t2; s3 = t3;
    }
    out.writeUInt32BE((((INV_SBOX[s0 >>> 24] << 24) | (INV_SBOX[(s3 >>> 16) & 0xff] << 16) | (INV_SBOX[(s2 >>> 8) & 0xff] << 8) | INV_SBOX[s1 & 0xff]) ^ DEC_RK[20] ^ p0) >>> 0, off);
    out.writeUInt32BE((((INV_SBOX[s1 >>> 24] << 24) | (INV_SBOX[(s0 >>> 16) & 0xff] << 16) | (INV_SBOX[(s3 >>> 8) & 0xff] << 8) | INV_SBOX[s2 & 0xff]) ^ DEC_RK[21] ^ p1) >>> 0, off + 4);
    out.writeUInt32BE((((INV_SBOX[s2 >>> 24] << 24) | (INV_SBOX[(s1 >>> 16) & 0xff] << 16) | (INV_SBOX[(s0 >>> 8) & 0xff] << 8) | INV_SBOX[s3 & 0xff]) ^ DEC_RK[22] ^ p2) >>> 0, off + 8);
    out.writeUInt32BE((((INV_SBOX[s3 >>> 24] << 24) | (INV_SBOX[(s2 >>> 16) & 0xff] << 16) | (INV_SBOX[(s1 >>> 8) & 0xff] << 8) | INV_SBOX[s0 & 0xff]) ^ DEC_RK[23] ^ p3) >>> 0, off + 12);
    p0 = c0; p1 = c1; p2 = c2; p3 = c3;
  }
  return out;
}

const sha256 = (b) => crypto.createHash('sha256').update(b).digest('hex');

function parseEntry(raw, idx) {
  const o = TABLE_BASE + idx * ENTRY_SIZE;
  return {
    idx,
    name: raw.subarray(o, o + 12).toString('ascii').split('\0')[0],
    tableOff: o,
    off: DATA_BASE + raw.readUInt32LE(o + 0x0C),
    size: raw.readUInt32LE(o + 0x10),
    enc: raw.readUInt32LE(o + 0x18),
    sha: raw.subarray(o + 0x1C, o + 0x3C).toString('hex'),
    iv: raw.subarray(o + 0x3C, o + 0x4C),
  };
}

function cmdUnpack(inBin, outDir, indices) {
  fs.mkdirSync(outDir, { recursive: true });
  const raw = fs.readFileSync(inBin);
  const meta = { source: path.resolve(inBin), source_sha256: sha256(raw), components: {} };
  for (const idx of indices) {
    const rec = parseEntry(raw, idx);
    const slice = raw.subarray(rec.off, rec.off + rec.size);
    const plain = (rec.enc === 3 && rec.size > 0) ? aes5Decrypt(slice, rec.iv) : slice;
    const got = sha256(plain);
    if (got !== rec.sha) throw new Error(`Component [${idx}] ${rec.name} SHA mismatch: ${got} != ${rec.sha}`);
    const fname = `${String(idx).padStart(2, '0')}_${rec.name}.bin`;
    fs.writeFileSync(path.join(outDir, fname), plain);
    meta.components[fname] = { idx, size: rec.size, enc: rec.enc, sha256: got };
  }
  // Also dump exact 48-entry table bytes for QEMU in-camera Safe-To-Flash gate simulation!
  fs.writeFileSync(path.join(outDir, 'component_table_48.bin'), raw.subarray(TABLE_BASE, TABLE_BASE + 48 * ENTRY_SIZE));
  fs.writeFileSync(path.join(outDir, 'unpack_manifest.json'), JSON.stringify(meta, null, 2) + '\n');
  console.log(`[PASS] Unpacked ${indices.length} verified components from ${path.basename(inBin)} -> ${outDir}`);
}

function cmdPack(baseBin, progPath, pb3Path, osdPath, rootfs1Path, outBin, versionBcd, verifierPath) {
  const raw = Buffer.from(fs.readFileSync(baseBin));
  const progPlain = progPath ? fs.readFileSync(progPath) : null;
  const pb3Plain = pb3Path ? fs.readFileSync(pb3Path) : null;
  const osdPlain = osdPath ? fs.readFileSync(osdPath) : null;
  const rfs1Plain = rootfs1Path ? fs.readFileSync(rootfs1Path) : null;

  // 1. Verify 0x070F8000 In-Camera Safe-To-Flash gate is 100% preserved byte-for-byte!
  let progForCheck = progPlain;
  if (!progForCheck) {
    const rec3 = parseEntry(raw, 3);
    progForCheck = aes5Decrypt(raw.subarray(rec3.off, rec3.off + rec3.size), rec3.iv);
  }
  const gateOff = GATE_VA - PROG_BASE_LOW;
  const matchedGate = KNOWN_GATES.find(
    (g) => sha256(progForCheck.subarray(gateOff, gateOff + g.size)) === g.sha256,
  );
  if (!matchedGate) {
    const gotSha = sha256(progForCheck.subarray(gateOff, gateOff + KNOWN_GATES[0].size));
    throw new Error(`ABORT: In-Camera Safe-To-Flash gate @ 0x070F8000 was mutated! got=${gotSha}`);
  }
  const gateSha = matchedGate.sha256;

  // 2. Bump 4 BCD version fields cleanly
  for (const off of [0x01C, 0x01E, 0x2BC, 0x2BE]) raw.writeUInt16LE(versionBcd, off);
  if (!raw.subarray(0x000, 0x040).equals(raw.subarray(0x2A0, 0x2E0))) {
    throw new Error('Outer/inner 0x40 UPD header mismatch!');
  }

  // 3. Re-encrypt modified component(s) with AES-5 and round-trip verify
  const targets = [];
  const allowParts = [];
  if (progPlain) targets.push([3, progPlain]);
  if (pb3Plain) { targets.push([7, pb3Plain]); allowParts.push('postboot3'); }
  if (osdPlain) { targets.push([20, osdPlain]); allowParts.push('osdover'); }
  if (rfs1Plain) { targets.push([30, rfs1Plain]); allowParts.push('rootfs1'); }
  for (const [idx, plain] of targets) {
    const rec = parseEntry(raw, idx);
    if (plain.length !== rec.size) throw new Error(`Size mismatch for [${idx}] ${rec.name}`);
    const enc = aes5Encrypt(plain, rec.iv);
    if (!aes5Decrypt(enc, rec.iv).equals(plain)) throw new Error(`AES-5 round-trip failed for [${idx}] ${rec.name}`);
    enc.copy(raw, rec.off);
    Buffer.from(sha256(plain), 'hex').copy(raw, rec.tableOff + 0x1C);
  }

  // 4. Update outer CRC32
  const crc = (zlib.crc32(raw.subarray(0x200)) >>> 0);
  raw.writeUInt32LE(crc, 0x40);

  // 5. Fail-closed write to .tmp -> mandatory lumix-s5-safe-updater --strict verification -> atomic rename
  fs.mkdirSync(path.dirname(path.resolve(outBin)), { recursive: true });
  const tmpOut = outBin + '.tmp';
  fs.writeFileSync(tmpOut, raw);

  console.log(`[GATE 4] Running mandatory lumix-s5-safe-updater --strict verifier on ${path.basename(tmpOut)}...`);
  const verifyArgs = [verifierPath, tmpOut, '--strict'];
  if (allowParts.length > 0) verifyArgs.push('--allow-partition', allowParts.join(','));
  try {
    execFileSync(process.execPath, verifyArgs, { stdio: 'inherit' });
  } catch (err) {
    try { fs.unlinkSync(tmpOut); } catch {}
    throw new Error('Mandatory lumix-s5-safe-updater --strict safety gate FAILED! Temporary firmware deleted.');
  }

  fs.renameSync(tmpOut, outBin);
  const finalSha = sha256(raw);
  const bodyVer = progForCheck.readUInt16LE(0x063B0000 - PROG_BASE_LOW);
  const manifest = {
    base_safe_updater: path.resolve(baseBin),
    output: path.resolve(outBin),
    size_bytes: raw.length,
    version_bcd: '0x' + versionBcd.toString(16).padStart(4, '0'),
    body_version_bcd: '0x' + bodyVer.toString(16).padStart(4, '0'),
    outer_crc32: '0x' + crc.toString(16).padStart(8, '0'),
    sha256: finalSha,
    in_camera_safe_gate_sha256: gateSha,
    program_sha256: sha256(progForCheck),
    postboot3_modified: Boolean(pb3Plain),
    osdover_modified: Boolean(osdPlain),
    osdover_sha256: osdPlain ? sha256(osdPlain) : null,
    rootfs1_modified: Boolean(rfs1Plain),
    rootfs1_sha256: rfs1Plain ? sha256(rfs1Plain) : null,
    verified_by_safe_updater_strict: true,
  };
  fs.writeFileSync(outBin + '.manifest.json', JSON.stringify(manifest, null, 2) + '\n');
  console.log(`[PASS] Atomic publish: ${outBin} (CRC32=${manifest.outer_crc32}, SHA-256=${finalSha})`);
}

function main() {
  const args = process.argv.slice(2);
  const get = (flag, def = null) => { const i = args.indexOf(flag); return i >= 0 ? args[i + 1] : def; };
  if (args.includes('--unpack')) {
    const idxStr = get('--indices', '3,7');
    const indices = idxStr.split(',').map((s) => parseInt(s.trim(), 10));
    cmdUnpack(get('--in'), get('--out-dir'), indices);
  } else if (args.includes('--pack')) {
    const rawVer = (get('--version-bcd', '0x0300') || '').trim();
    if (!/^0x[0-9]{4}$/i.test(rawVer)) {
      console.error(`[FAIL] Invalid --version-bcd "${rawVer}": must be 4-digit BCD with 0x prefix (e.g. 0x0300 or 0x0290; do not omit 0x!)`);
      process.exit(1);
    }
    const ver = parseInt(rawVer, 16);
    if (!Number.isInteger(ver) || ver <= 0 || ver > 0x9999) {
      console.error(`[FAIL] Out-of-range --version-bcd "${rawVer}"`);
      process.exit(1);
    }
    cmdPack(get('--base'), get('--program'), get('--postboot3'), get('--osdover'), get('--rootfs1'), get('--out'), ver, get('--verifier', DEFAULT_VERIFIER));
  } else {
    console.error('Usage: --unpack --in <fw.bin> --out-dir <dir> [--indices 3,7,20,30]  |  --pack --base <safe.bin> [--program <03.bin>] [--postboot3 <07.bin>] [--osdover <20.bin>] [--rootfs1 <30.bin>] --out <out.bin>');
    process.exit(1);
  }
}

main();
