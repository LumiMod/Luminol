"""Install the paired flow20 build on a Luminol S5 card, keeping unrelated plugins."""
import argparse
import os
from pathlib import Path
import shutil
import tempfile

ROOT = Path(__file__).resolve().parents[1]
LIST = Path("MODS/LIST.TXT")


def enable(data):
    lines = data.decode("utf-8-sig").splitlines()
    result = []
    for line in lines:
        name = line.strip().lower()
        if name in ("range.s5p", "pbbatch.s5p"):
            result.append("# " + line)
        elif name.lstrip("# ").strip() != "flow20.s5p":
            result.append(line)
    result.append("flow20.s5p")
    return ("\n".join(result) + "\n").encode("utf-8")


def replace(path, data):
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as tmp:
        tmp.write(data)
        tmp.flush()
        os.fsync(tmp.fileno())
    try:
        os.replace(tmp.name, path)
    finally:
        Path(tmp.name).unlink(missing_ok=True)
    if path.read_bytes() != data:
        raise IOError(f"Readback failed: {path}")


def install(card, build, backups):
    card = card.resolve(strict=True)
    if not (card / "DCIM").is_dir() or not (card / "MODS").is_dir():
        raise ValueError("Expected a camera card with DCIM and MODS")
    if backups.resolve().is_relative_to(card):
        raise ValueError("Keep backups off the card")
    targets = {
        Path("MODS/flow20.s5p"): (build / "mods/flow20.s5p").read_bytes(),
        Path("S5_DK.BIN"): (build / "S5_DK.BIN").read_bytes(),
    }
    for name in [*targets, LIST]:
        path = card / name
        if path.resolve() != path or (path.exists() and not path.is_file()):
            raise ValueError(f"Unexpected path: {path}")
    previous = {n: (card / n).read_bytes() for n in [*targets, LIST] if (card / n).exists()}
    if LIST not in previous or Path("S5_DK.BIN") not in previous or not all(targets.values()):
        raise ValueError("Missing Luminol core, plugin list or build output")
    targets[LIST] = enable(previous[LIST])
    backups.mkdir(parents=True, exist_ok=True)
    backup = Path(tempfile.mkdtemp(prefix="flow20-", dir=backups))
    for name, data in previous.items():
        (backup / name).parent.mkdir(exist_ok=True)
        replace(backup / name, data)
    print(f"Backup: {backup}")
    changed = []
    try:
        for name, data in targets.items():
            if data != previous.get(name):
                changed.append(name)
                replace(card / name, data)
    except Exception:
        for name in reversed(changed):
            if name in previous:
                replace(card / name, previous[name])
            else:
                (card / name).unlink(missing_ok=True)
        raise
    print("flow20 enabled. Eject the card safely and restart the camera.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("card", type=Path, help="Card root, e.g. G:/")
    args = parser.parse_args()
    install(args.card, ROOT / "out", Path.home() / "LuminolBackups")
