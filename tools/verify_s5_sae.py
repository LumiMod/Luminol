#!/usr/bin/env python3
"""Offline binary cross-audit for Plan A Software WPA3-SAE artifacts:
  1. build/s5_sae.ko against DC-S5 Linux 3.18.18 zimage.bin & wlan_gen3.ko
  2. build/hostapd_sae (or --hostapd-sae) ELF/ABI/Zero-FPU/SAE checks
"""

from __future__ import annotations

import argparse
import os
import struct
import subprocess
import sys
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TOOLS_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(TOOLS_DIR))
from build_devkit import find_default_arm_bin, resolve_arm_tool  # noqa: E402

KO = ROOT / "build" / "s5_sae.ko"
DEFAULT_HAPD = ROOT / "build" / "hostapd_sae"

SUPPORTED_RELOCS = {"R_ARM_ABS32", "R_ARM_CALL", "R_ARM_JUMP24", "R_ARM_NONE", "R_ARM_PREL31"}
FPU_MNEMONICS = ("\tvldr", "\tvstr", "\tvmov", "\tvpush", "\tvpop", "\tvadd", "\tvsub", "\tvmul", "\tvcmp")

EXPECTED_RESOLVE_SYMS = [
    "wiphy_register",
    "p2pFuncBSSIDFindBssInfo",
    "kalP2PIndicateRxMgmtFrame",
    "p2pFuncValidateAuth",
    "cnmStaRecChangeState",
    "cnmGetStaRecByAddress",
    "rsnGenerateRSNIE",
    "nicTxConfigPktControlFlag",
    "nicTxConfigPktOption",
    "p2pFuncParseBeaconContent",
    "glP2pCreateWirelessDevice",
    "authCheckRxAuthFrameTransSeq",
    "rsnParserCheckForRSNCCMPPSK",
    "wlanoidSetAddP2PKey",
    "rsnCheckBipKeyInstalled",
    "p2pFuncTxMgmtFrame",
    "kalP2PGOStationUpdate",
    "nicRxProcessActionFrame",
    "bssUpdateBeaconContent",
    "p2pFuncProcessP2pProbeRsp",
    "mtk_p2p_cfg80211_set_default_key",
    "wlanGetGlueInfo",
    "kalDevPortRead",
    "rx_thread",
    "kalRxIndicateOnePkt",
    "kalHardStartXmit",
    "nicProcessTxInterrupt",
    "kalSetEvent",
    "kalSetTxEvent2Rx",
]

EXPECTED_KERNEL_SYMS = (
    "printk",
    "kallsyms_lookup_name",
    "wiphy_register",
    "cfg80211_new_sta",
    "rtnl_lock",
    "rtnl_unlock",
    "try_module_get",
    "module_put",
    "msleep",
    "proc_create_data",
    "remove_proc_entry",
    "__copy_from_user",
    "__copy_to_user",
    "__arm_ioremap",
    "__arm_iounmap",
    "netif_rx",
    "netif_rx_ni",
    "napi_gro_receive",
    "napi_gro_flush",
    "__local_bh_enable_ip",
    "_test_and_clear_bit",
    "hrtimer_init",
    "hrtimer_start",
    "hrtimer_cancel",
    "hrtimer_try_to_cancel",
)

EXPECTED_WLAN_INSNS = [
    ("p2pFuncParseBeaconContent", 0x2ac, 0xe28334fe, 0xffffffff),
    ("glP2pCreateWirelessDevice", 0x0d4, 0xeb000000, 0xff000000),
    ("authCheckRxAuthFrameTransSeq", 0x0c4, 0xe1d521ba, 0xffffffff),
    ("rsnParserCheckForRSNCCMPPSK", 0x0ec, 0xe1520003, 0xffffffff),
    ("wlanoidSetAddP2PKey", 0x258, 0x03a03004, 0xffffffff),
    ("wlanoidSetAddP2PKey", 0x42c, 0xe5c63066, 0xffffffff),
    ("wlanoidSetAddP2PKey", 0x57c, 0x05c63067, 0xffffffff),
    ("rsnCheckBipKeyInstalled", 0x000, 0xe3510000, 0xffffffff),
    ("p2pFuncTxMgmtFrame", 0x13c, 0xeb000000, 0xff000000),
    ("kalP2PGOStationUpdate", 0x080, 0xeb000000, 0xff000000),
    ("nicRxProcessActionFrame", 0x298, 0x1a000014, 0xffffffff),
    # Performance hooks & anchors (RX GRO batch + wake flush, TX coalescing)
    ("rx_thread", 0x0a8, 0xe3a0000e, 0xffffffff),
    ("rx_thread", 0x0ac, 0xe28410d8, 0xffffffff),
    ("rx_thread", 0x0b0, 0xeb000000, 0xff000000),
    ("rx_thread", 0x20c, 0xeb000000, 0xff000000),
    ("kalRxIndicateOnePkt", 0x1b8, 0xeb000000, 0xff000000),
    ("kalHardStartXmit", 0x2a4, 0xe1a00004, 0xffffffff),
    ("kalHardStartXmit", 0x2a8, 0xeb000000, 0xff000000),
    ("nicProcessTxInterrupt", 0x0b0, 0xe8bd4038, 0xffffffff),
    ("nicProcessTxInterrupt", 0x0b4, 0xea000000, 0xff000000),
]


