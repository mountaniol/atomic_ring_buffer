#!/usr/bin/env python3
"""Topology x batch matrix for the N:M router benchmark.

Runs ring_router_test over (library variant, placement, topology, mode),
interleaving configurations round-robin so thermal drift spreads evenly.
Repetitions are adaptive, exactly like bench_matrix.py: bootstrap 95% CI
of the median AGGREGATE throughput must be within CI_TARGET, or the config
is flagged with an estimate / unstable verdict.

What is new versus bench_matrix.py:

  * The topology dimension.  FULL topologies get the whole batch sweep
    (single, b1..b256, auto); the rest get a 4-mode reduced set that still
    feeds the global regression (three well-spread points on the 1/B axis).
    --same-core runs only a 5-topology reduced block: its throughput is
    topology-insensitive (context-switch regime) and it is excluded from
    the fits, so its job is correctness under preemption plus one table.
  * Three throughput metrics per run, all reported: aggregate = total
    messages / slowest consumer's elapsed (work over makespan - what a user
    observes), bottleneck = min consumer rate, and the per-consumer median.
    Aggregate drives convergence and champions: the bottleneck is a
    min-statistic (highest variance, would waste reps) and the median hides
    imbalance.  Fairness = min/max consumer rate is a separate column.
  * A per-topology cost fit ns/msg = a + T/B over the fixed-B rows (single
    is EXCLUDED: it is a different code path, it would bias T), plus one
    GLOBAL regression over all cores/siblings runs that separates the scan
    cost per extra producer lane, the fan-out footprint per consumer, the
    per-batch overhead, the HT-sharing penalty and the oversubscription
    penalty.  Runs are assigned to the consumer- or producer-side fit by
    which side waited more (miss counters); a starved side measures waiting,
    not service cost.

All metrics come from the benchmark's own thread-local timers.  Latency
arrives as the same "LatHist v1" line the ring test prints (pooled over
consumers by the C code), so the histogram machinery carries over intact.

Outputs: bench_router_results.csv (one row per run),
bench_router_threads.csv (one row per thread per run - the fits read the
run-level file, this one is for archaeology), bench_router_hist.csv (raw
distributions, long format), bench_router_report.md, and the visual
latency summary on the screen only.

No command-line arguments by design (tune the constants below), with one
exception: `--report-only` rebuilds bench_router_report.md from the three
CSVs of the previous run - no benchmarks are executed.
"""

import csv
import math
import os
import random
import re
import shutil
import statistics
import subprocess
import sys
from datetime import datetime
from pathlib import Path

# ----------------------------------------------------------------- tuning
TOTAL_M     = 200                 # target TOTAL messages per run, millions
R_MIN       = 5                   # minimum repetitions per config
R_MAX       = 12                  # ceiling; flagged beyond this
R_MAX_SC    = 6                   # same-core ceiling (slow, excluded from fits)
CI_TARGET   = 0.01                # stop when CI halfwidth <= 1% of median
BOOT_N      = 2000                # bootstrap resamples
RUN_TIMEOUT = 60                  # seconds per run, cores/siblings
RUN_TIMEOUT_SC = 240              # seconds per run, same-core (yield storms)
MAX_RETRY   = 2                   # timeouts/parse failures before giving up
UNSTABLE_IQR = 0.03               # spread above any converged config's

VARIANTS    = ["line", "idx"]
PLACEMENTS  = ["--cores", "--siblings", "--same-core"]
BATCHES     = [1, 2, 4, 7, 8, 14, 16, 28, 32, 64, 128, 256]
FULL_MODES  = ["single"] + [f"b{n}" for n in BATCHES] + ["auto"]
RED_MODES   = ["single", "b7", "b64", "auto"]   # 1/B = 1, .143, .016 + auto

# FULL sweep: the owner's seven + 1x1 (anchors the regression at N-1 = 0,
# M = 1 against the known SPSC baseline; without it the intercept is
# extrapolated).  8x8 is oversubscribed EVERYWHERE on a 6C/12T machine and
# is kept as the only support for the oversubscription term.
TOPO_FULL   = ["1x1", "2x2", "4x4", "8x8", "1x4", "4x1", "3x7", "7x3"]
# REDUCED: minimal fan steps (2x1/1x2), max fan on distinct cores (5x1/1x5),
# all-6-cores square (3x3), full HT fill with no wrap (6x6 - separates the
# HT penalty from oversubscription), and the only N!=M cells at 6 threads
# (4x2/2x4 - they break the (N-1)-vs-M collinearity in the HT=0 stratum).
TOPO_RED    = ["2x1", "1x2", "3x3", "5x1", "1x5", "4x2", "2x4", "6x6"]
# same-core: square small/large, fan-in, fan-out, SPSC anchor
TOPO_SC     = ["1x1", "2x2", "4x4", "1x4", "4x1"]

# Latency histogram: mirrors the C contract in ring_router_test.c (identical
# to ring_buf_test_int.c, verified: emin=4 sub=8 nb=160, stride 1021).
LAT_EMIN, LAT_SUB, LAT_NB = 4, 8, 160
LAT_STRIDE_DOC = 1021
DISP_CUT   = [16, 24, 32, 40, 48, 64, 80, 96, 112]   # fine-bucket cuts
DISP_LABEL = ["<64ns", "64-128ns", "128-256ns", "256-512ns", "0.5-1us",
              "1-4us", "4-16us", "16-64us", "64-256us", ">=256us"]
GOALS = [("fast", "FASTEST", "most messages per second"),
         ("calm", "LOWEST p99", "smallest 1-in-100 worst case"),
         ("quick", "LOWEST mean", "smallest average delay")]

ROOT  = Path(__file__).resolve().parent
BUILD = ROOT / "bench_build"
CFLAGS = ("-Wall -Wextra -std=c11 -O3 -march=native -flto "
          "-funroll-loops -fomit-frame-pointer").split()

random.seed(42)                   # reproducible bootstrap


# --------------------------------------------------------- machine topology
def cpu_counts():
    """(physical cores, logical CPUs) from sysfs sibling lists."""
    logical = os.cpu_count() or 1
    groups = set()
    for c in range(logical):
        p = Path(f"/sys/devices/system/cpu/cpu{c}/topology"
                 "/thread_siblings_list")
        try:
            groups.add(p.read_text().strip())
        except OSError:
            groups.add(str(c))
    return len(groups), logical


PHYS, LOGICAL = cpu_counts()


def NM(topo):
    n, m = topo.split("x")
    return int(n), int(m)


def lab(c):
    """Human label of a config tuple (variant, placement, topo, mode)."""
    return f"{c[0]} {c[2]} {c[3]}"


def samples_m(n):
    """--samples value (millions per producer) for constant ~TOTAL_M total."""
    return max(1, round(TOTAL_M / n))


def mode_args(mode):
    if mode == "single":
        return []
    if mode == "auto":
        return ["--auto-batch"]
    return ["--batch", mode[1:]]


def fixed_B(mode):
    """(B, single-path indicator) for fit rows; None = auto, excluded."""
    if mode == "single":
        return 1.0, 1.0
    if mode.startswith("b"):
        return float(mode[1:]), 0.0
    return None


def f_ht(pl, threads):
    """Fraction of threads that share a physical core with another thread."""
    if pl == "--siblings":
        return 1.0
    if pl == "--cores":
        return min(1.0, max(0.0, 2.0 * (threads - PHYS) / threads))
    return 1.0                    # same-core; excluded from fits anyway


def r_max(c):
    return R_MAX_SC if c[1] == "--same-core" else R_MAX


def all_configs():
    cfgs = []
    for var in VARIANTS:
        for pl in ("--cores", "--siblings"):
            for t in TOPO_FULL:
                cfgs += [(var, pl, t, m) for m in FULL_MODES]
            for t in TOPO_RED:
                cfgs += [(var, pl, t, m) for m in RED_MODES]
        for t in TOPO_SC:
            cfgs += [(var, "--same-core", t, m) for m in RED_MODES]
    return cfgs


