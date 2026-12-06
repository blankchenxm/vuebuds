"""hub #134 C3: analyse an exposure_test.py run (fw-mac, 12-05). Reads the run folder only; writes next to it.

  .venv/bin/python exposure_c3_analyze.py captures/exposure_c3/<run>          # -> captures/exposure_c3/<run>_analysis/

The test card (hub, exposure_test_card_A4.pdf, A4 landscape, mm from the bottom-left corner): three groups of
black bars 45 mm tall (y 33-78): 5 x 10 mm (x = 20 + 20 i), 8 x 5 mm (x = 132 + 10 i), 14 x 2 mm (x = 224 + 4 i).

Per picture (JPEG as the board sent it; the still segment also has 2 raw pictures per board):
  * the bar group is found by template matching (scale, angle; for the card segment also a horizontal box blur);
  * the bars are resampled along the card's x axis, median over the middle of the bar height -> profile;
  * smear: the profile fitted with (ideal bars * still-picture blur * horizontal box of length L); L in px is the
    horizontal motion smear;
  * edge 10-90 %: the two bar edges with a wide white gap next to them (x = 20 and x = 110), in px;
  * contrast: Michelson (p95 - p5) / (p95 + p5) of the profile over each bar group;
  * noise (still pictures): std of the white gap between the 10 mm and 5 mm groups and of the middle of the
    10 mm bars (plane removed); for the 2 raw pictures also std((A - B) / sqrt 2) when the card did not move.
Board JPEGs damaged by the JPEGENC 32-bit output bug (libjpeg: "extraneous bytes before marker") are marked
`damaged` (one 8-row band garbled); the profile is a median over ~30 rows, so one band does not move it much.
Writes metrics.csv, summary.json, crops/ and index.html (a local comparison page; pictures stay on this computer).
"""
import argparse
import csv
import html
import json
import math
import os
import pathlib
import subprocess
import sys
from collections import defaultdict
from multiprocessing import Pool

import cv2
import numpy as np

cv2.setNumThreads(1)

BARS = {10: [20 + 20 * i for i in range(5)], 5: [132 + 10 * i for i in range(8)], 2: [224 + 4 * i for i in range(14)]}
BAR_Y = (33.0, 78.0)
GROUP_X = {10: (20, 110), 5: (132, 207), 2: (224, 279)}
ROI = (12.0, 30.0, 287.0, 82.0)  # template area, mm
PROFILE_X = (6.0, 291.0)
PROFILE_Y = (40.0, 71.0)
STEP = 0.25  # mm per profile sample
CROP_MM = (-4.0, 22.0, 301.0, 196.0)  # text + bars, mm (x0 y0 x1 y1)
LINE_MS = 396.0 / 516  # VGA: frame 516 lines = 396 ms
CACHE_VERSION = 5
LEVEL_ORDER = ["default", "43", "22", "11"]
SEGMENTS = ["still", "card", "hand"]


def gains(ag, dg):
    a = 2 ** (int(ag) >> 4)
    d = int(dg) / 256.0
    return a, d