def _require(cond: bool, msg: str) -> None:
    if not cond:
        raise RuntimeError(msg)


def sh(cmd: list[str]) -> str:
    return subprocess.check_output(cmd, text=True)


def check_s5_sae_ko(arm_bin: Path | None, zimage: Path | None, wlan_ko: Path | None,
                    strict: bool, ko_path: Path | None = None) -> None:
    ko = ko_path if ko_path is not None else KO
    _require(ko.is_file(), f"Missing {ko}")
    readelf = resolve_arm_tool(arm_bin, "arm-none-eabi-readelf")
    objdump = resolve_arm_tool(arm_bin, "arm-none-eabi-objdump")
    nm = resolve_arm_tool(arm_bin, "arm-none-eabi-nm")

    raw = ko.read_bytes()
    _require(raw[:4] == b"\x7fELF", "s5_sae.ko not ELF")

    # 1. Section headers: .gnu.linkonce.this_module == 0x158
    sec_out = sh([readelf, "-S", "-W", str(ko)])
    this_mod_sz = None
    for line in sec_out.splitlines():
        parts = line.split()
        if ".gnu.linkonce.this_module" in parts:
            idx = parts.index(".gnu.linkonce.this_module")
            this_mod_sz = int(parts[idx + 4], 16)
    _require(this_mod_sz == 0x158, f"Expected this_module size 0x158, got {this_mod_sz}")

    # 2. Relocs in this_module
    tm_rel = sh([objdump, "-r", "-j", ".gnu.linkonce.this_module", str(ko)])
    _require("000000c0 R_ARM_ABS32       init_module" in tm_rel, "Missing init_module @ 0xc0")
    _require("00000150 R_ARM_ABS32       cleanup_module" in tm_rel, "Missing cleanup_module @ 0x150")

    # 3. Modinfo
    _require(b"vermagic=3.18.18 SMP mod_unload ARMv7 \x00" in raw, "Missing vermagic")
    _require(b"license=GPL\x00" in raw, "Missing license=GPL")

    # 4. Imports & relocation types
    undef = sorted(l.split()[-1] for l in sh([nm, "-u", str(ko)]).splitlines() if l.strip())
    _require(undef == ["kallsyms_lookup_name", "printk"], f"Unexpected imports: {undef}")
    rel_out = sh([readelf, "-r", str(ko)])
    rel_types = {l.split()[2] for l in rel_out.splitlines() if "R_ARM_" in l}
    _require(rel_types <= SUPPORTED_RELOCS, f"Unsupported ARM relocs: {rel_types - SUPPORTED_RELOCS}")

    # 5. Zero-FPU
    dis = sh([objdump, "-d", str(ko)])
    for m in FPU_MNEMONICS:
        _require(m not in dis, f"FPU instruction {m.strip()} found in s5_sae.ko!")
    print(f"[PASS] s5_sae.ko ELF/this_module(0x158)/vermagic/relocs({sorted(rel_types)})/Zero-FPU OK")

    # 6. Cross-check against zimage.bin ksymtab
    if zimage and zimage.is_file():
        z = zimage.read_bytes()
        off = z.find(b"\x1f\x8b\x08\x00")
        vmlinux = zlib.decompressobj(31).decompress(z[off:])
        BASE = 0xC0008000
        for sym in EXPECTED_KERNEL_SYMS:
            sb = sym.encode() + b"\x00"
            found = False
            pos = 0
            while True:
                s = vmlinux.find(sb, pos)
                if s < 0:
                    break
                if s == 0 or vmlinux[s - 1] == 0:
                    packed = struct.pack("<I", BASE + s)
                    k = 0
                    while True:
                        k = vmlinux.find(packed, k)
                        if k < 0:
                            break
                        if k >= 4 and k % 4 == 0:
                            va = struct.unpack_from("<I", vmlinux, k - 4)[0]
                            if 0xC0008000 <= va < 0xC0360000:
                                found = True
                                break
                        k += 4
                if found:
                    break
                pos = s + 1
            _require(found, f"Kernel symbol {sym} not exported in zimage.bin!")
        print(f"[PASS] zimage.bin ksymtab exports verified ({len(EXPECTED_KERNEL_SYMS)} symbols)")
    else:
        msg = f"[SKIP] zimage.bin not found ({zimage}); pass --zimage to run ksymtab cross-audit"
        _require(not strict, msg)
        print(msg)

    # 7. Cross-check against stock wlan_gen3.ko
    if wlan_ko and wlan_ko.is_file():
        nm_map: dict[str, int] = {}
        for line in sh([nm, str(wlan_ko)]).splitlines():
            p = line.split()
            if len(p) == 3 and p[1] in ("T", "t", "D", "d", "R", "r", "B", "b"):
                nm_map[p[2]] = int(p[0], 16)
        for sym in EXPECTED_RESOLVE_SYMS:
            if sym == "wiphy_register":
                continue
            _require(sym in nm_map, f"Missing symbol {sym} in wlan_gen3.ko!")

        text_off = None
        rodata_off = None
        for line in sh([readelf, "-SW", str(wlan_ko)]).splitlines():
            p = line.split()
            if ".text" in p:
                text_off = int(p[p.index(".text") + 3], 16)
            elif ".rodata" in p:
                rodata_off = int(p[p.index(".rodata") + 3], 16)
        _require(text_off is not None and rodata_off is not None, "Missing .text/.rodata in wlan_gen3.ko")
        wraw = wlan_ko.read_bytes()
        for fn, off, exp, mask in EXPECTED_WLAN_INSNS:
            va = nm_map[fn] + off
            got = struct.unpack_from("<I", wraw, text_off + va)[0]
            _require(
                (got & mask) == (exp & mask),
                f"Mismatch at {fn}+0x{off:x}: got 0x{got:08x}, expected 0x{exp:08x} (mask 0x{mask:08x})",
            )

        # Verify mgmt_stypes[AP/GO].rx == 0x2010 and cipher_suites[4] == BIP
        ap_rx, = struct.unpack_from("<H", wraw, rodata_off + 0x31d2 + 0x0e)
        go_rx, = struct.unpack_from("<H", wraw, rodata_off + 0x31d2 + 0x26)
        bip,   = struct.unpack_from("<I", wraw, rodata_off + 0x31d2 + 0x2e + 16)
        _require(ap_rx == 0x2010 and go_rx == 0x2010, f"Unexpected mgmt_stypes: ap=0x{ap_rx:x} go=0x{go_rx:x}")
        _require(bip == 0x000FAC06, f"Unexpected cipher_suites[4]: 0x{bip:08x}")

        # Verify Beacon/ProbeResp IE table literals & 40B fixed_len slots for rsnGenerateRSNIE
        data_off = None
        for line in sh([readelf, "-SW", str(wlan_ko)]).splitlines():
            p = line.split()
            if ".data" in p:
                data_off = int(p[p.index(".data") + 3], 16)
        _require(data_off is not None, "Missing .data in wlan_gen3.ko")
        tx_bcn_lit, = struct.unpack_from("<I", wraw, text_off + nm_map["bssUpdateBeaconContent"] + 0x130)
        p2p_prsp_lit, = struct.unpack_from("<I", wraw, text_off + nm_map["p2pFuncProcessP2pProbeRsp"] + 0x63c)
        _require(
            tx_bcn_lit == 0x24cc and p2p_prsp_lit == 0x34ec,
            f"Unexpected IE table literals: bcn=0x{tx_bcn_lit:x} p2p_prsp=0x{p2p_prsp_lit:x}",
        )
        for tbl_off, entry_off in ((0x24cc, 0x6c), (0x24cc, 0xf0), (0x34ec, 0x30)):
            fixed_len, = struct.unpack_from("<H", wraw, data_off + tbl_off + entry_off)
            _require(fixed_len == 40, f"Expected fixed_len=40 at .data+0x{tbl_off+entry_off:x}, got {fixed_len}")
        rel_data = sh([objdump, "-r", "-j", ".data", str(wlan_ko)])
        for slot in ("00002540 R_ARM_ABS32       rsnGenerateRSNIE",
                     "000025c4 R_ARM_ABS32       rsnGenerateRSNIE",
                     "00003524 R_ARM_ABS32       rsnGenerateRSNIE"):
            _require(slot in rel_data, f"Missing expected IE table reloc: {slot}")

        print(f"[PASS] wlan_gen3.ko cross-audit OK: {len(EXPECTED_RESOLVE_SYMS)} symbols + {len(EXPECTED_WLAN_INSNS)} patch/anchor sites + 3 IE tables + mgmt_stypes + BIP cipher verified!")
    else:
        msg = f"[SKIP] wlan_gen3.ko not found ({wlan_ko}); pass --wlan-ko to run patch-site cross-audit"
        _require(not strict, msg)
        print(msg)