# ----------------------------------------------------------------- helpers
def build_binaries():
    BUILD.mkdir(exist_ok=True)
    for var in VARIANTS:
        out = BUILD / f"bench-router-{var}.out"
        cmd = (["gcc"] + CFLAGS
               + (["-DRB_INT_INDEXED"] if var == "idx" else [])
               + ["-I", str(ROOT), "-o", str(out),
                  str(ROOT / "ring_router_test.c"),
                  str(ROOT / "ring_router.c"), str(ROOT / "ring_buf.c"),
                  "-pthread", "-lm"])
        print(f"building {out.name} ...")
        subprocess.run(cmd, check=True)


# Per-thread, INDEXED lines (unlike the 2-thread ring test).  The binary is
# run with LC_ALL=C, so %'f prints no grouping; separators are stripped
# defensively anyway.
RE_PFIN = re.compile(r"Producer (\d+) finished in ([0-9.]+) seconds, "
                     r"misses: (\d+)")
RE_CFIN = re.compile(r"Consumer (\d+) finished in ([0-9.]+) seconds, "
                     r"misses: (\d+)")
RE_PTP  = re.compile(r"Producer (\d+) throughput: ([0-9.,' ]+) messages/sec")
RE_CTP  = re.compile(r"Consumer (\d+) throughput: ([0-9.,' ]+) messages/sec")
RE_SAMP = re.compile(r"Samples: (\d+) per producer \((\d+) per pair\)")
RE_LAT  = re.compile(r"min ([0-9.]+) ns, mean ([0-9.]+) ns, "
                     r"max ([0-9.]+) ns, stddev ([0-9.]+) ns")
RE_HIST = re.compile(r"LatHist v1 emin=(\d+) sub=(\d+) nb=(\d+) "
                     r"samples=(\d+):(.*)")


def num(s):
    return float(s.replace(",", "").replace("'", "").replace(" ", ""))


def hist_edges(k):
    """Bucket k covers [lo, hi) nanoseconds; the top bucket is open."""
    e, s = LAT_EMIN + k // LAT_SUB, k % LAT_SUB
    step = (1 << e) // LAT_SUB
    lo = (1 << e) + s * step
    return lo, (math.inf if k == LAT_NB - 1 else lo + step)


def parse_hist(out):
    m = RE_HIST.search(out)
    if not m:
        return None
    emin, sub, nb, n = (int(m.group(i)) for i in (1, 2, 3, 4))
    if (emin, sub, nb) != (LAT_EMIN, LAT_SUB, LAT_NB):
        print(f"   LatHist contract mismatch: emin={emin} sub={sub} nb={nb}")
        return None
    h = [0] * LAT_NB
    try:
        for pair in m.group(5).split():
            k, c = pair.split(":")
            h[int(k)] = int(c)
    except (ValueError, IndexError):
        return None
    return h if sum(h) == n else None


def hist_pct(h, p):
    """p-quantile, interpolated inside the bucket that contains it."""
    n = sum(h)
    if 0 == n:
        return 0.0
    t, c = p * n, 0
    for k, v in enumerate(h):
        if v and c + v >= t:
            lo, hi = hist_edges(k)
            return lo if math.isinf(hi) else lo + (hi - lo) * ((t - c) / v)
        c += v
    return float(hist_edges(LAT_NB - 1)[0])


def disp_bins(h):
    out, prev = [], 0
    for cut in DISP_CUT + [LAT_NB]:
        out.append(sum(h[prev:cut]))
        prev = cut
    return out


def merge_hists(rs):
    """Pool per-run histograms by SUMMING (a per-bucket median would not sum
    to n).  A run whose p99 is a MAD outlier is KEPT - it is real machine
    behaviour - but reported with the counterfactual."""
    hs = [r["hist"] for r in rs]
    pooled = [sum(c) for c in zip(*hs)]
    notes = []
    if len(rs) < 5:
        return pooled, notes
    xs = [math.log(max(r["lat_p99"], 1.0)) for r in rs]
    med = statistics.median(xs)
    mad = 1.4826 * statistics.median([abs(x - med) for x in xs])
    for i, x in enumerate(xs):
        if mad > 0 and abs(x - med) > max(3 * mad, math.log(1.25)):
            alt = [sum(c) for c in zip(*[h for j, h in enumerate(hs)
                                         if j != i])]
            notes.append((i, math.exp(x), math.exp(med),
                          hist_pct(pooled, .99), hist_pct(alt, .99),
                          hist_pct(pooled, .999), hist_pct(alt, .999)))
    return pooled, notes


def boot_pct_ci(rs, p):
    """Bootstrap 95% CI halfwidth of the pooled p-quantile, RELATIVE.  The
    resampling unit is the RUN (samples inside one run share its machine
    state)."""
    hs = [r["hist"] for r in rs]
    if len(hs) < 2:
        return math.inf
    base = hist_pct([sum(c) for c in zip(*hs)], p)
    if 0 == base:
        return math.inf
    qs = sorted(hist_pct([sum(c) for c in zip(*random.choices(hs, k=len(hs)))],
                         p) for _ in range(BOOT_N))
    return (qs[int(0.975 * BOOT_N)] - qs[int(0.025 * BOOT_N)]) / 2 / base


def run_once(cfg, smoke=False):
    """One benchmark run.  Returns (status, metrics|None); status is one of
    ok / timeout / abort (FIFO-ordering abort() - a correctness bug, never
    retried) / config (placement impossible) / bad (unparseable output)."""
    var, pl, topo, mode = cfg
    n, m = NM(topo)
    k = 1 if smoke else samples_m(n)
    cmd = [str(BUILD / f"bench-router-{var}.out"), pl,
           "--prod", str(n), "--cons", str(m),
           "--samples", f"{k}m"] + mode_args(mode)
    env = dict(os.environ, LC_ALL="C")
    tmo = 60 if smoke else (RUN_TIMEOUT_SC if pl == "--same-core"
                            else RUN_TIMEOUT)
    try:
        p = subprocess.run(cmd, capture_output=True, text=True,
                           timeout=tmo, env=env)
    except subprocess.TimeoutExpired:
        return "timeout", None
    err = p.stderr or ""
    if p.returncode != 0:
        if "No HT sibling pairs" in err or "Bad " in err:
            return "config", None
        return "abort", None      # ordering violation = correctness bug
    out = p.stdout
    pf = {int(i): (float(t), int(ms)) for i, t, ms in RE_PFIN.findall(out)}
    cf = {int(i): (float(t), int(ms)) for i, t, ms in RE_CFIN.findall(out)}
    pt = {int(i): num(v) for i, v in RE_PTP.findall(out)}
    ct = {int(i): num(v) for i, v in RE_CTP.findall(out)}
    sm = RE_SAMP.search(out)
    lat = RE_LAT.search(out)
    hist = parse_hist(out)
    if (len(pf) != n or len(cf) != m or len(pt) != n or len(ct) != m
            or not (sm and lat and hist)):
        return "bad", None
    total = int(sm.group(1)) * n          # actual, after M-rounding
    makespan = max(t for t, _ in cf.values())
    crates = [ct[i] for i in range(m)]
    prates = [pt[i] for i in range(n)]
    return "ok", {
        # aggregate = work / makespan: the sum of per-consumer rates would
        # weight an early finisher's inflated rate although the system had
        # to wait for the straggler
        "tput": total / makespan,
        "bneck": min(crates),
        "medc": statistics.median(crates),
        "medp": statistics.median(prates),
        "fair_c": min(crates) / max(crates),
        "fair_p": min(prates) / max(prates),
        "miss_p": sum(ms for _, ms in pf.values()),
        "miss_c": sum(ms for _, ms in cf.values()),
        "total": total,
        "lat_min": float(lat.group(1)),
        "lat_mean": float(lat.group(2)),
        "lat_max": float(lat.group(3)),
        "lat_std": float(lat.group(4)),
        "lat_n": sum(hist),
        "lat_p50": hist_pct(hist, 0.50),
        "lat_p99": hist_pct(hist, 0.99),
        "lat_p999": hist_pct(hist, 0.999),
        "hist": hist,
        "threads": ([("P", i, pf[i][0], pt[i], pf[i][1]) for i in range(n)]
                    + [("C", i, cf[i][0], ct[i], cf[i][1])
                       for i in range(m)]),
        "rt": "setschedparam" not in err,
    }


