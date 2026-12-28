"""Independent S5 G28 still-curve reference for the lc3curve host and QEMU tests.

Run with --self-test (generated grids, no firmware) or a local DC-S5 V2.90
03_program.bin. No camera, third-party packages, C arrays or firmware output.
This tests a relative scene exposure model, not measured JPEG or ISO accuracy.
"""
import argparse
import hashlib
import json
import math
import statistics
import struct
from itertools import accumulate
from pathlib import Path

BLACK, STOP, RECORD = 4096, 1 << 17, 156
QUANTA = (1, 2, 8)  # cumulative knots at nominal 12, 11 and 9 bits
# ARRI, ALEXA Log C Curve - Usage in VFX (2017), p. 9, SUP 3.x, EI 800.
CUT, A, B, C, D, E, F = .010591, 5.555556, .052272, .247190, .385537, 5.367655, .092809


def _require(condition, message):
    if not condition:
        raise ValueError(message)


def _grid(record, count):
    _require(len(record) == RECORD and record[:3] == bytes((count, 17, 12)), "unexpected G%d header" % count)
    widths = record[12:12+count]
    _require(max(widths) < 17, "invalid input width")
    x = [0, *accumulate(1 << w for w in widths)]
    y = [0, *accumulate(struct.unpack_from("<%dH" % count, record, 60))]
    _require(BLACK in x and x[-1] >= STOP and y[x.index(BLACK)] == 512 and y[-1] < 4096,
             "unexpected grid extent or V-Log black")
    return x, y


def _scale(x, y):
    # Invert alternate positive knots (Panasonic V-Log/V-Gamut manual p. 4).
    # Keep the others out of the estimate to check the fitted input scale.
    samples = [(i - BLACK, j) for i, j in zip(x, y) if i > BLACK]
    _require(len(samples) >= 2 and samples[0][1] > 512, "invalid positive V-Log samples")
    ratios = []
    for dx, code in samples[::2]:
        v = code / 4096
        exposure = (v - .125) / 5.6 if v < .181 else 10 ** ((v - .598206) / .241514) - .00873
        ratios.append(dx / exposure)
    scale = statistics.median(ratios)
    for dx, code in samples[1::2]:
        e = dx / scale
        v = 5.6 * e + .125 if e < .01 else .241514 * math.log10(e + .00873) + .598206
        _require(abs(4096 * v - code) < 4, "held-out V-Log sample mismatch")
    return scale


def _target(x, scale):
    e = (x - BLACK) / scale
    v = C * math.log10(A * e + B) + D if e > CUT else E * e + F
    return min(4092, max(0, 4092 * v))


