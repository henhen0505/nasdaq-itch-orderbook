#!/usr/bin/env python3
"""Analysis for the throughput-at-scale runs (bench_pipeline --scale).

Method and decision rule: bench/results/scale_preregistration.md. Stdlib only.

    python -I bench/scale_analysis.py bench/results/wsl_inv1.csv bench/results/wsl_inv2.csv ...
    python -I bench/scale_analysis.py --pilot bench/results/wsl_pilot.csv bench/results/wsl_inv*.csv
    python -I bench/scale_analysis.py --selftest
"""

import argparse
import csv
import math
import os
import random
import sys
from collections import defaultdict

REQUIRED_INVOCATIONS = 3
MIN_SPEEDUP = 1.05
SAMPLE_BYTES = 274_452_074
# Independent Python scan of the sample (bench/results/scan_itch.py): book messages per cell.
SCAN_BOOK_MSGS = {
    "fixed5": 46_842,
    "top:5": 679_853,
    "top:25": 2_104_301,
    "top:100": 3_841_204,
    "top:256": 4_625_514,
    "all": 6_680_804,
}


class AnalysisError(Exception):
    pass


# ---- Student t quantiles (no scipy) ----

def _betacf(a, b, x):
    tiny = 1e-300
    qab, qap, qam = a + b, a + 1.0, a - 1.0
    c = 1.0
    d = 1.0 - qab * x / qap
    d = 1.0 / (d if abs(d) > tiny else tiny)
    h = d
    for m in range(1, 500):
        m2 = 2 * m
        aa = m * (b - m) * x / ((qam + m2) * (a + m2))
        d = 1.0 + aa * d
        d = 1.0 / (d if abs(d) > tiny else tiny)
        c = 1.0 + aa / c
        c = c if abs(c) > tiny else tiny
        h *= d * c
        aa = -(a + m) * (qab + m) * x / ((a + m2) * (qap + m2))
        d = 1.0 + aa * d
        d = 1.0 / (d if abs(d) > tiny else tiny)
        c = 1.0 + aa / c
        c = c if abs(c) > tiny else tiny
        delta = d * c
        h *= delta
        if abs(delta - 1.0) < 1e-15:
            return h
    raise AnalysisError("incomplete beta did not converge")


def _betainc(a, b, x):
    if x <= 0.0:
        return 0.0
    if x >= 1.0:
        return 1.0
    lbeta = math.lgamma(a + b) - math.lgamma(a) - math.lgamma(b)
    front = math.exp(lbeta + a * math.log(x) + b * math.log(1.0 - x))
    if x < (a + 1.0) / (a + b + 2.0):
        return front * _betacf(a, b, x) / a
    return 1.0 - front * _betacf(b, a, 1.0 - x) / b


def t_cdf(t, df):
    x = df / (df + t * t)
    p = 0.5 * _betainc(df / 2.0, 0.5, x)
    return 1.0 - p if t > 0 else p


def t_quantile(p, df):
    """Quantile of Student t with df degrees of freedom, p in (0.5, 1)."""
    if not 0.5 < p < 1.0 or df < 1:
        raise AnalysisError("t_quantile: need 0.5 < p < 1 and df >= 1")
    lo, hi = 0.0, 1.0
    while t_cdf(hi, df) < p:
        hi *= 2.0
        if hi > 1e9:
            raise AnalysisError("t_quantile: bracket failed")
    for _ in range(200):
        mid = 0.5 * (lo + hi)
        if t_cdf(mid, df) < p:
            lo = mid
        else:
            hi = mid
    return 0.5 * (lo + hi)


# ---- statistics on paired log ratios ----

def mean(xs):
    return sum(xs) / len(xs)


def sample_sd(xs):
    m = mean(xs)
    return math.sqrt(sum((x - m) ** 2 for x in xs) / (len(xs) - 1))