def sched_regime(runs):
    rs = [r for v in runs.values() for r in v]
    return bool(rs) and all(r["rt"] for r in rs)


def ci_halfwidth(runs):
    """Bootstrap 95% CI halfwidth of the median aggregate, RELATIVE."""
    xs = [r["tput"] for r in runs]
    if len(xs) < 2:
        return math.inf
    med = statistics.median(xs)
    meds = sorted(statistics.median(random.choices(xs, k=len(xs)))
                  for _ in range(BOOT_N))
    lo, hi = meds[int(0.025 * BOOT_N)], meds[int(0.975 * BOOT_N)]
    return (hi - lo) / 2 / med


def reps_needed(runs):
    hw = ci_halfwidth(runs)
    if hw <= CI_TARGET:
        return len(runs)
    return math.ceil(len(runs) * (hw / CI_TARGET) ** 2)


def spread(runs):
    xs = sorted(r["tput"] for r in runs)
    n = len(xs)
    if n < 4:
        return 0.0
    med = statistics.median(xs)
    return (xs[int(.75 * (n - 1))] - xs[int(.25 * (n - 1))]) / med if med else 0


def fmt_need(runs):
    """Unstable configs flip between regimes run to run; repeating them does
    not help, so they get a verdict instead of a reps estimate."""
    s = spread(runs)
    if s > UNSTABLE_IQR:
        return f"unstable ±{s * 100:.0f}%"
    n = reps_needed(runs)
    return f"needs ~{n}" if n <= 200 else "needs >200"


def converged(runs):
    return len(runs) >= R_MIN and ci_halfwidth(runs) <= CI_TARGET


def linreg(xs, ys):
    """Least squares y = a + b*x; returns (a, b, r2)."""
    n = len(xs)
    mx, my = sum(xs) / n, sum(ys) / n
    sxx = sum((x - mx) ** 2 for x in xs)
    sxy = sum((x - mx) * (y - my) for x, y in zip(xs, ys))
    if sxx == 0:
        return my, 0.0, 0.0
    b = sxy / sxx
    a = my - b * mx
    ss_res = sum((y - (a + b * x)) ** 2 for x, y in zip(xs, ys))
    ss_tot = sum((y - my) ** 2 for y in ys)
    r2 = 1 - ss_res / ss_tot if ss_tot > 0 else 1.0
    return a, b, r2


def solve_ols(X, Y):
    """OLS via normal equations; returns (betas, r2, tstats)."""
    k = len(X[0])
    n = len(X)
    XtX = [[sum(X[r][i] * X[r][j] for r in range(n)) for j in range(k)]
           for i in range(k)]
    XtY = [sum(X[r][i] * Y[r] for r in range(n)) for i in range(k)]
    A = [XtX[i][:] + [1.0 if i == j else 0.0 for j in range(k)]
         for i in range(k)]
    for col in range(k):
        piv = max(range(col, k), key=lambda r: abs(A[r][col]))
        A[col], A[piv] = A[piv], A[col]
        d = A[col][col]
        if abs(d) < 1e-12:
            return None, 0.0, None
        A[col] = [v / d for v in A[col]]
        for r in range(k):
            if r != col and A[r][col] != 0:
                f = A[r][col]
                A[r] = [v - f * w for v, w in zip(A[r], A[col])]
    inv = [row[k:] for row in A]
    betas = [sum(inv[i][j] * XtY[j] for j in range(k)) for i in range(k)]
    pred = [sum(b * x for b, x in zip(betas, X[r])) for r in range(n)]
    my = sum(Y) / n
    ss_res = sum((y - p) ** 2 for y, p in zip(Y, pred))
    ss_tot = sum((y - my) ** 2 for y in Y)
    r2 = 1 - ss_res / ss_tot if ss_tot > 0 else 1.0
    sigma2 = ss_res / max(n - k, 1)
    tstats = [betas[i] / math.sqrt(sigma2 * inv[i][i])
              if inv[i][i] > 0 else 0.0 for i in range(k)]
    return betas, r2, tstats


def eta2(pairs):
    """One-way variance explained (eta squared) for (level, y) pairs."""
    grand = sum(y for _, y in pairs) / len(pairs)
    groups = {}
    for lv, y in pairs:
        groups.setdefault(lv, []).append(y)
    ss_between = sum(len(g) * (sum(g) / len(g) - grand) ** 2
                     for g in groups.values())
    ss_total = sum((y - grand) ** 2 for _, y in pairs)
    return ss_between / ss_total if ss_total > 0 else 0.0


def render_table(headers, rows):
    """Markdown table with every column padded to its widest cell."""
    widths = [max(len(str(headers[i])), *(len(str(r[i])) for r in rows))
              for i in range(len(headers))]
    def line(cells):
        return "| " + " | ".join(str(c).ljust(w)
                                 for c, w in zip(cells, widths)) + " |"
    sep = "|" + "|".join("-" * (w + 2) for w in widths) + "|"
    return [line(headers), sep] + [line(r) for r in rows]


def champions(runs, failed):
    """Per placement, the three configurations a user chooses between; the
    pool is the converged ones (a wide-CI median can win a title by luck)."""
    out = {}
    for pl in PLACEMENTS:
        cs = [c for c in runs if c[1] == pl and c not in failed and runs[c]]
        if not cs:
            out[pl] = None
            continue
        stat = {}
        for c in cs:
            pooled, notes = merge_hists(runs[c])
            tp = statistics.median(r["tput"] for r in runs[c])
            mn = statistics.median(r["lat_mean"] for r in runs[c])
            stat[c] = {
                "hist": pooled, "notes": notes, "reps": len(runs[c]),
                "tput": tp, "mean": mn,
                "bneck": statistics.median(r["bneck"] for r in runs[c]),
                "medc": statistics.median(r["medc"] for r in runs[c]),
                "fair": statistics.median(r["fair_c"] for r in runs[c]),
                "p01": hist_pct(pooled, .01), "p50": hist_pct(pooled, .50),
                "p99": hist_pct(pooled, .99), "p999": hist_pct(pooled, .999),
                "inflight": tp * mn / 1e9,      # Little's law: L = lambda*W
                "tputci": ci_halfwidth(runs[c]),
                "conv": converged(runs[c]),
            }
        pool = [c for c in cs if stat[c]["conv"]] or cs
        pick = {
            "fast": max(pool, key=lambda c: (stat[c]["tput"], -stat[c]["p99"])),
            "calm": min(pool, key=lambda c: (stat[c]["p99"], -stat[c]["tput"])),
            "quick": min(pool, key=lambda c: (stat[c]["mean"],
                                              -stat[c]["tput"])),
        }
        for c in set(pick.values()):
            stat[c]["p99ci"] = boot_pct_ci(runs[c], .99)
        near = {}
        for g, key in (("fast", "tput"), ("calm", "p99"), ("quick", "mean")):
            w = stat[pick[g]][key]
            near[g] = [lab(c) for c in pool if c != pick[g]
                       and abs(stat[c][key] - w) <= 0.01 * w]
        out[pl] = dict(pick, stat=stat, near=near)
    return out


# ------------------------------------------------- screen summary rendering
W_LBL, BAR_DEC = 9, 6.0
WIDE = shutil.get_terminal_size((100, 24)).columns >= 99
BAR_W, W_SHARE, W_CNT = (12, 7, 6) if WIDE else (7, 7, 4)
PANEL = BAR_W + W_SHARE + W_CNT + 4
COLOR = sys.stdout.isatty()
BAND_COL = ["32"] * 4 + ["33"] * 4 + ["31"] * 2


def si(n):
    if n >= 1e6:
        return f"{n / 1e6:.2f}M" if W_CNT >= 6 else f"{n / 1e6:.1f}M"
    if n >= 1e4:
        return f"{n / 1e3:.0f}k"
    return str(n)


def fmt_ns(v):
    if v < 1000:
        return f"{v:.0f} ns"
    if v < 10000:
        return f"{v / 1e3:.1f} us"
    if v < 1e6:
        return f"{v / 1e3:.0f} us"
    return f"{v / 1e6:.2f} ms"