def _rounded(y, q):
    return ((y + q // 2) // q) * q


def _edges(lo, hi, left, right, scale):
    """Score every feasible adjacent pair under all three knot roundings."""
    width = hi - lo
    knee = BLACK + scale * CUT
    anchors = [BLACK + r * scale for r in (.01, .18, .90)]
    probes = [(j / 16, _target(lo + width * j / 16, scale), 1 / 17) for j in range(17)]
    probes += [((z - lo) / width, _target(z, scale), 64) for z in anchors if lo < z <= hi]
    fixed = [(z - lo, _target(z, scale)) for z in (lo, hi, knee) if lo <= z <= hi]
    for i, a in enumerate(left):
        for j, b in enumerate(right):
            # Fit constraints of this candidate, not limits inferred for every ISP.
            if not (0 < b - a <= 323 and b <= 3625):
                continue
            peak = cost = 0.0
            for q in QUANTA:
                low, high = _rounded(a, q), _rounded(b, q)
                slope = (high - low) / width
                for dz, y in fixed:
                    peak = max(peak, abs(y - low - dz * slope))
                # The log-branch residual can also turn where the slopes agree.
                if slope > 0:
                    z = BLACK - scale * B / A + 4092 * C / (math.log(10) * slope)
                    if max(knee, lo) < z < hi:
                        peak = max(peak, abs(_target(z, scale) - low - (z - lo) * slope))
                for t, y, weight in probes:
                    cost += weight * ((1 - t) * low + t * high - y) ** 2
            yield i, j, peak, cost


def _fit(x, scale):
    # Dynamic programming over nearby integer ordinates. First minimize the
    # worst segment error. Then minimize weighted SSE under that bound + 0.02
    # quarter-codes. Order candidates low to high for reproducible ties.
    black = x.index(BLACK)
    nearest = [math.floor(_target(z, scale) + .5) for z in x]
    choices = [[nearest[black]]] + [range(v - 18, v + 19) for v in nearest[black+1:]]
    worst = [0.0]
    layers = []
    for k, (left, right) in enumerate(zip(choices, choices[1:]), black):
        edges = list(_edges(x[k], x[k+1], left, right, scale))
        bound = [math.inf] * len(right)
        for i, j, peak, _ in edges:
            bound[j] = min(bound[j], max(worst[i], peak))
        _require(math.isfinite(min(bound)), "no feasible G28 path")
        layers.append(edges)
        worst = bound
    budget = min(worst) + .02
    best, back = [0.0], []
    for layer, right in zip(layers, choices[1:]):
        score, prev = [math.inf] * len(right), [None] * len(right)
        for i, j, peak, cost in layer:
            if peak <= budget and best[i] + cost < score[j]:
                score[j], prev[j] = best[i] + cost, i
        back.append(prev)
        best = score
    _require(math.isfinite(min(best)), "no path within G28 error budget")
    index = best.index(min(best))
    for k in range(len(back), 0, -1):
        nearest[black+k] = choices[k][index]
        index = back[k-1][index]
    return nearest


def _metrics(x, y, scale):
    # Interpolate after rounding cumulative levels. Use each integer input
    # exactly once over [4096, 131072), reporting errors in 10-bit codes.
    result = {}
    goals = [_target(z, scale) for z in range(BLACK, STOP)]
    for q in QUANTA:
        levels = [_rounded(v, q) for v in y]
        squared = peak = 0.0
        for lo, hi, a, b in zip(x, x[1:], levels, levels[1:]):
            slope = (b - a) / (hi - lo)
            for z in range(max(lo, BLACK), min(hi, STOP)):
                error = (a + (z - lo) * slope - goals[z - BLACK]) / 4
                squared += error * error
                peak = max(peak, abs(error))
        result[str(q)] = dict(RMS=round(math.sqrt(squared / len(goals)), 6), peak=round(peak, 6))
    return result


def regenerate(stock: bytes, originals28: bytes) -> dict:
    """Use a local G48 V-Log record and all four consecutive G28 records."""
    xx, yy = _grid(stock, 48)
    _require(len(originals28) == 4 * RECORD, "four G28 records required")
    first = originals28[:RECORD]
    x, y = _grid(first, 28)
    for i in range(RECORD, 4 * RECORD, RECORD):
        record = originals28[i:i+RECORD]
        _require(record[:3] == first[:3] and record[12:] == first[12:], "G28 level mismatch")
    lookup = dict(zip(xx, yy))
    _require(all(lookup.get(i) == j for i, j in zip(x, y)), "G28 grid not nested in G48")
    scale = _scale(xx, yy)
    levels = _fit(x, scale)
    dy = [b - a for a, b in zip(levels, levels[1:])]
    _require(levels[0] == 0 and levels[x.index(BLACK)] == 380 and all(0 <= v <= 323 for v in dy),
             "invalid G28 levels")
    candidate = first[:60] + struct.pack("<28H", *dy) + first[116:]
    return dict(delta=dy, nodes=len(levels), scale=round(scale, 6), domain_count=STOP - BLACK,
                candidate_sha256=hashlib.sha256(candidate).hexdigest(),
                error_10bit_by_rounding_quantum=_metrics(x, levels, scale))


def reference_g28(stock: bytes, originals28: bytes) -> bytes:
    """Independent 56-byte little-endian expectation for both still lanes."""
    result = regenerate(stock, originals28)
    errors = result["error_10bit_by_rounding_quantum"]
    _require(all(errors[q]["RMS"] < limit and errors[q]["peak"] < 2.77
                 for q, limit in (("1", .493), ("2", .482), ("8", .731))), "G28 model regression")
    print("[PASS] G28 model, %d nonnegative inputs, RMS/peak by quantum:" % result["domain_count"], errors)
    return struct.pack("<28H", *result["delta"])


def _synthetic():
    """Synthetic nested power-of-two grids, with a deliberately different scale."""
    def make(widths):
        r = bytearray(RECORD)
        r[:3] = bytes((len(widths), 17, 12))
        r[12:12+len(widths)] = bytes(widths)
        values = [0]
        for x in accumulate(1 << w for w in widths):
            e = (x - BLACK) / 10000
            v = 5.6 * e + .125 if e < .01 else .241514 * math.log10(e + .00873) + .598206
            values.append(max(0, math.floor(4096 * v + .5)))
        struct.pack_into("<%dH" % len(widths), r, 60, *(b - a for a, b in zip(values, values[1:])))
        return bytes(r)

    pre = [11, 10, 9, 8, 7, 7]
    post = sorted(list(range(6, 16)) * 2 + [7, 8])
    fine = post[:2] + [w - 1 for w in post[2:] for _ in range(2)]
    return make(pre + fine), make(pre + post) * 4


def self_test():
    """Check the full fit and all quantizations against a separate vectorized run."""
    long, short = _synthetic()
    report = regenerate(long, short)
    digest = hashlib.sha256(struct.pack("<28H", *report["delta"])).hexdigest()
    _require(digest == "eb6e1b97129b5a759e3120a7a0519ba67da84a46b861ae5bdd2f8ffeadf60f37",
             "synthetic G28 path changed")
    _require(report["error_10bit_by_rounding_quantum"] == {
        "1": dict(RMS=.640390, peak=1.720048),
        "2": dict(RMS=.614884, peak=1.720048),
        "8": dict(RMS=.771473, peak=1.864706),
    }, "synthetic rounding mismatch")
    bad = bytearray(short)
    bad[60] ^= 1
    for a, b in ((long[:-1], short), (long, short[:-1]), (long, bad),
                 (long, bad[:RECORD] * 4)):
        try:
            regenerate(a, b)
        except ValueError:
            continue
        raise ValueError("invalid record accepted")
    print("[PASS] Synthetic G28 fit, 28 increments, 3 quantizations, 4 malformed inputs")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--self-test", action="store_true", help="run without any firmware")
    parser.add_argument("image", type=Path, nargs="?", help="local DC-S5 V2.90 03_program.bin")
    args = parser.parse_args()
    if args.self_test == bool(args.image):
        parser.error("choose --self-test or a local image")
    if args.self_test:
        self_test()
        return
    fw = args.image.read_bytes()
    _require(hashlib.sha256(fw).hexdigest() == "fc496d62a91f6e9b1b84807183bb805bc546c9105d2938546b58a66ad9d132fe",
             "expected DC-S5 V2.90 03_program.bin")
    video, still = 0x06ECC01C - 0x06280000, 0x06EC6DD8 - 0x06280000
    result = regenerate(fw[video:video+RECORD], fw[still:still+4*RECORD])
    result["scope"] = "Relative scene exposure model only, not measured JPEG accuracy"
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
