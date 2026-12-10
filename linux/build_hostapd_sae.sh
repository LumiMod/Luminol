#!/usr/bin/env bash
# ============================================================================
# Reproducible static ARMv7 soft-float hostapd-2.11 (WPA3-SAE + MFP) builder
# for Panasonic DC-S5 CPU3 Linux 3.18.18 (e_flags=0x05000200, Zero-FPU).
#
# Licensing Notice:
#   - hostapd (w1.fi/hostap) is licensed under BSD-3-Clause.
#   - wolfSSL (when used as crypto backend) is licensed under GPLv2+ (or
#     commercial license). Do NOT commit prebuilt static wolfSSL binaries
#     into this repository; build locally or distribute with full GPLv2
#     source correspondence.
#
# Output:
#   build/hostapd_sae  (gitignored; consumed automatically by
#                       tools/build_net_firmware.py and tools/verify_s5_sae.py)
#
# Prerequisites (Debian/Ubuntu):
#   sudo apt-get install -y gcc-arm-linux-gnueabi make curl tar pkg-config
# ============================================================================
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
OUT_BIN="${1:-$ROOT_DIR/build/hostapd_sae}"
CROSS="${CROSS_COMPILE:-arm-linux-gnueabi-}"
HOSTAPD_VER="${HOSTAPD_VER:-2.11}"
WOLFSSL_VER="${WOLFSSL_VER:-5.7.6-stable}"
LIBNL_VER="${LIBNL_VER:-3.11.0}"
LIBNL_SHA256="${LIBNL_SHA256:-bb726c6d7a08b121319196215a0a2433a5c3d6a22f3c4223a2090505b03d43a6}"
WOLFSSL_SHA256="${WOLFSSL_SHA256:-}"
HOSTAPD_SHA256="${HOSTAPD_SHA256:-206e7c799b678572c2e3d12030238784bc4a9f82323b0156b4c9466f1498915d}"

verify_sha256() {
    local file="$1" expected="$2" label="$3"
    local actual
    actual="$(sha256sum "$file" | awk '{print $1}')"
    if [ -n "$expected" ]; then
        if [ "$actual" != "$expected" ]; then
            echo "ERROR: SHA-256 mismatch for $label: expected $expected, got $actual" >&2
            exit 1
        fi
        echo "[PASS] Verified $label SHA-256=$actual"
    else
        echo "[WARN] No pinned SHA-256 for $label (actual=$actual); set *_SHA256 to enforce."
    fi
}

command -v "${CROSS}gcc" >/dev/null 2>&1 || {
    echo "ERROR: ${CROSS}gcc not found. Install gcc-arm-linux-gnueabi or set CROSS_COMPILE." >&2
    exit 1
}

WORK="$(mktemp -d /tmp/s5-hostapd-sae-XXXXXX)"
trap 'rm -rf "$WORK"' EXIT
SYSROOT="$WORK/sysroot"
mkdir -p "$SYSROOT" "$(dirname "$OUT_BIN")"

COMMON_CFLAGS="-march=armv7-a -marm -mfloat-abi=soft -Os -ffunction-sections -fdata-sections"
COMMON_LDFLAGS="-static -Wl,--gc-sections"

echo "[1/3] Building static soft-float libnl-${LIBNL_VER}..."
curl -fsSL "https://github.com/thom311/libnl/releases/download/libnl${LIBNL_VER//./_}/libnl-${LIBNL_VER}.tar.gz" \
    -o "$WORK/libnl.tar.gz"
verify_sha256 "$WORK/libnl.tar.gz" "$LIBNL_SHA256" "libnl-${LIBNL_VER}.tar.gz"
tar xf "$WORK/libnl.tar.gz" -C "$WORK"
(
    cd "$WORK/libnl-${LIBNL_VER}"
    CC="${CROSS}gcc" AR="${CROSS}ar" RANLIB="${CROSS}ranlib" \
    CFLAGS="$COMMON_CFLAGS" \
    ./configure --host=arm-linux-gnueabi --prefix="$SYSROOT" \
        --enable-static --disable-shared --disable-cli --disable-pthreads >/dev/null
    make -j"$(nproc)" -C lib libnl-3.la libnl-genl-3.la >/dev/null
    make -C lib install-libLTLIBRARIES >/dev/null
    make install-nobase_libnlincludeHEADERS >/dev/null || cp -a include/netlink "$SYSROOT/include/"
)

echo "[2/3] Building static soft-float wolfSSL ${WOLFSSL_VER}..."
curl -fsSL "https://github.com/wolfSSL/wolfssl/archive/refs/tags/v${WOLFSSL_VER}.tar.gz" \
    -o "$WORK/wolfssl.tar.gz"
verify_sha256 "$WORK/wolfssl.tar.gz" "$WOLFSSL_SHA256" "wolfssl-v${WOLFSSL_VER}.tar.gz"
tar xf "$WORK/wolfssl.tar.gz" -C "$WORK"
(
    cd "$WORK/wolfssl-${WOLFSSL_VER}"
    ./autogen.sh >/dev/null 2>&1 || true
    CC="${CROSS}gcc" AR="${CROSS}ar" RANLIB="${CROSS}ranlib" \
    CFLAGS="$COMMON_CFLAGS -DWOLFSSL_PUBLIC_MP" \
    ./configure --host=arm-linux-gnueabi --prefix="$SYSROOT" \
        --enable-static --disable-shared --enable-wpas --enable-sae \
        --enable-aesccm --enable-cmac --enable-ecc --enable-keygen \
        --disable-examples --disable-crypttests >/dev/null
    make -j"$(nproc)" install >/dev/null
)

echo "[3/3] Building static soft-float hostapd-${HOSTAPD_VER} (WPA3-SAE + MFP + VHT)..."
curl -fsSL "https://w1.fi/releases/hostapd-${HOSTAPD_VER}.tar.gz" -o "$WORK/hostapd.tar.gz"
verify_sha256 "$WORK/hostapd.tar.gz" "$HOSTAPD_SHA256" "hostapd-${HOSTAPD_VER}.tar.gz"
tar xf "$WORK/hostapd.tar.gz" -C "$WORK"
cat > "$WORK/hostapd-${HOSTAPD_VER}/hostapd/.config" <<'EOF'
CONFIG_DRIVER_NL80211=y
CONFIG_LIBNL32=y
CONFIG_IEEE80211N=y
CONFIG_IEEE80211AC=y
CONFIG_IEEE80211W=y
CONFIG_SAE=y
CONFIG_TLS=wolfssl
CONFIG_NO_STDOUT_DEBUG=y
CONFIG_NO_RADIUS=y
CONFIG_NO_ACCOUNTING=y
CONFIG_NO_VLAN=y
EOF
(
    cd "$WORK/hostapd-${HOSTAPD_VER}/hostapd"
    make -j"$(nproc)" \
        CC="${CROSS}gcc" \
        CFLAGS="$COMMON_CFLAGS -I$SYSROOT/include -I$SYSROOT/include/libnl3" \
        LIBS="-L$SYSROOT/lib -lnl-genl-3 -lnl-3 -lwolfssl -lm" \
        LDFLAGS="$COMMON_LDFLAGS" \
        hostapd >/dev/null
    "${CROSS}strip" -s hostapd
    cp hostapd "$OUT_BIN"
    chmod 0755 "$OUT_BIN"
)

echo "[PASS] Built $OUT_BIN ($(stat -c%s "$OUT_BIN") bytes, SHA-256=$(sha256sum "$OUT_BIN" | awk '{print $1}'))"