def bar(c, n):
    """Logarithmic bar over BAR_DEC decades; gridlines at 1% and 0.01%."""
    t = ["·"] * BAR_W
    for k in (2, 4):
        t[int(round(BAR_W * (BAR_DEC - k) / BAR_DEC)) - 1] = "┊"
    if 0 == c:
        return "".join(t)
    raw = BAR_W * (BAR_DEC + math.log10(c / n)) / BAR_DEC
    if raw < 1:
        return "▏" + "".join(t[1:])
    ln = min(BAR_W, int(round(raw)))
    return "█" * ln + "".join(t[ln:])


def fmt_pct(c, n):
    if not c:
        return "-"
    s = 100.0 * c / n
    return (f"{s:.1f}%" if s >= 10 else f"{s:.2f}%" if s >= 0.1
            else f"{s:.3f}%" if s >= 0.001 else "<0.001%")


def cell(c, n, band):
    sh = fmt_pct(c, n)
    b = bar(c, n)
    if COLOR:
        b = f"\033[{BAND_COL[band]}m{b}\033[0m"
    return ("│ " + b + sh.rjust(W_SHARE) + " "
            + ("-" if 0 == c else si(c)).rjust(W_CNT) + "│")


def panel_top(goal):
    t = goal[:PANEL - 5]
    return "┌─ " + t + " " + "─" * (PANEL - len(t) - 5) + "┐"


def panel_sub(cfg, st):
    mark = "" if st.get("conv", True) else "!"
    head = f" {cfg[0]} {cfg[2]} {cfg[3]} · {st['tput'] / 1e6:.0f} M/s{mark}"
    s = f"{head} · {st['reps']}r"
    if len(s) > PANEL - 2:
        s = head
    return "│" + s[:PANEL - 2].ljust(PANEL - 2) + "│"


def wrap_frags(frags, width, indent="  "):
    lines, cur = [], ""
    for f in frags:
        cand = f if not cur else cur + " · " + f
        if len(indent) + len(cand) <= width:
            cur = cand
        else:
            if cur:
                lines.append(indent + cur)
            cur = f
    if cur:
        lines.append(indent + cur)
    return lines


PLACE_NOTE = {
    "--cores": "Distinct physical cores while they last, then HT siblings, "
               "then wrap.",
    "--siblings": "Consumer k and producer k packed on the HT pair of one "
                  "physical core.",
    "--same-core": "ALL threads on one logical CPU: every hand-off costs a "
                   "context switch.",
}


def print_latency_summary(champs, rt=True):
    w = W_LBL + 1 + 3 * PANEL + 2
    p = print
    p("\n" + "═" * w)
    p(" LATENCY DISTRIBUTION · where the messages actually landed")
    p("═" * w)
    if not rt:
        p(" !! MEASURED WITHOUT REAL-TIME PRIORITY.  SCHED_FIFO was refused")
        p(" !! (the script was not run as root), so any other task could")
        p(" !! preempt the workers.  All placements were measured the same")
        p(" !! way and stay comparable with each other, but wherever threads")
        p(" !! share a core a foreign task steals from all of them at once.")
        p(" !! Re-run as root before trusting these numbers.")
        p("")
    p(" For each way of placing the threads, the three configurations you")
    p(" would actually choose between: most messages per second (aggregate")
    p(" over all consumers), smallest 1-in-100 worst case, smallest average")
    p(" delay.  A row is a delay band; the bar is the share of messages that")
    p(" landed in it.  Bars are LOGARITHMIC - each 10x drop in share costs")
    p(" ~2 characters.  The % and the count beside every bar are the exact")
    p(" truth.  'in flight N' = messages queued inside the router's lanes.")
    for pl in PLACEMENTS:
        ch = champs.get(pl)
        p("")
        if not ch:
            p(f"{pl.lstrip('-'):<{W_LBL}} no data - every run failed")
            continue
        cfgs = [ch[g] for g, _, _ in GOALS]
        sts = [ch["stat"][c] for c in cfgs]
        hs = [s["hist"] for s in sts]
        ns = [sum(h) for h in hs]
        bins = [disp_bins(h) for h in hs]
        p(pl.lstrip("-").ljust(W_LBL + 1)
          + " ".join(panel_top(g[1]) for g in GOALS))
        p(" " * (W_LBL + 1)
          + " ".join(panel_sub(c, s) for c, s in zip(cfgs, sts)))
        for i, lbl in enumerate(DISP_LABEL):
            p(lbl.rjust(W_LBL) + " "
              + " ".join(cell(b[i], n, i) for b, n in zip(bins, ns)))
        p(" " * (W_LBL + 1)
          + " ".join(["└" + "─" * (PANEL - 2) + "┘"] * 3))
        for ln in wrap_frags([
                "in flight " + " / ".join(f"{s['inflight']:.0f}"
                                          for s in sts),
                "floor " + " / ".join(fmt_ns(s["p01"]) for s in sts),
                "half within " + " / ".join(fmt_ns(s["p50"]) for s in sts),
                "99 in 100 within "
                + " / ".join(fmt_ns(s["p99"]) for s in sts),
                "past 256 us: " + " / ".join(str(b[9]) for b in bins)
                + " messages"], w):
            p(ln)
        p("  " + PLACE_NOTE.get(pl, ""))
        if cfgs[1] == cfgs[2]:
            p("  The same configuration wins both lowest p99 and lowest "
              "mean here.")
        for c, s in dict(zip(cfgs, sts)).items():
            for i, bad, mid, p99, p99a, p999, p999a in s["notes"]:
                for ln in wrap_frags(
                        [f"!! {lab(c)} run {i}: p99 {fmt_ns(bad)} vs "
                         f"{fmt_ns(mid)} median - KEPT",
                         f"without it p99 {fmt_ns(p99a)} "
                         f"({(p99a / p99 - 1) * 100:+.1f}%)",
                         f"p99.9 {fmt_ns(p999a)} "
                         f"({(p999a / p999 - 1) * 100:+.1f}%)"], w):
                    p(ln)
    p("")
    p("─" * w)
    p(" Mass on the LEFT (under 256 ns) = the message crossed as fast as")
    p(" the hardware can.  Mass in the MIDDLE (1-64 us) = the lanes were")
    p(" full of work and the message waited its turn: that is the price of")
    p(" throughput, not the cost of a transfer.  Everything past 256 us is")
    p(" not the router at all: a timer tick or another task taking the CPU.")
    best = {}
    for g, _, _ in GOALS:
        cand = [(champs[pl]["stat"][champs[pl][g]], champs[pl][g], pl)
                for pl in PLACEMENTS if champs.get(pl)]
        if not cand:
            continue
        best[g] = (max(cand, key=lambda t: t[0]["tput"]) if g == "fast"
                   else min(cand, key=lambda t: t[0]["p99" if g == "calm"
                                                    else "mean"]))
    if best:
        p("")
        p(" WHAT TO PICK for your own system")
        txt = {"fast": "throughput above all", "calm": "lowest worst case",
               "quick": "lowest average delay"}
        num_ = {"fast": lambda s: f"{s['tput'] / 1e6:.0f} M msg/s",
                "calm": lambda s: f"p99 {fmt_ns(s['p99'])}",
                "quick": lambda s: f"mean {fmt_ns(s['mean'])}"}
        for g, _, _ in GOALS:
            if g not in best:
                continue
            s, c, pl = best[g]
            p(f"   {txt[g]:<22}-> {lab(c):<16} on "
              f"{pl.lstrip('-'):<10} {num_[g](s)}"
              + ("" if s.get("conv", True) else "   (! unconverged)"))
        p(" The FASTEST title naturally goes to a big topology: aggregate")
        p(" grows with the number of consumers.  Compare the per-consumer")
        p(" median column in the report when sizing a single stream.")
    p(" Full tables: bench_router_report.md")
    p(" Raw runs: bench_router_results.csv, bench_router_threads.csv, "
      "bench_router_hist.csv")