def median(xs):
    s = sorted(xs)
    n = len(s)
    return s[n // 2] if n % 2 else 0.5 * (s[n // 2 - 1] + s[n // 2])


def lag1_autocorr(ds):
    if len(ds) < 3:
        return None
    m = mean(ds)
    den = sum((x - m) ** 2 for x in ds)
    if den == 0.0:
        return None
    return sum((ds[i] - m) * (ds[i + 1] - m) for i in range(len(ds) - 1)) / den


def sign_flip_p(ds):
    """Exact two-sided p: share of all 2^n sign patterns with |sum| >= |observed sum|."""
    n = len(ds)
    if n > 22:
        raise AnalysisError("sign-flip enumeration limited to n <= 22 (got %d)" % n)
    sums = [0.0]
    for x in ds:
        sums = [s + x for s in sums] + [s - x for s in sums]
    obs = abs(sum(ds))
    tol = 1e-12 * max(1.0, obs)
    return sum(1 for s in sums if abs(s) >= obs - tol) / len(sums)


def mean_ci(ds):
    """Geometric-mean ratio exp(mean d) and its t 95% CI."""
    n = len(ds)
    if n < 2:
        raise AnalysisError("need at least 2 pairs per invocation")
    m, sd = mean(ds), sample_sd(ds)
    half = t_quantile(0.975, n - 1) * sd / math.sqrt(n)
    return math.exp(m), math.exp(m - half), math.exp(m + half)


def summarize_invocation(ds):
    gm, lo, hi = mean_ci(ds)
    return {
        "n": len(ds),
        "gm": gm,
        "lo": lo,
        "hi": hi,
        "p": sign_flip_p(ds),
        "median_d": median(ds),
        "ac1": lag1_autocorr(ds),
    }


def decide(per_inv, pooled_ds):
    """Pre-registered decision rule. Returns (verdict, pooled stats dict)."""
    gm, lo, hi = mean_ci(pooled_ds)
    n = len(pooled_ds)
    sd = sample_sd(pooled_ds)
    mde = math.exp((t_quantile(0.975, n - 1) + t_quantile(0.80, n - 1)) * sd / math.sqrt(n))
    pooled = {"n": n, "gm": gm, "lo": lo, "hi": hi, "mde": mde, "clu_lo": None, "clu_hi": None}
    # Descriptive, not part of the rule: invocations as clusters, t over the
    # invocation mean d (df = invocations - 1). The pooled CI above treats all
    # pairs as independent and is too narrow when invocation means drift.
    if len(per_inv) >= 2:
        ms = [math.log(s["gm"]) for s in per_inv]
        cm, csd = mean(ms), sample_sd(ms)
        chalf = t_quantile(0.975, len(ms) - 1) * csd / math.sqrt(len(ms))
        pooled["clu_lo"], pooled["clu_hi"] = math.exp(cm - chalf), math.exp(cm + chalf)
    if len(per_inv) != REQUIRED_INVOCATIONS:
        return "insufficient invocations (need exactly %d, have %d)" % (REQUIRED_INVOCATIONS, len(per_inv)), pooled
    if (all(s["lo"] > 1.0 for s in per_inv) and gm >= MIN_SPEEDUP and all(s["median_d"] > 0 for s in per_inv)):
        return "spsc faster", pooled
    if (all(s["hi"] < 1.0 for s in per_inv) and gm <= 1.0 / MIN_SPEEDUP and all(s["median_d"] < 0 for s in per_inv)):
        return "single faster", pooled
    return "no measurable difference", pooled


# ---- CSV loading ----

INT_FIELDS = ("n_symbols", "block", "order_in_block", "is_warmup", "retained", "book_msgs", "books", "truncated",
              "minflt", "majflt", "nvcsw", "nivcsw", "maxrss_kb", "max_occupancy", "empty_polls", "full_spins",
              "pool_capacity", "pool_growth", "flatmap_growth", "pmr_overflow")
FLOAT_FIELDS = ("seconds", "cpu_user_s", "cpu_sys_s")


def load_rows(paths):
    rows = []
    for path in paths:
        with open(path, newline="") as f:
            for rec in csv.DictReader(f):
                try:
                    for k in INT_FIELDS:
                        rec[k] = int(rec[k])
                    for k in FLOAT_FIELDS:
                        rec[k] = float(rec[k])
                except (KeyError, ValueError) as e:
                    raise AnalysisError("%s: bad row %r (%s)" % (path, rec, e))
                if not rec["seconds"] > 0.0:
                    raise AnalysisError("%s: non-positive seconds in row %r" % (path, rec))
                rows.append(rec)
    return rows


def cell_key(r):
    return (r["platform"], r["manager"], r["tickers"])


def check_scan(rows, sample_ok):
    if not sample_ok:
        return
    for r in rows:
        want = SCAN_BOOK_MSGS.get(r["tickers"])
        if want is not None and r["book_msgs"] != want:
            raise AnalysisError("book_msgs %d != scan value %d for tickers=%s (invocation %s)" %
                                (r["book_msgs"], want, r["tickers"], r["invocation"]))


PILOT_VARIANTS = ("parse_only", "book_only", "fn_probe")


def analyse(rows, pilot_rows=(), sample_ok=False):
    # Pilot variants may sit in any file; they never enter the single-vs-spsc statistics.
    all_rows = list(rows) + list(pilot_rows)
    check_scan(all_rows, sample_ok)
    pilot_rows = [r for r in all_rows if r["variant"] in PILOT_VARIANTS]
    timed = [r for r in all_rows if r["is_warmup"] == 0 and r["variant"] not in PILOT_VARIANTS]
    by_cell = defaultdict(list)
    for r in timed:
        by_cell[cell_key(r)].append(r)

    pilot_by_cell = defaultdict(list)
    for r in pilot_rows:
        if r["is_warmup"] == 0:
            pilot_by_cell[cell_key(r)].append(r)

    results = []
    for key in sorted(by_cell):
        recs = by_cell[key]
        retained = {r["retained"] for r in recs if r["variant"] in ("single", "spsc", "mutex")}
        if len(retained) != 1:
            raise AnalysisError("cell %s: retained differs across runs: %s" % (key, sorted(retained)))
        series = defaultdict(dict)  # invocation -> variant -> block -> row
        for r in recs:
            slot = series[r["invocation"]].setdefault(r["variant"], {})
            if r["block"] in slot:
                raise AnalysisError("cell %s: duplicate (invocation %s, %s, block %d)" %
                                    (key, r["invocation"], r["variant"], r["block"]))
            slot[r["block"]] = r
        per_inv, pooled_ds, inv_ids = [], [], []
        for inv in sorted(series):
            s, t = series[inv].get("single", {}), series[inv].get("spsc", {})
            if not s or not t or set(s) != set(t):
                raise AnalysisError("cell %s invocation %s: single/spsc blocks missing or unpaired" % (key, inv))
            blocks = sorted(s)
            ds = [math.log(s[b]["seconds"] / t[b]["seconds"]) for b in blocks]
            per_inv.append(summarize_invocation(ds))
            pooled_ds.extend(ds)
            inv_ids.append(inv)
        verdict, pooled = decide(per_inv, pooled_ds)

        singles = [r for r in recs if r["variant"] == "single"]
        spscs = [r for r in recs if r["variant"] == "spsc"]
        fs, ft = median([r["minflt"] for r in singles]), median([r["minflt"] for r in spscs])
        confounded = abs(fs - ft) > 0.2 * max(fs, ft, 1) and abs(fs - ft) > 1000
        med = lambda rs, k: median([r[k] for r in rs])
        res = {
            "key": key,
            "n_symbols": recs[0]["n_symbols"],
            "invocations": inv_ids,
            "per_inv": per_inv,
            "pooled": pooled,
            "verdict": verdict,
            "confounded": confounded,
            "minflt": (fs, ft),
            "S": med(singles, "seconds"),
            "T": med(spscs, "seconds"),
            "cpu_S": median([r["cpu_user_s"] + r["cpu_sys_s"] for r in singles]),
            "cpu_T": median([r["cpu_user_s"] + r["cpu_sys_s"] for r in spscs]),
            "mutex": [r["seconds"] for r in recs if r["variant"] == "mutex"],
        }
        prow = pilot_by_cell.get(key, [])
        if prow:
            pv = {v: median([r["seconds"] for r in prow if r["variant"] == v]) for v in
                  {r["variant"] for r in prow}}
            res["pilot"] = pv
        results.append(res)
    return results


def fmt_ci(gm, lo, hi):
    return "%.3f [%.3f, %.3f]" % (gm, lo, hi)


def render(results):
    out = []
    out.append("| platform | manager | tickers | N | pooled geo-mean S/T [iid 95% CI] | invocation-level 95% CI | "
               "n pairs | pooled-t MDE | verdict | flags |")
    out.append("|---|---|---|---|---|---|---|---|---|---|")
    for r in results:
        p = r["pooled"]
        flags = "CONFOUNDED (minflt single %d vs spsc %d)" % r["minflt"] if r["confounded"] else ""
        clu = "-" if p["clu_lo"] is None else "[%.3f, %.3f]" % (p["clu_lo"], p["clu_hi"])
        out.append("| %s | %s | %s | %d | %s | %s | %d | %.3f | %s | %s |" %
                   (r["key"][0], r["key"][1], r["key"][2], r["n_symbols"], fmt_ci(p["gm"], p["lo"], p["hi"]),
                    clu, p["n"], p["mde"], r["verdict"], flags))
    out.append("")
    out.append("Per invocation (S/T geo-mean [t 95% CI], exact sign-flip p, median d, lag-1 autocorr of d):")
    out.append("")
    out.append("| platform | manager | tickers | invocation | n | S/T [95% CI] | p | median d | ac1 |")
    out.append("|---|---|---|---|---|---|---|---|---|")
    for r in results:
        for inv, s in zip(r["invocations"], r["per_inv"]):
            ac = "n/a" if s["ac1"] is None else "%.2f" % s["ac1"]
            out.append("| %s | %s | %s | %s | %d | %s | %.4f | %+.4f | %s |" %
                       (r["key"][0], r["key"][1], r["key"][2], inv, s["n"], fmt_ci(s["gm"], s["lo"], s["hi"]),
                        s["p"], s["median_d"], ac))
    out.append("")
    out.append("Median wall and CPU seconds (all timed runs; spsc uses two threads, so CPU > wall is expected):")
    out.append("")
    out.append("| platform | manager | tickers | S wall | T wall | S cpu | T cpu | mutex wall (descriptive) |")
    out.append("|---|---|---|---|---|---|---|---|")
    for r in results:
        mx = "%.4f" % median(r["mutex"]) if r["mutex"] else "-"
        out.append("| %s | %s | %s | %.4f | %.4f | %.4f | %.4f | %s |" %
                   (r["key"][0], r["key"][1], r["key"][2], r["S"], r["T"], r["cpu_S"], r["cpu_T"], mx))
    pil = [r for r in results if "pilot" in r]
    if pil:
        out.append("")
        out.append("Pilot decomposition (median seconds). Ceiling is S/max(P,B): APPROXIMATE, not an upper bound.")
        out.append("")
        out.append("| platform | manager | tickers | P parse | B book | S single | S/max(P,B) | S-(P+B) | F(N) probe | F/S |")
        out.append("|---|---|---|---|---|---|---|---|---|---|")
        for r in pil:
            pv = r["pilot"]
            P, B, S = pv.get("parse_only"), pv.get("book_only"), r["S"]
            if P is None or B is None:
                continue
            F = pv.get("fn_probe")
            out.append("| %s | %s | %s | %.4f | %.4f | %.4f | %.3f | %+.4f | %s | %s |" %
                       (r["key"][0], r["key"][1], r["key"][2], P, B, S, S / max(P, B), S - (P + B),
                        "%.4f" % F if F is not None else "-", "%.4f" % (F / S) if F is not None else "-"))
    return "\n".join(out)


# ---- selftest ----

def _synthetic_rows(ratio, seed, invocations=3, blocks=10, sigma=0.01):
    rng = random.Random(seed)
    rows = []
    for inv in range(1, invocations + 1):
        for b in range(1, blocks + 1):
            base = 1.0 * math.exp(rng.gauss(0.0, sigma))
            for variant, secs in (("spsc", base), ("single", base * ratio * math.exp(rng.gauss(0.0, sigma)))):
                row = dict.fromkeys(INT_FIELDS, 0)
                row.update(invocation=str(inv), platform="wsl", manager="std", tickers="top:5", variant=variant,
                           block=b, order_in_block=1, is_warmup=0, seconds=secs, retained=100, book_msgs=1,
                           cpu_user_s=secs, cpu_sys_s=0.0, minflt=100, n_symbols=5)
                rows.append(row)
    return rows


def selftest():
    # t quantiles against known table values
    for df, want in ((1, 12.706205), (9, 2.262157), (19, 2.093024), (29, 2.045230)):
        got = t_quantile(0.975, df)
        assert abs(got - want) < 1e-5, ("t_quantile", df, got, want)
    assert abs(t_quantile(0.80, 9) - 0.883404) < 1e-5

    # exact sign-flip: all-positive d over 10 pairs -> 2/1024
    p = sign_flip_p([0.05 + 0.001 * i for i in range(10)])
    assert abs(p - 2 / 1024) < 1e-12, p

    for ratio, want in ((1.10, "spsc faster"), (1.00, "no measurable difference"), (0.90, "single faster")):
        res = analyse(_synthetic_rows(ratio, seed=7))
        assert len(res) == 1
        got = res[0]["verdict"]
        assert got == want, (ratio, got, want, res[0]["pooled"])
        if want == "spsc faster":
            assert abs(res[0]["pooled"]["gm"] - 1.10) < 0.02, res[0]["pooled"]
        pooled = res[0]["pooled"]
        assert pooled["clu_lo"] <= pooled["gm"] <= pooled["clu_hi"], pooled

    # invocation-level CI against a hand computation: invocation mean d = 0.0, 0.1, 0.2
    per_inv = [{"gm": math.exp(x), "lo": 0.0, "hi": 0.0, "median_d": x} for x in (0.0, 0.1, 0.2)]
    _, pooled = decide(per_inv, [0.0, 0.1, 0.2, 0.0, 0.1, 0.2])
    half = 4.302653 * 0.1 / math.sqrt(3)  # t(0.975, 2) * sd / sqrt(3)
    assert abs(pooled["clu_lo"] - math.exp(0.1 - half)) < 1e-6, pooled
    assert abs(pooled["clu_hi"] - math.exp(0.1 + half)) < 1e-6, pooled

    # two invocations only -> no claim
    rows = [r for r in _synthetic_rows(1.10, seed=7) if r["invocation"] != "3"]
    assert analyse(rows)[0]["verdict"].startswith("insufficient invocations")

    # fault confound flag
    rows = _synthetic_rows(1.10, seed=7)
    for r in rows:
        if r["variant"] == "spsc":
            r["minflt"] = 50_000
    assert analyse(rows)[0]["confounded"]

    # scan cross-check fails loudly
    rows = _synthetic_rows(1.0, seed=7)
    rows[0]["tickers"] = "top:5"
    try:
        analyse(rows, sample_ok=True)
    except AnalysisError:
        pass
    else:
        raise AssertionError("scan mismatch not detected")
    print("selftest passed")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("csv", nargs="*", help="per-invocation CSVs written by bench_pipeline --scale")
    ap.add_argument("--pilot", action="append", default=[], help="pilot CSV (parse_only/book_only/fn_probe rows)")
    ap.add_argument("--sample", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "data",
                                                       "itch_sample_12302019_100mb.bin"))
    ap.add_argument("--selftest", action="store_true")
    args = ap.parse_args()
    if args.selftest:
        selftest()
        return 0
    if not args.csv:
        ap.error("no CSV files given")
    sample_ok = os.path.exists(args.sample) and os.path.getsize(args.sample) == SAMPLE_BYTES
    if not sample_ok:
        print("note: sample file not found or different size; scan cross-check of book_msgs skipped",
              file=sys.stderr)
    try:
        results = analyse(load_rows(args.csv), load_rows(args.pilot), sample_ok)
    except AnalysisError as e:
        print("ERROR: %s" % e, file=sys.stderr)
        return 2
    print(render(results))
    return 0


if __name__ == "__main__":
    sys.exit(main())