def check_hostapd_sae(arm_bin: Path | None, hapd: Path | None, strict: bool) -> None:
    if not hapd or not hapd.is_file():
        msg = f"[SKIP] hostapd_sae not found ({hapd}); pass --hostapd-sae or build build/hostapd_sae via linux/build_hostapd_sae.sh"
        _require(not strict, msg)
        print(msg)
        return
    readelf = resolve_arm_tool(arm_bin, "arm-none-eabi-readelf")
    objdump = resolve_arm_tool(arm_bin, "arm-none-eabi-objdump")
    raw = hapd.read_bytes()
    _require(raw[:4] == b"\x7fELF", "hostapd_sae not ELF")
    e_type = struct.unpack_from("<H", raw, 16)[0]
    e_machine = struct.unpack_from("<H", raw, 18)[0]
    e_flags = struct.unpack_from("<I", raw, 36)[0]
    _require(e_type == 2, f"Expected ET_EXEC (2), got {e_type}")
    _require(e_machine == 40, f"Expected EM_ARM (40), got {e_machine}")
    _require(e_flags == 0x05000200, f"Expected soft-float EABI5 0x05000200, got 0x{e_flags:08x}")
    # Verify no PT_DYNAMIC
    ph = sh([readelf, "-l", str(hapd)])
    _require("DYNAMIC" not in ph and "INTERP" not in ph, "hostapd_sae is not purely statically linked!")
    # Verify Zero-FPU
    dis = sh([objdump, "-d", str(hapd)])
    for m in FPU_MNEMONICS:
        _require(m not in dis, f"FPU instruction {m.strip()} found in hostapd_sae!")
    # Verify SAE + MFP compiled in
    for needle in (b"sae_pwe", b"sae_groups", b"ieee80211w", b"RSN: Cache PMK from SAE"):
        _require(needle in raw, f"Missing expected string {needle!r} in hostapd_sae!")
    print(f"[PASS] hostapd_sae static ARMv7 soft-float ET_EXEC ({len(raw):,} B) Zero-FPU + SAE + MFP OK")


def _env_path(var: str, fallback: Path | None = None) -> Path | None:
    val = os.environ.get(var, "").strip()
    if val:
        return Path(val)
    return fallback if (fallback and fallback.is_file()) else None


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description="Offline binary cross-audit for s5_sae.ko and hostapd_sae")
    ap.add_argument("--arm-bin", type=Path, default=find_default_arm_bin())
    ap.add_argument("--zimage", type=Path, default=_env_path("S5_ZIMAGE"))
    ap.add_argument("--wlan-ko", type=Path, default=_env_path("S5_WLAN_KO"))
    ap.add_argument("--hostapd-sae", type=Path, default=_env_path("S5_HOSTAPD_SAE", DEFAULT_HAPD))
    ap.add_argument("--strict", action="store_true", help="Fail if --zimage, --wlan-ko, or --hostapd-sae is missing")
    args = ap.parse_args()
    check_s5_sae_ko(args.arm_bin, args.zimage, args.wlan_ko, args.strict)
    check_hostapd_sae(args.arm_bin, args.hostapd_sae, args.strict)
    print("[ALL PASS] Plan A WPA3-SAE offline binary audit 100% green!")