LEGEND = f"""\
## Legend - what everything in this report means

**One table = one build variant + placement + topology.**  A topology
`NxM` runs N producers and M consumers over the router's N x M matrix of
SPSC lanes; every producer sends its messages round-robin over the M
consumers and every (producer, consumer) pair is verified to arrive in
exact FIFO order.  Total volume per run is held at ~{TOTAL_M}M messages
regardless of topology (per-producer count = {TOTAL_M}/N, rounded to whole
millions), so run durations stay comparable and rates are unaffected.

Modes:

| Row      | Meaning                                                             |
|----------|---------------------------------------------------------------------|
| `single` | one message per call (`rb_route_push` / `rb_route_pull`)            |
| `bN`     | per-lane bursts of N (`rb_route_push_burst` / `rb_route_pull_burst`)|
| `auto`   | burst size picked by `rb_route_batch_size()` per lane               |

There is no `wait` row: the router has no blocking API.  Full-sweep
topologies ({", ".join(TOPO_FULL)}) run all {len(FULL_MODES)} modes; the
rest ({", ".join(TOPO_RED)}) run {{{", ".join(RED_MODES)}}} - three
well-spread points on the 1/B axis that still feed the global regression.
`--same-core` runs only {{{", ".join(TOPO_SC)}}} x the reduced modes: its
context-switch regime is topology-insensitive and excluded from the fits.

Build variants: `line` = default lane format (7 messages + flag per
64-byte cache line); `idx` = `-DRB_INT_INDEXED` (plain cells, free-running
indices).  Placements: `--cores` = distinct physical cores first, then HT
siblings, then wrap; `--siblings` = consumer k + producer k packed on one
physical core's HT pair; `--same-core` = ALL threads on one logical CPU.
On this machine ({PHYS} physical cores / {LOGICAL} logical CPUs) big
topologies overflow: their real CPU regime is listed with each table.

Columns:

| Column      | Meaning                                                                                                                                                              |
|-------------|----------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| `reps`      | runs until the aggregate median was solid (95% CI within +-{CI_TARGET:.0%}); `N! (needs ~M)` = not reached, `N! (unstable +-X%)` = flips between regimes, repeating does not help |
| `agg M/s`   | AGGREGATE throughput: total messages / the slowest consumer's elapsed time (work over makespan - what a user observes).  Drives convergence and champions            |
| `bneck M/s` | the slowest consumer's own rate - the guarantee any single stream gets                                                                                               |
| `med M/s`   | median per-consumer rate - the regression input, comparable across topologies                                                                                        |
| `fair`      | min/max consumer rate; 1.00 = perfectly even service                                                                                                                 |
| `per-P M/s` | every producer's own send rate, slash-separated in index order 0..N-1 (median over reps)                                                                             |
| `per-C M/s` | every consumer's own receive rate, slash-separated in index order 0..M-1 (median over reps)                                                                          |
| `lat ...`   | per-message latency stamped at CREATION (batching wait included), sampled every {LAT_STRIDE_DOC}th message per pair; percentiles from the pooled histogram of all reps           |
| `in flight` | messages inside the router at any instant, from Little's law L = agg x mean                                                                                          |
| `miss p/c`  | producer/consumer sched_yield fallbacks, summed over threads (median over reps)                                                                                      |

The per-topology cost fit `ns/msg = a + T/B` uses the fixed-B rows ONLY
(`single` is a different code path and would bias T; `auto`'s B varies).
`Delta7` = mean residual of {{b7,b14,b28}} minus {{b8,b16,b32}}: negative
means line-aligned batches (multiples of 7) genuinely help the line format.
`knee` = smallest measured B within 5% of the fitted floor `a`.
"""


# ----------------------------------------------------------------- main
def collect():
    """Build, smoke, run all configs adaptively; returns (runs, failed)."""
    build_binaries()
    configs = all_configs()
    runs = {c: [] for c in configs}
    failed = {}
    retries = {}

    print(f"\nmachine: {PHYS} physical cores / {LOGICAL} logical CPUs")
    print(f"{len(configs)} configs, ~{TOTAL_M}M msgs/run total, "
          f"reps {R_MIN}..{R_MAX} (CI target ±{CI_TARGET:.0%}); "
          f"expect roughly 2 hours")

    print("\n== smoke round (1M msgs per producer, discarded)")
    for c in configs:
        st, _ = run_once(c, smoke=True)
        if st != "ok":
            print(f"   SMOKE {st.upper()}: {lab(c)} {c[1]}")
            failed[c] = f"smoke {st}"

    rnd = 0
    while True:
        rnd += 1
        pending = [c for c in configs if c not in failed
                   and len(runs[c]) < r_max(c) and not converged(runs[c])]
        if not pending:
            break
        print(f"== round {rnd}: {len(pending)} configs pending")
        for c in pending:
            st, r = run_once(c)
            if st == "abort":
                print(f"   ORDERING ABORT: {lab(c)} {c[1]} - "
                      f"correctness bug, not retried")
                failed[c] = "ABORT (ordering violation)"
                continue
            if st != "ok":
                retries[c] = retries.get(c, 0) + 1
                print(f"   RUN {st.upper()}: {lab(c)} {c[1]} "
                      f"(retry {retries[c]}/{MAX_RETRY})")
                if retries[c] > MAX_RETRY:
                    failed[c] = st
                continue
            runs[c].append(r)
            n = len(runs[c])
            tag = f"{c[0]:4s} {c[1].lstrip('-'):9s} {c[2]:>4s} {c[3]:6s}"
            if n >= R_MIN:
                hw = ci_halfwidth(runs[c])
                status = ("converged" if hw <= CI_TARGET
                          else fmt_need(runs[c]))
                print(f"   {tag}: {r['tput'] / 1e6:7.1f} M/s  "
                      f"CI ±{hw:.1%} -> {status}")
            else:
                print(f"   {tag}: {r['tput'] / 1e6:7.1f} M/s  "
                      f"({n}/{R_MIN} min reps)")

    # ------------------------------------------------------------- CSV
    with open(ROOT / "bench_router_results.csv", "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["variant", "placement", "topo", "mode", "rep",
                    "aggregate", "bottleneck", "med_cons", "med_prod",
                    "fair_c", "fair_p", "miss_p", "miss_c", "total_msgs",
                    "lat_min", "lat_mean", "lat_max", "lat_std", "lat_n",
                    "lat_p50", "lat_p99", "lat_p999", "rt"])
        for c, rs in runs.items():
            for i, r in enumerate(rs):
                w.writerow([c[0], c[1], c[2], c[3], i,
                            f"{r['tput']:.0f}", f"{r['bneck']:.0f}",
                            f"{r['medc']:.0f}", f"{r['medp']:.0f}",
                            f"{r['fair_c']:.4f}", f"{r['fair_p']:.4f}",
                            r["miss_p"], r["miss_c"], r["total"],
                            f"{r['lat_min']:.0f}", f"{r['lat_mean']:.0f}",
                            f"{r['lat_max']:.0f}", f"{r['lat_std']:.0f}",
                            r["lat_n"], f"{r['lat_p50']:.0f}",
                            f"{r['lat_p99']:.0f}", f"{r['lat_p999']:.0f}",
                            int(r["rt"])])

    with open(ROOT / "bench_router_threads.csv", "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["variant", "placement", "topo", "mode", "rep",
                    "role", "idx", "elapsed", "rate", "misses"])
        for c, rs in runs.items():
            for i, r in enumerate(rs):
                for role, idx, el, rate, ms in r["threads"]:
                    w.writerow([c[0], c[1], c[2], c[3], i, role, idx,
                                f"{el:.6f}", f"{rate:.0f}", ms])

    with open(ROOT / "bench_router_hist.csv", "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["variant", "placement", "topo", "mode", "rep",
                    "bucket", "lo_ns", "hi_ns", "count"])
        for c, rs in runs.items():
            for i, r in enumerate(rs):
                for k, n in enumerate(r["hist"]):
                    if n:
                        lo, hi = hist_edges(k)
                        w.writerow([c[0], c[1], c[2], c[3], i, k, lo,
                                    "" if math.isinf(hi) else hi, n])
    return runs, failed