# ---------------------------------------------------------------- card location
def render_template(s, ang, blur_px=0.0, shear=0.0, ss=4):
    """Bars on white at s px/mm rotated by ang (deg), then sheared x += shear * y (rolling shutter: a card moving
    sideways is read row by row, 0.77 ms per row); optional horizontal box blur (px). Returns the template and
    the 3x3 affine card mm -> template px."""
    x0, y0, x1, y1 = ROI
    k = s * ss
    img = np.ones((int(math.ceil((y1 - y0) * k)), int(math.ceil((x1 - x0) * k))), np.float32)
    for w, xs in BARS.items():
        for x in xs:
            img[int(round((y1 - BAR_Y[1]) * k)):int(round((y1 - BAR_Y[0]) * k)),
                int(round((x - x0) * k)):int(round((x + w - x0) * k))] = 0
    c = (img.shape[1] / 2, img.shape[0] / 2)
    R = cv2.getRotationMatrix2D(c, ang, 1.0)
    cs, sn = abs(R[0, 0]), abs(R[0, 1])
    nw = int(img.shape[1] * cs + img.shape[0] * sn) // ss * ss
    nh = int(img.shape[1] * sn + img.shape[0] * cs) // ss * ss
    R[0, 2] += nw / 2 - c[0]
    R[1, 2] += nh / 2 - c[1]
    if shear:
        extra = int(abs(shear) * nh) // ss * ss + ss
        Sh = np.array([[1, shear, -shear * nh / 2 + extra / 2], [0, 1, 0], [0, 0, 1]])
        R = (Sh @ np.vstack([R, [0, 0, 1]]))[:2]
        nw += extra
    big = cv2.warpAffine(img, R, (nw, nh), flags=cv2.INTER_LINEAR, borderValue=0.75)
    small = cv2.resize(big, (nw // ss, nh // ss), interpolation=cv2.INTER_AREA)
    if blur_px >= 1:
        n = int(round(blur_px))
        small = cv2.blur(small, (n, 1), borderType=cv2.BORDER_REPLICATE)
    A = np.vstack([R, [0, 0, 1]]) @ np.array([[k, 0, -x0 * k], [0, -k, y1 * k], [0, 0, 1]])
    A = np.diag([1 / ss, 1 / ss, 1]) @ A
    return small, A


def match(img, scales, angles, blurs, shears=(0.0,)):
    best = (-2, None)
    for s in scales:
        for a in angles:
          for k in shears:
            for b in blurs:
                t, A = render_template(s, a, b, k)
                if t.shape[0] >= img.shape[0] or t.shape[1] >= img.shape[1]:
                    continue
                r = cv2.matchTemplate(img, t, cv2.TM_CCOEFF_NORMED)
                _, mx, _, loc = cv2.minMaxLoc(r)
                if mx > best[0]:
                    T = np.array([[1, 0, loc[0]], [0, 1, loc[1]], [0, 0, 1]], float)
                    best = (mx, dict(s=float(s), ang=float(a), blur=float(b), shear=float(k), A=(T @ A).tolist()))
    return best


def locate(img, s0=None, moving=False):
    img = img.astype(np.float32)
    if s0 is None:
        ncc, p = match(img, np.arange(0.60, 1.20, 0.02), np.arange(-8, 8.1, 2.0), [0])
    elif moving:
        # coarse search at half resolution (the card swings: distance, tilt and rolling-shutter slant all change)
        half = cv2.resize(img, (img.shape[1] // 2, img.shape[0] // 2), interpolation=cv2.INTER_AREA)
        ncc, p = match(half, np.arange(s0 * 0.80, s0 * 1.26, 0.04) / 2, np.arange(-12, 12.1, 6.0), [0, 2, 4, 8],
                       np.arange(-1.375, 1.38, 0.25))
        if p is None:
            return None
        p["s"] *= 2
        p["blur"] *= 2
    else:
        ncc, p = match(img, np.arange(s0 * 0.92, s0 * 1.08, 0.02), np.arange(-10, 10.1, 2.5), [0])
    if p is None:
        return None
    # refine around the best
    if moving:
        ncc, p = match(img, np.arange(p["s"] - 0.04, p["s"] + 0.041, 0.01), np.arange(p["ang"] - 3, p["ang"] + 3.01, 1.0),
                       sorted({0.0, *[max(0, p["blur"] * f) for f in (0.5, 1.0, 1.5)]}),
                       np.arange(p["shear"] - 0.2, p["shear"] + 0.201, 0.05))
    ncc, p = match(img, np.arange(p["s"] - 0.01, p["s"] + 0.011, 0.005), np.arange(p["ang"] - 1, p["ang"] + 1.01, 0.5),
                   [p["blur"]] if p["blur"] == 0 else [max(0, p["blur"] * f) for f in (0.8, 1.0, 1.25)],
                   [p["shear"]] if not moving else np.arange(p["shear"] - 0.04, p["shear"] + 0.041, 0.02))
    p["ncc"] = float(ncc)
    return p


# ---------------------------------------------------------------- profile + fits
def mm_to_px(A, x, y):
    A = np.asarray(A)
    return A[0, 0] * x + A[0, 1] * y + A[0, 2], A[1, 0] * x + A[1, 1] * y + A[1, 2]


def profile(img, A, shift=0.0):
    xs = np.arange(PROFILE_X[0], PROFILE_X[1] + 1e-6, STEP) + shift
    ys = np.arange(PROFILE_Y[0], PROFILE_Y[1] + 1e-6, 0.5)
    X, Y = np.meshgrid(xs, ys)
    px, py = mm_to_px(A, X, Y)
    v = cv2.remap(img.astype(np.float32), px.astype(np.float32), py.astype(np.float32), cv2.INTER_LINEAR,
                  borderMode=cv2.BORDER_CONSTANT, borderValue=float("nan"))
    return xs - shift, np.nanmedian(v, axis=0)


def ideal(xs):
    v = np.ones_like(xs)
    for w, bx in BARS.items():
        for x in bx:
            v[(xs >= x) & (xs < x + w)] = 0
    return v


def blurred_model(xs, sigma_mm, box_mm, shift_mm):
    pad = 80.0
    fine = np.arange(xs[0] - pad, xs[-1] + pad + 1e-6, STEP)
    m = ideal(fine - shift_mm)
    m[(fine - shift_mm) < 0] = np.nan  # off the card: unknown, excluded below
    m[(fine - shift_mm) > 297] = np.nan
    m = np.where(np.isnan(m), 1.0, m)  # card margin is white; outside handled by the fit range
    if sigma_mm > 0.05:
        r = int(4 * sigma_mm / STEP) + 1
        g = np.exp(-0.5 * (np.arange(-r, r + 1) * STEP / sigma_mm) ** 2)
        m = np.convolve(m, g / g.sum(), mode="same")
    if box_mm > STEP:
        n = max(1, int(round(box_mm / STEP)))
        c = np.concatenate([[0.0], np.cumsum(m)])
        lo = np.clip(np.arange(len(m)) - n // 2, 0, len(m))
        hi = np.clip(lo + n, 0, len(m))
        m = (c[hi] - c[lo]) / np.maximum(hi - lo, 1)
    i0 = int(round(pad / STEP))
    return m[i0:i0 + len(xs)]


def fit(xs, prof, sigmas, boxes, shifts):
    ok = ~np.isnan(prof) & (xs >= 10) & (xs <= 287)
    best = (np.inf, None)
    for sg in sigmas:
        for bx in boxes:
            for sh in shifts:
                m = blurred_model(xs, sg, bx, sh)[ok]
                M = np.vstack([m, np.ones_like(m)]).T
                coef, res, *_ = np.linalg.lstsq(M, prof[ok], rcond=None)
                r = float(np.mean((M @ coef - prof[ok]) ** 2))
                if r < best[0] and coef[0] > 0:
                    best = (r, dict(sigma_mm=sg, box_mm=bx, shift_mm=sh, gain=float(coef[0]), off=float(coef[1])))
    if best[1] is None:
        return None
    b = best[1]
    b["rms"] = math.sqrt(best[0])
    b["rel_rms"] = b["rms"] / max(b["gain"], 1e-6)
    return b


def edge_width(xs, prof, edge, falling):
    """10-90 % width (mm) of one isolated edge; white / black levels from the plateaus either side."""
    if falling:  # white left, black right (x = 20)
        w = np.nanmedian(prof[(xs > edge - 9) & (xs < edge - 4)])
        b = np.nanmedian(prof[(xs > edge + 4) & (xs < edge + 7)])
        seg = (xs > edge - 8) & (xs < edge + 8)
    else:  # black left, white right (x = 110)
        b = np.nanmedian(prof[(xs > edge - 7) & (xs < edge - 4)])
        w = np.nanmedian(prof[(xs > edge + 4) & (xs < edge + 12)])
        seg = (xs > edge - 8) & (xs < edge + 10)
    if not (w - b > 15):
        return None
    x, p = xs[seg], (prof[seg] - b) / (w - b)
    if falling:
        x, p = x[::-1], p[::-1]  # make it rising
    def cross(level):
        for i in range(1, len(p)):
            if p[i - 1] < level <= p[i]:
                return x[i - 1] + (level - p[i - 1]) / (p[i] - p[i - 1]) * (x[i] - x[i - 1])
        return None
    a, c = cross(0.1), cross(0.9)
    if a is None or c is None:
        return None
    return abs(c - a)


def contrast(xs, prof, g):
    lo, hi = GROUP_X[g]
    v = prof[(xs >= lo + 1) & (xs <= hi - 1)]
    v = v[~np.isnan(v)]
    if len(v) < 8:
        return None
    a, b = np.percentile(v, 95), np.percentile(v, 5)
    return float((a - b) / (a + b)) if a + b > 0 else None


# ---------------------------------------------------------------- noise
def patch_mask(shape, A, x0, x1, y0, y1):
    pts = np.array([mm_to_px(A, x, y) for x, y in ((x0, y0), (x1, y0), (x1, y1), (x0, y1))], np.float32)
    m = np.zeros(shape, np.uint8)
    cv2.fillConvexPoly(m, np.round(pts).astype(np.int32), 1)
    return m.astype(bool)


def detrended_std(img, mask):
    ys, xs = np.nonzero(mask)
    if len(ys) < 20:
        return None
    v = img[ys, xs].astype(float)
    M = np.vstack([xs, ys, np.ones_like(xs)]).T.astype(float)
    c, *_ = np.linalg.lstsq(M, v, rcond=None)
    return float(np.std(v - M @ c))


def noise(img, A):
    white = patch_mask(img.shape, A, 113, 129, 38, 73)
    black = [patch_mask(img.shape, A, x + 3, x + 7, 40, 71) for x in BARS[10]]
    w = detrended_std(img, white)
    bs = [detrended_std(img, m) for m in black]
    bs = [b for b in bs if b is not None]
    return w, (float(np.sqrt(np.mean(np.square(bs)))) if bs else None), white, black


# ---------------------------------------------------------------- per picture work
def damaged_set(files):
    """Board JPEGs libjpeg complains about (decoded in a child process so the warnings can be read)."""
    code = ("import cv2,sys,os\nfor f in sys.argv[1:]:\n os.write(2,(f+'\\t').encode()); cv2.imread(f,0);"
            " os.write(2,b'\\n')\n")
    out = subprocess.run([sys.executable, "-c", code] + [str(f) for f in files], capture_output=True, text=True).stderr
    bad = set()
    for line in out.splitlines():
        if "Corrupt JPEG" in line or "extraneous" in line:
            bad.add(line.split("\t")[0])
    return bad


def work(job):
    path, s0, moving = job
    img = cv2.imread(path, cv2.IMREAD_GRAYSCALE)
    p = locate(img, s0, moving)
    if p is None:
        return path, None
    xs, prof = profile(img, p["A"])
    out = dict(p)
    out["s_px_per_mm"] = p["s"]
    out["profile"] = prof.tolist()
    return path, out


def main(a):
    run = pathlib.Path(a.run).resolve()
    out = run.parent / (run.name + "_analysis")
    (out / "crops").mkdir(parents=True, exist_ok=True)
    rows = [r for r in csv.DictReader(open(run / "pictures.csv")) if not r.get("missing")]
    for r in rows:
        r["path"] = str(run / r["file"])
    jpgs = [r for r in rows if r["format"].startswith("jpeg")]
    raws = [r for r in rows if r["format"] == "raw"]
    print(f"{len(jpgs)} JPEG, {len(raws)} raw")
    bad = damaged_set([r["path"] for r in jpgs])
    for r in jpgs:
        r["damaged"] = r["path"] in bad
    for r in raws:
        r["damaged"] = False
    print(f"damaged JPEG: {len(bad)}")

    # 1. still pictures (JPEG + raw): free search
    still = [r for r in rows if r["segment"] == "still"]
    cache_file = out / "locate_cache.json"
    cache = json.loads(cache_file.read_text()) if cache_file.exists() and not a.relocate else {}
    def run_jobs(jobs):
        todo = [j for j in jobs if f"{j[0]}|{CACHE_VERSION}" not in cache]
        with Pool(a.jobs) as pool:
            for path, p in pool.imap_unordered(work, todo):
                cache[f"{path}|{CACHE_VERSION}"] = p
        cache_file.write_text(json.dumps(cache))
        return {j[0]: cache[f"{j[0]}|{CACHE_VERSION}"] for j in jobs}
    res = run_jobs([(r["path"], None, False) for r in still])
    s_ref = defaultdict(list)
    for r in still:
        p = res[r["path"]]
        if p and p["ncc"] > 0.5:
            s_ref[(r["light"], r["ceiling"], r["side"])].append(p["s"])
    s_ref = {k: float(np.median(v)) for k, v in s_ref.items()}
    # 2. card pictures: search around the still scale, with a horizontal blur
    card = [r for r in jpgs if r["segment"] == "card"]
    if a.only:
        card = [r for r in card if all(r[k] == v for k, v in zip(("light", "ceiling", "side"), a.only.split("/")))]
    res.update(run_jobs([(r["path"], s_ref.get((r["light"], r["ceiling"], r["side"])), True) for r in card]))
    xs = np.arange(PROFILE_X[0], PROFILE_X[1] + 1e-6, STEP)

    # 3. fits: still -> sigma; card -> box with the still sigma of that board / level
    sig_ref = defaultdict(list)
    for r in still:
        p = res.get(r["path"])
        r["found"] = bool(p and p["ncc"] > 0.5)
        if not r["found"]:
            continue
        prof = np.array(p["profile"])
        f = fit(xs, prof, np.arange(0.2, 3.01, 0.1), [0.0], np.arange(-2, 2.01, 0.25))
        r["fit"] = f
        sig_ref[(r["light"], r["ceiling"], r["side"])].append(f["sigma_mm"])
    sig_ref = {k: float(np.median(v)) for k, v in sig_ref.items()}
    for r in card:
        p = res.get(r["path"])
        s0 = s_ref.get((r["light"], r["ceiling"], r["side"]))
        # a match at the edge of the search (scale / shear) or a weak one: the card is not readable in this picture
        r["found"] = bool(p and p["ncc"] >= 0.55 and s0 and 0.80 * s0 < p["s"] < 1.26 * s0 and abs(p["shear"]) < 1.45)
        if not r["found"]:
            continue
        prof = np.array(p["profile"])
        sg = sig_ref.get((r["light"], r["ceiling"], r["side"]), 0.8)
        guess = p["blur"] / p["s"]
        boxes = np.unique(np.clip(np.concatenate([np.arange(0, 12, 0.5), np.arange(12, 80, 2.0),
                                                  guess + np.arange(-6, 6.1, 0.5)]), 0, None))
        r["fit"] = fit(xs, prof, [sg], boxes, np.arange(-4, 4.01, 0.5))
    # 4. metrics
    for r in still + card:
        r["exposure_ms"] = int(r["integration_lines"]) * LINE_MS
        ga, gd = gains(r["analog_gain_reg"], r["digital_gain_reg"])
        r["gain_a"], r["gain_d"] = ga, gd
        if not r.get("found"):
            continue
        p = res[r["path"]]
        s = p["s"]
        r["s"] = s
        r["ncc"] = p["ncc"]
        prof = np.array(p["profile"])
        f = r.get("fit")
        r["smear_px"] = (f["box_mm"] * s) if f else None
        r["shear"] = p.get("shear", 0.0)
        v = abs(r["shear"]) / LINE_MS  # px per ms, from the rolling-shutter slant
        r["speed_mm_s"] = v / s * 1000
        r["smear_pred_px"] = v * r["exposure_ms"]
        r["fit_rel_rms"] = f["rel_rms"] if f else None
        sh = f["shift_mm"] if f else 0.0
        e = [edge_width(xs - sh, prof, 20, True), edge_width(xs - sh, prof, 110, False)]
        e = [x * s for x in e if x is not None]
        r["edge_px"] = float(np.mean(e)) if e else None
        for g in (10, 5, 2):
            r[f"c{g}"] = contrast(xs - sh, prof, g)
        if r["segment"] == "still":
            img = cv2.imread(r["path"], cv2.IMREAD_GRAYSCALE)
            w, b, *_ = noise(img, p["A"])
            r["noise_white"], r["noise_black"] = w, b
    # raw pairs: (A - B) / sqrt 2 when the card did not move
    pairs = defaultdict(list)
    for r in raws:
        if r.get("found"):
            pairs[(r["light"], r["ceiling"], r["side"])].append(r)
    pair_noise = {}
    for k, v in pairs.items():
        if len(v) < 2:
            continue
        A1, A2 = np.array(res[v[0]["path"]]["A"]), np.array(res[v[1]["path"]]["A"])
        c = np.array(mm_to_px(A1, 150, 55)) - np.array(mm_to_px(A2, 150, 55))
        moved = float(np.hypot(*c))
        i1 = cv2.imread(v[0]["path"], cv2.IMREAD_GRAYSCALE).astype(float)
        i2 = cv2.imread(v[1]["path"], cv2.IMREAD_GRAYSCALE).astype(float)
        d = (i1 - i2) / math.sqrt(2)
        _, _, wm, bm = noise(i1.astype(np.uint8), A1)
        bmask = np.any(bm, axis=0)
        pair_noise[k] = dict(moved_px=moved, white=float(np.std(d[wm])), black=float(np.std(d[bmask])),
                             mean_white=float(i1[wm].mean()), mean_black=float(i1[bmask].mean()),
                             valid=moved < 0.3)
    # 5. hand: sharpness rank by gradient energy (Tenengrad) of the whole picture
    hand = [r for r in jpgs if r["segment"] == "hand"]
    for r in hand:
        img = cv2.imread(r["path"], cv2.IMREAD_GRAYSCALE).astype(np.float32)
        gx, gy = cv2.Sobel(img, cv2.CV_32F, 1, 0), cv2.Sobel(img, cv2.CV_32F, 0, 1)
        r["tenengrad"] = float(np.mean(gx * gx + gy * gy))
        r["exposure_ms"] = int(r["integration_lines"]) * LINE_MS
        r["gain_a"], r["gain_d"] = gains(r["analog_gain_reg"], r["digital_gain_reg"])

    keys = ["light", "ceiling", "segment", "side", "seq", "format", "damaged", "integration_lines", "exposure_ms",
            "gain_a", "gain_d", "mean", "bytes", "found", "ncc", "s", "shear", "speed_mm_s", "smear_pred_px",
            "smear_px", "fit_rel_rms", "edge_px", "c10",
            "c5", "c2", "noise_white", "noise_black", "tenengrad", "file"]
    allrows = still + card + hand
    with open(out / "metrics.csv", "w", newline="") as fh:
        w = csv.DictWriter(fh, keys, extrasaction="ignore")
        w.writeheader()
        for r in allrows:
            w.writerow({k: (round(v, 4) if isinstance(v, float) else v) for k, v in r.items() if k in keys})
    summary = summarize(allrows, pair_noise)
    (out / "summary.json").write_text(json.dumps(summary, indent=1, ensure_ascii=False))
    page(out, run, allrows, res, summary)
    print("wrote", out)


def med(v):
    v = [x for x in v if x is not None]
    return float(np.median(v)) if v else None


def summarize(rows, pair_noise):
    S = {}
    for light in ("normal", "dim"):
        for lev in LEVEL_ORDER:
            for side in ("L", "R"):
                k = f"{light}/{lev}/{side}"
                st = [r for r in rows if (r["light"], r["ceiling"], r["side"], r["segment"]) == (light, lev, side, "still")
                      and r.get("found")]
                stj = [r for r in st if r["format"].startswith("jpeg")]
                cd = [r for r in rows if (r["light"], r["ceiling"], r["side"], r["segment"]) == (light, lev, side, "card")]
                cdf = [r for r in cd if r.get("found")]
                d = dict(exposure_ms=med([r["exposure_ms"] for r in st]),
                         s=med([r["s"] for r in st]),
                         still_edge=med([r["edge_px"] for r in stj]),
                         still_c={g: med([r[f"c{g}"] for r in stj]) for g in (10, 5, 2)},
                         noise_white=med([r["noise_white"] for r in st if r["format"] == "raw"]),
                         noise_black=med([r["noise_black"] for r in st if r["format"] == "raw"]),
                         noise_white_jpeg=med([r["noise_white"] for r in stj]),
                         noise_black_jpeg=med([r["noise_black"] for r in stj]),
                         card_n=len(cd), card_found=len(cdf), card_damaged=sum(1 for r in cd if r["damaged"]))
                if st:
                    d["gain"] = f"{st[0]['gain_a']}× · {st[0]['gain_d']:.2f}×"
                # smear, speed and the edge only mean something while the 10 mm bars still separate (contrast >= half
                # the still contrast); beyond that the fit and the slant are not reliable
                for r in cd:
                    c0 = d["still_c"][10]
                    r["resolved"] = bool(r.get("found") and r.get("c10") is not None and c0 and r["c10"] / c0 >= 0.5)
                cdf_all, cdf = cdf, [r for r in cd if r["resolved"]]
                d["card_resolved"] = len(cdf)
                sm = sorted([r["smear_px"] for r in cdf if r.get("smear_px") is not None])
                if sm:
                    d["smear_med"] = float(np.median(sm))
                    d["smear_max"] = float(sm[-1])
                    d["smear_min"] = float(sm[0])
                sp = [r["speed_mm_s"] for r in cdf if r.get("speed_mm_s") is not None]
                d["speed_med"], d["speed_max"] = med(sp), (max(sp) if sp else None)
                # smear vs. the smear the rolling-shutter speed predicts (speed x exposure), pictures moving >= 2 px
                ratio = [r["smear_px"] / r["smear_pred_px"] for r in cdf
                         if r.get("smear_px") is not None and (r.get("smear_pred_px") or 0) >= 2]
                d["smear_ratio_n"], d["smear_ratio_med"] = len(ratio), med(ratio)
                d["smear_ratio_p25"] = float(np.percentile(ratio, 25)) if ratio else None
                d["smear_ratio_p75"] = float(np.percentile(ratio, 75)) if ratio else None
                ed = [r["edge_px"] for r in cdf if r.get("edge_px") is not None]
                d["card_edge_n"] = len(ed)
                d["card_edge_med"] = med(ed)
                d["card_edge_max"] = max(ed) if ed else None
                for g in (10, 5, 2):
                    rel = [r[f"c{g}"] / d["still_c"][g] for r in cdf_all if r.get(f"c{g}") is not None and d["still_c"][g]]
                    d[f"card_c{g}_rel_med"] = med(rel)
                    d[f"card_c{g}_rel_min"] = min(rel) if rel else None
                    # pictures where this group still separates: contrast >= half the still contrast (a picture
                    # whose card could not be found counts as not separated)
                    d[f"card_c{g}_ok"] = sum(1 for x in rel if x >= 0.5)
                d["pair"] = pair_noise.get((light, lev, side))
                S[k] = d
    return S


# ---------------------------------------------------------------- page
def crop_card(img, A, s):
    """Axis-aligned 100 % crop around the text + bars, from the picture itself (no resampling)."""
    corners = [mm_to_px(A, x, y) for x in (CROP_MM[0], CROP_MM[2]) for y in (CROP_MM[1], CROP_MM[3])]
    xs, ys = [c[0] for c in corners], [c[1] for c in corners]
    x0, x1 = int(max(0, min(xs))), int(min(img.shape[1], max(xs)))
    y0, y1 = int(max(0, min(ys))), int(min(img.shape[0], max(ys)))
    return img[y0:y1, x0:x1]


def crop_hand(img, ref):
    """100 % crop (240 x 160) centred on the largest difference to the segment's median picture (the hand)."""
    d = cv2.GaussianBlur(np.abs(img.astype(np.float32) - ref), (0, 0), 15)
    y, x = np.unravel_index(np.argmax(d), d.shape)
    x0 = int(np.clip(x - 120, 0, img.shape[1] - 240))
    y0 = int(np.clip(y - 80, 0, img.shape[0] - 160))
    return img[y0:y0 + 160, x0:x0 + 240]


def pick3(rs, key, reverse):
    """Clearest / middle / most blurred, preferring undamaged pictures."""
    rs = [r for r in rs if r.get(key) is not None]
    if not rs:
        return []
    good = [r for r in rs if not r["damaged"]] or rs
    good.sort(key=lambda r: r[key], reverse=reverse)
    if len(good) < 3:
        return good
    return [good[0], good[len(good) // 2], good[-1]]


def fmt(v, n=1, unit=""):
    return "—" if v is None else f"{v:.{n}f}{unit}"


def page(out, run, rows, res, S):
    def save(img, name):
        cv2.imwrite(str(out / "crops" / name), img)
        return "crops/" + name

    def cell_pic(r, kind, ref=None):
        img = cv2.imread(r["path"], cv2.IMREAD_GRAYSCALE)
        base = f"{r['light']}_{r['ceiling']}_{r['segment']}_{r['side']}_{r['seq']}_{'raw' if r['format'] == 'raw' else 'j'}"
        thumb = save(cv2.resize(img, (320, 240), interpolation=cv2.INTER_AREA), base + "_t.png")
        if kind == "hand":
            crop = crop_hand(img, ref)
        elif r.get("found"):
            crop = crop_card(img, res[r["path"]]["A"], r["s"])
        else:
            crop = img[120:360, 160:480]
        c = save(crop, base + "_c.png")
        orig = os.path.relpath(r["path"], out)
        tags = []
        if r["damaged"]:
            tags.append('<span class="bad">有乱块（编码器 bug）</span>')
        if kind != "hand" and not r.get("found"):
            tags.append('<span class="warn">认不出卡片（太糊、太斜或出画）</span>')
        info = [f"#{r['seq']}", f"积分 {r['integration_lines']} 行 = {r['exposure_ms']:.1f} ms",
                f"增益 模拟 {r['gain_a']}× · 数字 {r['gain_d']:.2f}×"]
        if kind == "hand":
            info.append(f"梯度能量 {r['tenengrad']:.0f}")
        else:
            info.append(f"边缘 10–90 % {fmt(r.get('edge_px'))} px · 拖影 {fmt(r.get('smear_px'))} px")
            if r["segment"] == "card" and r.get("found") and not r.get("resolved"):
                info[-1] = "10 mm 竖条已分不开：拖影 > 约 9 px（拟合量不准）"
            if r["segment"] == "card" and r.get("resolved"):
                info.append(f"卡片速度 {fmt(r.get('speed_mm_s'), 0)} mm/s（卷帘斜度）→ 预计拖影 {fmt(r.get('smear_pred_px'))} px")
            info.append(f"对比度 10/5/2 mm {fmt(r.get('c10'), 2)} / {fmt(r.get('c5'), 2)} / {fmt(r.get('c2'), 2)}")
        return (f'<figure><a href="{html.escape(orig)}"><img class="th" src="{thumb}" loading="lazy"></a>'
                f'<img class="cr" src="{c}" style="width:{crop.shape[1] * 2}px" loading="lazy">'
                f'<figcaption>{" ".join(tags)}<br>' + "<br>".join(info) + "</figcaption></figure>")

    parts = []
    for light, lname in (("normal", "正常室内光"), ("dim", "偏暗")):
        parts.append(f'<section><h2>{lname}</h2>')
        # summary table
        parts.append('<table class="sum"><tr><th>最长曝光</th><th>板</th><th>积分</th><th>增益（静止）</th>'
                     '<th>静止边缘<br>10–90 %</th><th>摆卡 认出 / 10 mm 分得开</th><th>卡片速度<br>中位 / 最大（分得开的帧）</th>'
                     '<th>拖影 中位 / 最大<br>（分得开的帧）</th><th>拖影 ÷ (速度×曝光)<br>中位 [四分位]</th>'
                     '<th>竖条还分得开的张数<br>10 mm / 5 mm / 2 mm</th><th>噪点 σ 白 / 黑<br>（原图，静止）</th>'
                     '<th>坏 JPEG<br>摆卡</th></tr>')
        for lev in LEVEL_ORDER:
            for side in ("L", "R"):
                d = S[f"{light}/{lev}/{side}"]
                g = d.get("gain")
                parts.append(
                    f"<tr><td>{'默认' if lev == 'default' else lev + ' 行'}</td><td>{'左' if side == 'L' else '右'}</td>"
                    f"<td>{fmt(d['exposure_ms'])} ms</td><td>{g or '—'}</td><td>{fmt(d['still_edge'])} px</td>"
                    f"<td>{d['card_found']} / {d['card_resolved']}（共 {d['card_n']}）</td>"
                    f"<td>{fmt(d.get('speed_med'), 0)} / {fmt(d.get('speed_max'), 0)} mm/s</td>"
                    f"<td>{fmt(d.get('smear_med'))} / {fmt(d.get('smear_max'))} px</td>"
                    f"<td>{fmt(d.get('smear_ratio_med'), 2)} [{fmt(d.get('smear_ratio_p25'), 2)}–{fmt(d.get('smear_ratio_p75'), 2)}]"
                    f" <small>n={d.get('smear_ratio_n')}</small></td>"
                    f"<td>{d['card_c10_ok']} / {d['card_c5_ok']} / {d['card_c2_ok']} <small>（共 {d['card_n']}）</small></td>"
                    f"<td>{fmt(d['noise_white'])} / {fmt(d['noise_black'])}</td>"
                    f"<td>{d['card_damaged']} / {d['card_n']}</td></tr>")
        parts.append("</table>")
        for side in ("L", "R"):
            parts.append(f'<h3>{"左板" if side == "L" else "右板"}</h3><table class="grid"><tr><th></th>'
                         '<th>静止</th><th>摆卡（最清楚 · 中间 · 最糊）</th><th>晃手（最清楚 · 中间 · 最糊）</th></tr>')
            for lev in LEVEL_ORDER:
                sel = lambda seg: [r for r in rows if (r["light"], r["ceiling"], r["side"], r["segment"]) ==
                                   (light, lev, side, seg)]
                st = [r for r in sel("still") if r["format"].startswith("jpeg")]
                st = [r for r in st if not r["damaged"]] or st
                for r in sel("card"):
                    r["blur_rank"] = (r["smear_px"] if r.get("found") and r.get("smear_px") is not None else 1e3)
                cd = pick3(sel("card"), "blur_rank", False)
                hd_all = sel("hand")
                ref = np.median(np.stack([cv2.imread(r["path"], 0).astype(np.float32) for r in hd_all]), axis=0)
                hd = pick3(hd_all, "tenengrad", True)
                d = S[f"{light}/{lev}/{side}"]
                head = (f"<th>{'默认' if lev == 'default' else '最长 ' + lev + ' 行'}<br>"
                        f"<small>{fmt(d['exposure_ms'])} ms</small></th>")
                parts.append("<tr>" + head + "<td>" + (cell_pic(st[-1], "still") if st else "") + "</td>"
                             + '<td><div class="row">' + "".join(cell_pic(r, "card") for r in cd) + "</div></td>"
                             + '<td><div class="row">' + "".join(cell_pic(r, "hand", ref) for r in hd) + "</div></td></tr>")
            parts.append("</table>")
        parts.append("</section>")
    doc = f"""<!doctype html><html lang="zh"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1"><title>曝光档位对比</title>
<style>
:root {{ --bg:#fafaf7; --fg:#1d1d1b; --mut:#6b6b66; --line:#d9d8d2; --bad:#b3261e; --warn:#8a5a00; --card:#fff; }}
@media (prefers-color-scheme: dark) {{ :root:not([data-theme="light"]) {{ --bg:#191917; --fg:#ecebe6; --mut:#a3a29c;
  --line:#3a3936; --bad:#ff8a80; --warn:#e0b050; --card:#22221f; }} }}
body {{ background:var(--bg); color:var(--fg); font:14px/1.45 -apple-system, "PingFang SC", sans-serif; margin:0 16px 40px; }}
h1 {{ font-size:22px; margin:20px 0 4px; }} h2 {{ font-size:19px; margin:28px 0 8px; border-top:2px solid var(--line); padding-top:14px; }}
h3 {{ font-size:16px; margin:18px 0 6px; }} p.note {{ color:var(--mut); max-width:70em; }}
table {{ border-collapse:collapse; }} th, td {{ border:1px solid var(--line); padding:4px 6px; vertical-align:top; text-align:left; }}
table.sum td, table.sum th {{ font-variant-numeric:tabular-nums; white-space:nowrap; }}
table.grid > tbody > tr > th {{ white-space:nowrap; }}
.row {{ display:flex; gap:10px; }}
figure {{ margin:0; background:var(--card); padding:4px; }} figcaption {{ font-size:12px; color:var(--mut); max-width:330px; }}
img.th {{ width:200px; display:block; }} img.cr {{ display:block; image-rendering:pixelated; margin-top:4px; max-width:none; }}
.bad {{ color:var(--bad); font-weight:600; }} .warn {{ color:var(--warn); font-weight:600; }}
.wrap {{ overflow-x:auto; }}
</style></head><body>
<h1>曝光档位对比（hub #134 C3）</h1>
<p class="note">数据：{html.escape(run.name)}。每格上面是整幅小图（点开看原图），下面是字和竖条那一块的裁图：<b>按 2 倍、像素不插值显示</b>（一个传感器像素 = 2×2 屏幕像素）。
JPEG 都是板子取图时压的 q95。<br>
<b>摆卡</b>：按"拖影"（竖条被横向抹开的宽度，拟合得到）挑最清楚 / 中间 / 最糊；认不出卡片的算最糊。
传感器一行一行地读（一行 0.77 ms，竖条那 40 行要读 30 ms），卡片横着动时竖条会被读成<b>斜的</b>——斜不是糊，脚本把它当成卡片的速度：速度 × 曝光时间 = 应有的拖影，表里"拖影 ÷ (速度×曝光)"接近 1 就说明糊完全是曝光时间造成的。<br>
<b>晃手</b>：没有固定图案，按整幅的梯度能量（越大越清楚）挑，裁图以手为中心（和这一段的中位图差别最大的地方）。<br>
挑图时尽量避开有乱块的 JPEG（板上编码器 bug：一条 8 行高的乱块，不是曝光造成的，已在修）；避不开的标了红字。<br>
"边缘 10–90 %"取两条旁边留白宽的竖条边（卡片上 x = 20、110 mm）；两边糊到一起时量不出，显示 —。
"分得开"= 这组竖条的对比度还有静止时的一半以上。2 mm 竖条在图上只有约 1.7 px 宽，静止时对比度也只有约 0.2，只作参考。</p>
<div class="wrap">{''.join(parts)}</div></body></html>"""
    (out / "index.html").write_text(doc, encoding="utf-8")


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("run")
    ap.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 2) - 2))
    ap.add_argument("--relocate", action="store_true", help="ignore the cached card positions")
    ap.add_argument("--only", help="card segment of one light/level/side only, e.g. normal/11/L (testing)")
    main(ap.parse_args())
