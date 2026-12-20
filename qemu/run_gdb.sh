#!/bin/sh
# Boot the full Panasonic DC-S5 chain in QEMU (-M pvc03v) with a GDB stub.
#
# Usage:
#   ./qemu/run_gdb.sh                      # listen on tcp::1234, paused at reset (-S)
#   PVC03V_GDB_WAIT=0 ./qemu/run_gdb.sh    # listen on tcp::1234, boot immediately
#   PVC03V_GDB_PORT=2345 ./qemu/run_gdb.sh # custom GDB port
#
# Attach from another terminal:
#   gdb-multiarch -ex "set architecture arm" -ex "target remote :1234"
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$here/.." && pwd)

QEMU=${S5_QEMU:-${QEMU:-$here/build/qemu-system-arm}}
UPD=${PVC03V_UPD:-$root/out/S5___V29_DEVKIT_BASE.bin}
WORK_DIR=${PVC03V_WORK_DIR:-$root/build/pvc03v}
FLASH=${PVC03V_FULL_FLASH:-$WORK_DIR/flash_full.bin}
LOADER1=${PVC03V_LOADER1:-$WORK_DIR/00_loader1.bin}
PROGRAM=${PVC03V_PROGRAM:-$WORK_DIR/03_program.bin}
GDB_PORT=${PVC03V_GDB_PORT:-1234}
GDB_WAIT=${PVC03V_GDB_WAIT:-1}

if [ ! -x "$QEMU" ]; then
    echo "pvc03v-enabled qemu-system-arm not found: $QEMU" >&2
    echo "Build it with ./qemu/build_qemu.sh or set S5_QEMU=/path/to/qemu-system-arm." >&2
    exit 1
fi

if [ ! -f "$FLASH" ] || [ ! -f "$LOADER1" ] || [ ! -f "$PROGRAM" ]; then
    python3 "$here/mk_flash_from_upd.py" --in "$UPD" -o "$FLASH" --export-dir "$WORK_DIR"
elif [ -f "$UPD" ]; then
    python3 -c '
import sys
from pathlib import Path
sys.path.insert(0, sys.argv[1])
from qemu_common import ensure_pvc03v_flash
ensure_pvc03v_flash(Path(sys.argv[2]), Path(sys.argv[3]))
' "$root/tools" "$UPD" "$WORK_DIR"
fi

echo "[pvc03v-gdb] Listening on tcp::$GDB_PORT (wait=$GDB_WAIT)" >&2
echo "[pvc03v-gdb] Attach: gdb-multiarch -ex \"set architecture arm\" -ex \"target remote :$GDB_PORT\"" >&2

set -- -gdb "tcp::$GDB_PORT"
if [ "$GDB_WAIT" != "0" ]; then
    set -- "$@" -S
fi
qmp=${PVC03V_QMP:-/tmp/pvc03v.qmp}
if [ "$qmp" != "0" ]; then
    set -- "$@" -qmp "unix:$qmp,server,nowait"
fi
vnc=${PVC03V_VNC:-0}
if [ "$vnc" != "0" ]; then
    set -- "$@" -vnc "$vnc"
fi

PVC03V_BOOT=loader1 \
PVC03V_FLASH="$FLASH" \
PVC03V_TICKLE_11C="${PVC03V_TICKLE_11C:-1}" \
PVC03V_SKIP_MEDIA_INIT="${PVC03V_SKIP_MEDIA_INIT:-1}" \
PVC03V_SKIP_RES_SVC="${PVC03V_SKIP_RES_SVC:-1}" \
PVC03V_SKIP_PARK="${PVC03V_SKIP_PARK:-1}" \
PVC03V_SKIP_CONSOLE="${PVC03V_SKIP_CONSOLE:-1}" \
PVC03V_SKIP_SVC_WAIT="${PVC03V_SKIP_SVC_WAIT:-1}" \
exec "$QEMU" \
    -M pvc03v -smp 4 \
    -kernel "$LOADER1" \
    -device "loader,file=$PROGRAM,addr=0x86280000" \
    -display none \
    -serial mon:stdio \
    "$@"