def load_runs():
    """Rebuild (runs, failed) from the three CSVs of a previous run - the
    inverse of the CSV write in collect().  Configs absent from the CSVs
    stay empty and render as FAILED rows."""
    runs = {c: [] for c in all_configs()}

    def rows(name):
        with open(ROOT / name, newline="") as f:
            for row in csv.DictReader(f):
                c = (row["variant"], row["placement"], row["topo"],
                     row["mode"])
                if c in runs:            # skip configs no longer in the sets
                    yield c, int(row["rep"]), row

    for c, i, r in rows("bench_router_results.csv"):
        while len(runs[c]) <= i:
            runs[c].append(None)
        runs[c][i] = {
            "tput": float(r["aggregate"]), "bneck": float(r["bottleneck"]),
            "medc": float(r["med_cons"]), "medp": float(r["med_prod"]),
            "fair_c": float(r["fair_c"]), "fair_p": float(r["fair_p"]),
            "miss_p": int(r["miss_p"]), "miss_c": int(r["miss_c"]),
            "total": int(r["total_msgs"]),
            "lat_min": float(r["lat_min"]), "lat_mean": float(r["lat_mean"]),
            "lat_max": float(r["lat_max"]), "lat_std": float(r["lat_std"]),
            "lat_n": int(r["lat_n"]),
            "lat_p50": float(r["lat_p50"]), "lat_p99": float(r["lat_p99"]),
            "lat_p999": float(r["lat_p999"]),
            "hist": [0] * LAT_NB, "threads": [], "rt": r["rt"] == "1",
        }
    for c, i, r in rows("bench_router_threads.csv"):
        runs[c][i]["threads"].append((r["role"], int(r["idx"]),
                                      float(r["elapsed"]), float(r["rate"]),
                                      int(r["misses"])))
    for c, i, r in rows("bench_router_hist.csv"):
        runs[c][i]["hist"][int(r["bucket"])] = int(r["count"])
    return runs, {}


# ------------------------------------------------------------------- fits
def topo_fit(runs, failed, var, pl, topo):
    """Per-topology fit ns/msg-per-consumer = a + T/B over fixed-B rows.
    Returns (a, T, r2, knee, d7, pts) or None."""
    pts = []
    for b in BATCHES:
        c = (var, pl, topo, f"b{b}")
        if c in runs and runs[c] and c not in failed:
            medc = statistics.median(r["medc"] for r in runs[c])
            if medc > 0:
                pts.append((b, 1e9 / medc))
    if len(pts) < 4:
        return None
    a, T, r2 = linreg([1.0 / b for b, _ in pts], [y for _, y in pts])
    knee = next((b for b, _ in pts if a > 0 and a + T / b <= 1.05 * a), None)
    res = {b: y - (a + T / b) for b, y in pts}
    d7 = None
    if all(b in res for b in (7, 14, 28, 8, 16, 32)):
        d7 = (sum(res[b] for b in (7, 14, 28)) / 3
              - sum(res[b] for b in (8, 16, 32)) / 3)
    return a, T, r2, knee, d7, pts


def cons_bound(r, n, m):
    """The side that waited more marks the OTHER side as the constraint."""
    if r["miss_p"] != r["miss_c"]:
        return r["miss_p"] > r["miss_c"]
    return n >= m


CONS_TERMS = [
    ("a0    (per-msg floor: line, 1 lane, no HT)", "ns/msg"),
    ("s     (scan cost per extra producer lane)", "ns/msg"),
    ("fM    (footprint per extra consumer)", "ns/msg"),
    ("T0    (per-batch fixed overhead)", "ns/batch"),
    ("Ts    (per-batch scan, per extra lane)", "ns/batch"),
    ("HT    (full sibling-sharing penalty)", "ns/msg"),
    ("OS    (oversubscription penalty, 8x8 only)", "ns/msg"),
    ("V     (idx variant floor delta)", "ns/msg"),
    ("V/B   (idx per-batch delta)", "ns/batch"),
    ("Vs    (idx scan delta per lane)", "ns/msg"),
    ("S     (single-call path tax)", "ns/msg"),
]
PROD_TERMS = [
    ("a0    (per-msg floor)", "ns/msg"),
    ("fM    (fan-out footprint per consumer)", "ns/msg"),
    ("T0    (per-batch fixed overhead)", "ns/batch"),
    ("HT    (full sibling-sharing penalty)", "ns/msg"),
    ("V     (idx variant floor delta)", "ns/msg"),
    ("V/B   (idx per-batch delta)", "ns/batch"),
    ("S     (single-call path tax)", "ns/msg"),
]


def global_fits(runs, failed):
    """Consumer- and producer-side global OLS over cores/siblings runs.
    Same-core is excluded (context-switch regime is not additive-linear);
    auto is excluded (B unknown).  Returns (cons, prod), each
    (betas, r2, tstats, nrows) or None."""
    Xc, Yc, Xp, Yp = [], [], [], []
    for c, rs in runs.items():
        var, pl, topo, mode = c
        if pl == "--same-core" or c in failed:
            continue
        bs = fixed_B(mode)
        if not bs:
            continue
        B, S = bs
        n, m = NM(topo)
        t = n + m
        fht = f_ht(pl, t)
        osub = 1.0 if t > LOGICAL else 0.0
        V = 1.0 if var == "idx" else 0.0
        for r in rs:
            if cons_bound(r, n, m):
                Xc.append([1.0, n - 1, m, 1 / B, (n - 1) / B, fht, osub,
                           V, V / B, V * (n - 1), S])
                Yc.append(1e9 / r["medc"])
            else:
                Xp.append([1.0, m, 1 / B, fht, V, V / B, S])
                Yp.append(1e9 / r["medp"])
    cons = prod = None
    if len(Xc) > 2 * len(CONS_TERMS):
        b, r2, ts = solve_ols(Xc, Yc)
        if b:
            cons = (b, r2, ts, len(Xc))
    if len(Xp) > 2 * len(PROD_TERMS):
        b, r2, ts = solve_ols(Xp, Yp)
        if b:
            prod = (b, r2, ts, len(Xp))
    return cons, prod


def reconstruct(cons, var, pl, topo):
    """(a_hat, T_hat) for a per-topology fit from the global consumer fit."""
    b = cons[0]
    n, m = NM(topo)
    t = n + m
    V = 1.0 if var == "idx" else 0.0
    a_hat = (b[0] + b[1] * (n - 1) + b[2] * m + b[5] * f_ht(pl, t)
             + b[6] * (1.0 if t > LOGICAL else 0.0) + b[7] * V
             + b[9] * V * (n - 1))
    T_hat = b[3] + b[4] * (n - 1) + b[8] * V
    return a_hat, T_hat


# ----------------------------------------------------------------- report
def regime_note(pl, topo):
    n, m = NM(topo)
    t = n + m
    if pl == "--same-core":
        return "one logical CPU"
    if pl == "--cores":
        if t <= PHYS:
            return "distinct physical cores"
        if t <= LOGICAL:
            return f"HT-fill: {2 * (t - PHYS)} of {t} threads on siblings"
        return f"OVERSUBSCRIBED: {t} threads on {LOGICAL} CPUs"
    if t > LOGICAL:
        return f"OVERSUBSCRIBED: {t} threads on {LOGICAL} CPUs"
    return "HT pairs" + ("" if n == m else " + same-role packing")


