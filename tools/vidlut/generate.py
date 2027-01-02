"""Generate numbered normal and V-Log banks for the opt-in DC-S5 video plugin.

Hardware layout adapted from S5 Enhanced b08fcd3 tools/lut.py (MIT).
Copyright (c) 2026 S5 Enhanced and Lumix S5 All-in-One Community Integration Contributors.
"""
from itertools import product
from pathlib import Path

import numpy as np


def _require(ok, message):
    if not ok:
        raise ValueError(message)


def _order(coord):
    edge = tuple(v == 8 for v in coord)
    return tuple(v % 2 for v in coord), sum(edge), tuple(not v for v in edge), coord


GRID = np.array(sorted(product(range(9), repeat=3), key=_order)) * 32
INDEX = np.empty((9, 9, 9), dtype=int)
INDEX[tuple((GRID // 32).T)] = np.arange(729)
M = np.array([[.585196, .322642, .092162], [.078588, .819627, .101784], [.022794, .114217, .862989]])


def _decode(x):
    y, u, v = x.T
    red = y + 1.5748 * (v - 128)
    blue = y + 1.8556 * (u - 128)
    return np.stack([red, (y - .2126 * red - .0722 * blue) / .7152, blue], 1)


def _encode(x):
    r, g, b = x.T
    y = .2126 * r + .7152 * g + .0722 * b
    return np.stack([y, 128 + (b - y) / 1.8556, 128 + (r - y) / 1.5748], 1)


def _restore(log):
    lin = np.where(log < .181, (log - .125) / 5.6, 10 ** ((log - .598206) / .241514) - .00873)
    x = np.maximum(0, lin @ np.linalg.inv(M).T)
    x = x / (.88 + x)
    return 255 * np.where(x < .0031308, 12.92 * x, 1.055 * x ** (1 / 2.4) - .055)


def _demo(i):
    n = 17 if i <= 20 else 33
    x = np.indices((n, n, n))[::-1].reshape(3, -1).T / (n - 1)
    if i > 20:
        x = _restore(x) / 255
    warmth = ((i - 1) % 5 - 2) * .045
    gamma = [.65, .82, 1.19, 1.4, 1.02][(i - 1) // 5]
    rgb = np.clip(x ** gamma * [1 + warmth, 1, 1 - warmth], 0, 1)
    return np.round(rgb, 7).reshape(n, n, n, 3) * 255


def _read(root, i):
    name = f"{i:02}.cube"
    path = root / name
    _require(path.is_file() and not path.is_symlink(), f"Missing regular file {name}")
    size = 0
    rows = []
    domain = set()
    with path.open(encoding="utf-8-sig") as stream:
        for line in stream:
            fields = line.partition("#")[0].split()
            if not fields or fields[0] == "TITLE":
                continue
            key, *args = fields
            if key == "LUT_3D_SIZE":
                _require(not size and len(args) == 1, f"Invalid size header in {name}")
                size = int(args[0])
                _require(size == 33 or (i <= 20 and size == 17), f"Unsupported grid in {name}")
            elif key in ("DOMAIN_MIN", "DOMAIN_MAX"):
                _require(key not in domain and list(map(float, args)) == [float(key == "DOMAIN_MAX")] * 3,
                         f"Expected a 0..1 input domain in {name}")
                domain.add(key)
            else:
                _require(len(fields) == 3 and len(rows) < size ** 3, f"Invalid data in {name}")
                rows.append(list(map(float, fields)))
    _require(size and len(rows) == size ** 3, f"Incomplete grid in {name}")
    values = np.asarray(rows).reshape(size, size, size, 3) * 255
    _require(np.isfinite(values).all(), f"Non-finite value in {name}")
    return values


def _sample(cube, x):
    f = np.clip(x, 0, 255) * ((len(cube) - 1) / 255)
    q = np.minimum(f.astype(int), len(cube) - 2)
    t = f - q
    result = np.zeros_like(x, dtype=float)
    for offset in product(range(2), repeat=3):
        weight = np.where(offset, t, 1 - t).prod(1)
        result += weight[:, None] * cube[tuple((q + offset).T[::-1])]
    return result.clip(0, 255)


def _normal(cube):
    rgb = _decode(GRID).clip(0, 255)
    output = _sample(cube, rgb)
    # Preserve out-of-gamut vertices for a neutral transform.
    dst = GRID + _encode(output) - _encode(rgb)
    if np.max(np.ptp(output, axis=1)) < 1e-6:
        dst[:, 1:] = 128
    return np.rint(dst).clip(0, 255).astype(int)


def _scene_points(n, count):
    rng = np.random.default_rng(3)
    rgb = np.exp2(rng.uniform(-7, 3, (n, 1))) * rng.uniform(.02, 1, (n, 3))
    rgb[:n // 4] = np.exp2(rng.uniform(-7, 2, (n // 4, 1))) * rng.uniform(
        [.6, .32, .18], [1, .58, .4], (n // 4, 3))
    v = rgb @ M.T
    log = np.where(v < .01, 5.6 * v + .125, .241514 * np.log10(v + .00873) + .598206)
    neutrals = np.column_stack((np.linspace(32, 240, count), np.full((count, 2), 128)))
    return np.vstack([_encode(log.clip(0, 1) * 256), neutrals])


def _log_tables(cubes, direct):
    # Fit scene samples to fixed trilinear interpolation on the hardware grid.
    x = _scene_points(18000, 768) if direct else _scene_points(14000, 512)
    f = (x / 32).clip(0, 8)
    q = np.minimum(f.astype(int), 7)
    t = f - q
    a = np.zeros((len(x), 729))
    for offset in product(range(2), repeat=3):
        a[np.arange(len(x)), INDEX[tuple((q + offset).T)]] = np.where(offset, t, 1 - t).prod(1)
    gram = a.T @ a
    den = np.diag(gram) + .5
    for cube in cubes:
        def target(coords):
            values = _decode(coords)
            rgb = (values * 255 / 256).clip(0, 255) if direct else _restore(values / 256)
            return _encode(rgb if cube is None else _sample(cube, rgb))

        initial = target(GRID)
        rhs = a.T @ target(x) + .5 * initial
        table = initial
        for _ in range(75):
            table = (table + .32 * (rhs - gram @ table - .5 * table) / den[:, None]).clip(0, 255)
        if cube is None:
            axis = np.flatnonzero((GRID[:, 1:] == 128).all(1))
            axis = axis[np.argsort(GRID[axis, 0])]
            table[axis, 1:] = 128
            table[axis, 0] = np.maximum.accumulate(table[axis, 0])
        _require(np.isfinite(table).all(), "Failed to fit V-Log bank")
        yield np.rint(table).astype(int)


def _literal(values):
    if values.ndim == 1:
        return "{" + ",".join(map(str, values)) + "}"
    return "{\n" + ",\n".join(_literal(row) for row in values) + "\n}"


def generate(root: Path | None, out: Path):
    _require(np.array_equal(np.sort(INDEX.ravel()), np.arange(729)), "Invalid hardware layout")
    cubes = [_demo(i) if root is None else _read(root, i) for i in range(1, 25)]
    normal = np.array([_normal(cube) for cube in cubes[:20]])
    base = np.array(list(_log_tables([None, *cubes[:20]], False)))
    logs = np.array([*base, *_log_tables(cubes[20:], True)])
    names = ",".join(f'"{i:02} Normal"' if i <= 20 else f'"{i:02} Log"' for i in range(1, 25))
    bank = (f"static const char *const names[]={{{names}}};\n"
            f"static const uint16_t points[729][3]={_literal(GRID)};\n"
            f"static const uint8_t colors[20][729][3]={_literal(normal)};\n")
    (out / "bank.inc").write_text(bank, encoding="ascii")
    (out / "log.inc").write_text(f"static const uint8_t logs[25][729][3]={_literal(logs)};\n", encoding="ascii")
    (out / "index.inc").write_text(f"static const uint16_t index9[729]={_literal(INDEX.ravel())};\n", encoding="ascii")
    np.save(out / "bank.npy", normal)
    np.save(out / "base.npy", base)
    np.save(out / "vlog.npy", logs)