def make_report(runs, failed, champs):
    rt = sched_regime(runs)
    rep = [f"# Router topology x batch matrix - "
           f"{datetime.now():%Y-%m-%d %H:%M}, ~{TOTAL_M}M msgs/run, "
           f"CI target ±{CI_TARGET:.0%}, latency sampled every "
           f"{LAT_STRIDE_DOC}th message", ""]
    if not rt:
        rep += ["> **Measured WITHOUT real-time priority.**  `SCHED_FIFO` "
                "was refused (not run as root), so any other task could "
                "preempt the workers.  All placements were measured the "
                "same way and stay comparable with each other, but wherever "
                "threads share a core a foreign task steals from all of "
                "them at once.  Re-run as root before trusting the absolute "
                "numbers.", ""]
    aborts = [c for c, why in failed.items() if "ABORT" in why]
    if aborts:
        rep += ["> **CORRECTNESS FAILURES.**  These configurations "
                "abort()ed on a FIFO-ordering violation - this is a router "
                "bug, not noise, and it was NOT retried:", ""]
        rep += [f"> - {lab(c)} {c[1]}" for c in aborts]
        rep.append("")
    rep.append(LEGEND)

    def med(c, k):
        return statistics.median(r[k] for r in runs[c])

    def tmed(c):
        """Per-thread cells: each P / C index's own rate (median over reps),
        M/s, in index order - '24.9/24.8' style."""
        acc = {}
        for r in runs[c]:
            for role, idx, _el, rate, _ms in r["threads"]:
                acc.setdefault((role, idx), []).append(rate)

        def cell(role):
            n = sum(1 for k in acc if k[0] == role)
            return "/".join(f"{statistics.median(acc[(role, i)]) / 1e6:.1f}"
                            for i in range(n))
        return cell("P"), cell("C")

    # ------------------------- champions per placement
    rep.append("\n## Where the latency lands - the three choices per "
               "placement\n")
    rep.append("Only configurations whose aggregate median converged to "
               f"±{CI_TARGET:.0%} may win; a winner marked `!` did not, "
               "because nothing in that placement did.  The FASTEST title "
               "naturally goes to a big topology (aggregate grows with "
               "consumers); use the med M/s column when sizing one "
               "stream.\n")
    rows = []
    unconv = False
    for pl in PLACEMENTS:
        ch = champs.get(pl)
        if not ch:
            rows.append([pl, "-", "no data"] + [""] * 10)
            continue
        for g, title, _ in GOALS:
            c = ch[g]
            s = ch["stat"][c]
            tied = ", ".join(ch["near"][g][:3]) or "-"
            ci = s.get("p99ci", math.inf)
            unconv = unconv or not s["conv"]
            rows.append([pl, title, lab(c) + ("" if s["conv"] else " !"),
                         f"{s['tput'] / 1e6:.0f}",
                         f"{s['tputci'] * 100:.1f}",
                         f"{s['medc'] / 1e6:.0f}", f"{s['fair']:.2f}",
                         fmt_ns(s["p50"]), fmt_ns(s["p99"]),
                         "n/a" if math.isinf(ci) else f"{ci * 100:.1f}",
                         fmt_ns(s["p999"]), f"{s['inflight']:.0f}", tied])
    rep.extend(render_table(["placement", "goal", "winner", "agg M/s",
                             "agg ±%", "med M/s", "fair", "p50", "p99",
                             "p99 ±%", "p99.9", "in flight", "within 1%"],
                            rows))
    if unconv:
        rep.append("\n**A `!` above means the run was too noisy to rank.**  "
                   "Re-run on an otherwise idle machine before acting on "
                   "those rows.")

    rep.append("\nShare of messages per delay band, pooled over all reps "
               "of the winning configuration:\n")
    hdr = ["band"]
    cols = []
    for pl in PLACEMENTS:
        ch = champs.get(pl)
        for g, title, _ in GOALS:
            hdr.append(f"{pl.lstrip('-')} {g}")
            cols.append(disp_bins(ch["stat"][ch[g]]["hist"]) if ch else None)
    brows = []
    for i, lbl in enumerate(DISP_LABEL):
        row = [lbl]
        for b in cols:
            row.append("-" if b is None else fmt_pct(b[i], sum(b)))
        brows.append(row)
    rep.extend(render_table(hdr, brows))

    # ------------------------- per (variant, placement, topology) tables
    def cfg_cells(c, st):
        if c in failed or not runs[c]:
            return None
        hw = ci_halfwidth(runs[c])
        repcell = (f"{len(runs[c])}" if converged(runs[c])
                   else f"{len(runs[c])}! ({fmt_need(runs[c])})")
        s = st.get(c) or {}
        pcell, ccell = tmed(c)
        return [repcell, f"{med(c, 'tput') / 1e6:.1f}", f"{hw * 100:.2f}",
                f"{med(c, 'bneck') / 1e6:.1f}",
                f"{med(c, 'medc') / 1e6:.1f}", f"{med(c, 'fair_c'):.2f}",
                pcell, ccell,
                fmt_ns(med(c, "lat_mean")), fmt_ns(s.get("p50", 0)),
                fmt_ns(s.get("p99", 0)), fmt_ns(s.get("p999", 0)),
                f"{s.get('inflight', 0):.0f}",
                f"{med(c, 'miss_p'):.0f}/{med(c, 'miss_c'):.0f}"]

    HDR = ["reps", "agg M/s", "CI ±%", "bneck M/s", "med M/s", "fair",
           "per-P M/s", "per-C M/s",
           "lat mean", "p50", "p99", "p99.9", "in flight", "miss p/c"]
    overall = []                  # (agg, mean lat, cfg, converged)
    fits = {}
    for var in VARIANTS:
        for pl in ("--cores", "--siblings"):
            rep.append(f"\n## {var} {pl}\n")
            st = (champs.get(pl) or {}).get("stat", {})
            for topo in TOPO_FULL:
                rep.append(f"\n### {topo}  ({regime_note(pl, topo)})\n")
                rows = []
                for m in FULL_MODES:
                    c = (var, pl, topo, m)
                    cells = cfg_cells(c, st)
                    if cells is None:
                        rows.append([m, failed.get(c, "FAILED")]
                                    + [""] * (len(HDR) - 1))
                        continue
                    rows.append([m] + cells)
                    overall.append((med(c, "tput"), med(c, "lat_mean"),
                                    c, converged(runs[c])))
                rep.extend(render_table(["mode"] + HDR, rows))
                ft = topo_fit(runs, failed, var, pl, topo)
                if ft:
                    a, T, r2, knee, d7, _ = ft
                    fits[(var, pl, topo)] = ft
                    line = (f"\nCost fit (fixed-B rows only)  "
                            f"ns/msg-per-consumer = a + T/B:  "
                            f"a = {a:.2f} ns,  T = {T:.1f} ns/batch,  "
                            f"R² = {r2:.3f}")
                    if knee:
                        line += f",  knee B = {knee}"
                    if d7 is not None and var == "line":
                        line += (f",  Delta7 = {d7:+.2f} ns "
                                 f"({'7-aligned batches help' if d7 < 0 else 'no line-alignment gain'})")
                    rep.append(line)
            rep.append(f"\n### reduced topologies "
                       f"({', '.join(TOPO_RED)})\n")
            rows = []
            for topo in TOPO_RED:
                for m in RED_MODES:
                    c = (var, pl, topo, m)
                    cells = cfg_cells(c, st)
                    if cells is None:
                        rows.append([topo, m, failed.get(c, "FAILED")]
                                    + [""] * (len(HDR) - 1))
                        continue
                    rows.append([topo, m] + cells)
                    overall.append((med(c, "tput"), med(c, "lat_mean"),
                                    c, converged(runs[c])))
            rep.extend(render_table(["topo", "mode"] + HDR, rows))

    rep.append("\n## same-core (context-switch regime; excluded from "
               "the fits)\n")
    st = (champs.get("--same-core") or {}).get("stat", {})
    rows = []
    for var in VARIANTS:
        for topo in TOPO_SC:
            for m in RED_MODES:
                c = (var, "--same-core", topo, m)
                cells = cfg_cells(c, st)
                if cells is None:
                    rows.append([var, topo, m, failed.get(c, "FAILED")]
                                + [""] * (len(HDR) - 1))
                    continue
                rows.append([var, topo, m] + cells)
                overall.append((med(c, "tput"), med(c, "lat_mean"),
                                c, converged(runs[c])))
    rep.extend(render_table(["variant", "topo", "mode"] + HDR, rows))

    # ------------------------- global regression
    rep.append("\n## Global model - one regression over ALL "
               "cores/siblings runs\n")
    rep.append("Each run enters the CONSUMER-side or PRODUCER-side fit by "
               "which side waited more (miss counters; ties fall back to "
               "N >= M): a starved side measures waiting, not service "
               "cost.  y = ns per message per consumer (or per producer); "
               "same-core and `auto` rows are excluded.\n\n"
               "    consumer:  y = a0 + s(N-1) + fM·M + T0/B + Ts(N-1)/B "
               "+ HT·f_ht + OS + V-terms + S\n"
               "    producer:  y = a0 + fM·M + T0/B + HT·f_ht + V-terms "
               "+ S\n\n"
               "f_ht = fraction of threads sharing a physical core "
               "(1 on --siblings; 2(t-P)/t clamped to [0,1] on --cores); "
               "OS = 1 only when threads exceed logical CPUs (8x8).")
    cons, prod = global_fits(runs, failed)
    for name, fit, terms in (("Consumer-side", cons, CONS_TERMS),
                             ("Producer-side", prod, PROD_TERMS)):
        rep.append(f"\n### {name} fit\n")
        if not fit:
            rep.append("Not enough classified runs for a full-rank fit.")
            continue
        betas, r2, ts, nrows = fit
        rows = [[nm, f"{b:+.2f} {unit}", f"{t:+.1f}",
                 "yes" if abs(t) > 2 else "no"]
                for (nm, unit), b, t in zip(terms, betas, ts)]
        rep.extend(render_table(["term", "estimate", "t-stat",
                                 "significant?"], rows))
        rep.append(f"\nModel fit: R² = {r2:.3f} over {nrows} runs.")
    if cons:
        b = cons[0]
        rep.append("\nWhat the consumer coefficients say:")
        rep.append(f"- Every extra producer lane costs the consumer "
                   f"{b[1]:.2f} ns/msg of scan in single mode, amortized "
                   f"to {b[1]:.2f} + {b[4]:.2f}/B with batching.")
        rep.append(f"- Per-batch fixed overhead {b[3]:.1f} ns "
                   f"(line; idx {'adds' if b[8] > 0 else 'saves'} "
                   f"{abs(b[8]):.1f} ns).")
        rep.append(f"- Full HT sharing costs {b[5]:.2f} ns/msg; "
                   f"oversubscription (8x8 only, 1.33x load - single "
                   f"source, treat as indicative) adds {b[6]:.2f} ns/msg "
                   f"on top.")
        rep.append(f"- The single-call path tax is {b[10]:.2f} ns/msg "
                   f"versus the burst path at B = 1.")
    if prod:
        b = prod[0]
        rep.append(f"- Producer side: each extra consumer lane costs the "
                   f"producer {b[1]:.2f} ns/msg of fan-out footprint; "
                   f"per-batch overhead {b[2]:.1f} ns.")
    if cons and fits:
        rep.append("\nCross-check - per-topology fits reconstructed from "
                   "the global consumer fit (mismatch is expected where "
                   "the topology is producer-bound):\n")
        rows = []
        for (var, pl, topo), (a, T, _, _, _, _) in sorted(fits.items()):
            ah, th = reconstruct(cons, var, pl, topo)
            rows.append([f"{var} {pl.lstrip('-')} {topo}",
                         f"{a:.2f}", f"{ah:.2f}",
                         f"{(ah / a - 1) * 100:+.0f}%" if a else "-",
                         f"{T:.1f}", f"{th:.1f}",
                         f"{(th / T - 1) * 100:+.0f}%" if T else "-"])
        rep.extend(render_table(["config", "a", "a^", "da",
                                 "T", "T^", "dT"], rows))

    # ------------------------- variance decomposition
    pairs_all = []
    for c, rs in runs.items():
        for r in rs:
            pairs_all.append((c, math.log(r["tput"])))
    if pairs_all:
        e_cfg = eta2(pairs_all)
        e_mode = eta2([(c[3], y) for c, y in pairs_all])
        e_topo = eta2([(c[2], y) for c, y in pairs_all])
        e_var = eta2([(c[0], y) for c, y in pairs_all])
        e_pl = eta2([(c[1], y) for c, y in pairs_all])
        rep.append("\nWhat explains the spread of aggregate throughput "
                   "(share of variance in log-throughput):\n")
        rep.extend(render_table(
            ["factor", "share"],
            [["topology (NxM)", f"{e_topo:.0%}"],
             ["mode (batch size / single / auto)", f"{e_mode:.0%}"],
             ["thread placement", f"{e_pl:.0%}"],
             ["library variant (line vs idx)", f"{e_var:.0%}"],
             ["all parameters together", f"{e_cfg:.0%}"],
             ["run-to-run noise (OS, cache luck)", f"{1 - e_cfg:.0%}"]]))

    # ------------------------- conclusions
    if overall:
        rep.append("\n## Bottom line across everything\n")
        pool = [t for t in overall if t[3]] or overall
        if len(pool) < len(overall):
            rep.append(f"Quoting only the {len(pool)} of {len(overall)} "
                       f"configurations whose aggregate converged to "
                       f"±{CI_TARGET:.0%}.\n")
        bt, _, bc, _ = max(pool, key=lambda t: t[0])
        rep.append(f"- Fastest overall: {lab(bc)} {bc[1]} - "
                   f"{bt / 1e6:.0f} M msg/s aggregate.")
        lt = min(pool, key=lambda t: t[1])
        rep.append(f"- Lowest mean latency: {lab(lt[2])} {lt[2][1]} - "
                   f"{lt[1]:.0f} ns at {lt[0] / 1e6:.0f} M msg/s.")
        allst = [(s, c) for pl in PLACEMENTS if champs.get(pl)
                 for c, s in champs[pl]["stat"].items()]
        if allst:
            ps, pc = min(allst, key=lambda t: t[0]["p99"])
            rep.append(f"- Lowest p99: {lab(pc)} {pc[1]} - "
                       f"{fmt_ns(ps['p99'])} at "
                       f"{ps['tput'] / 1e6:.0f} M msg/s.")

        def agg_of(var, pl, topo, m):
            c = (var, pl, topo, m)
            if c in runs and runs[c] and c not in failed:
                return med(c, "tput")
            return None

        # scaling snapshot on line --cores
        scal = [(t, agg_of("line", "--cores", t, "single"),
                 agg_of("line", "--cores", t, "b64"))
                for t in TOPO_FULL + TOPO_RED]
        scal = [(t, s, b) for t, s, b in scal if s or b]
        if scal:
            rep.append("\nScaling snapshot (line --cores), aggregate M/s:\n")
            rep.extend(render_table(
                ["topo", "single", "b64"],
                [[t, f"{s / 1e6:.0f}" if s else "-",
                  f"{b / 1e6:.0f}" if b else "-"] for t, s, b in scal]))
        fi = agg_of("line", "--cores", "4x1", "single")
        fo = agg_of("line", "--cores", "1x4", "single")
        if fi and fo:
            rep.append(f"\n- Fan-in vs fan-out: 4x1 does "
                       f"{fi / 1e6:.0f} M/s vs 1x4 {fo / 1e6:.0f} M/s "
                       f"in single mode ({fi / fo:.2f}x) - fan-in "
                       f"concentrates the scan on one consumer, fan-out "
                       f"spreads work over four.")
        rc = agg_of("line", "--cores", "6x6", "single")
        rs_ = agg_of("line", "--siblings", "6x6", "single")
        if rc and rs_:
            rep.append(f"- Role-pairing effect: 6x6 uses the same 12 "
                       f"logical CPUs under both labels; --cores "
                       f"{rc / 1e6:.0f} M/s vs --siblings "
                       f"{rs_ / 1e6:.0f} M/s shows what pairing consumer "
                       f"k with producer k on one core is worth.")
        if any(t == "8x8" for t, _, _ in scal):
            rep.append("- 8x8 is oversubscribed on EVERY placement of "
                       "this machine (16 threads on 12 CPUs): its rows "
                       "measure the wrap+yield regime, not distinct "
                       "cores, whatever the label says.")
    return "\n".join(rep)


def main():
    if sys.argv[1:] not in ([], ["--report-only"]):
        sys.exit(f"usage: {sys.argv[0]} [--report-only]")
    if sys.argv[1:]:
        runs, failed = load_runs()      # regenerate from the CSVs, no runs
    else:
        runs, failed = collect()
    champs = champions(runs, failed)
    text = make_report(runs, failed, champs)
    (ROOT / "bench_router_report.md").write_text(text + "\n")
    print(text)
    print_latency_summary(champs, sched_regime(runs))   # screen only
    # under sudo the outputs would end up root-owned, and the next ordinary
    # run could not rewrite them
    uid, gid = os.environ.get("SUDO_UID"), os.environ.get("SUDO_GID")
    if uid and gid:
        for f in ("bench_router_results.csv", "bench_router_threads.csv",
                  "bench_router_hist.csv", "bench_router_report.md"):
            try:
                os.chown(ROOT / f, int(uid), int(gid))
            except OSError as e:
                print(f"chown {f}: {e}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
