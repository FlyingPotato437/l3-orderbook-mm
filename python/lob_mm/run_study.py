"""Market-making study: strategy comparison, adverse-selection markout curves, latency-decay ablation.

    PYTHONPATH=python python -m lob_mm.run_study [--events 300000] [--seeds 8] [--out results]
"""
from __future__ import annotations

import argparse
import json
import os
import time
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path
from typing import Dict, List

import numpy as np

from . import _lob_core as core
from .analytics import result_markouts, summarize, zero_crossing
from .simulator import HORIZONS_MS, LATENCIES_MS, SimConfig, run_simulation
from .strategy import AvellanedaStoikovMM, NaiveSymmetricMM, OFIAvellanedaStoikovMM

STRATS = {"naive": NaiveSymmetricMM, "as": AvellanedaStoikovMM, "ofi_as": OFIAvellanedaStoikovMM}
LABELS = {"naive": "Naive symmetric", "as": "Avellaneda-Stoikov", "ofi_as": "OFI + AS (queue-aware)"}


def feed_config(seed: int, n_events: int) -> "core.GeneratorConfig":
    """Synthetic feed: Hawkes arrivals ~6k ev/s, informed jumps (3-12 ticks) with stale-quote sweeps
    of up to 10 executions, ~50us mean wire lag (+5us floor) between ts_event and ts_recv."""
    g = core.GeneratorConfig()
    g.seed, g.num_events = seed, n_events
    g.mu, g.alpha, g.beta = 2500.0, 1500.0, 2500.0
    g.jump_prob, g.jump_min_ticks, g.jump_max_ticks, g.sweep_max_events = 0.005, 3, 12, 10
    g.wire_latency_mean_ns = 50_000.0
    return g


def _job(args):
    strat, lat, seed, n_events = args
    res = run_simulation(STRATS[strat](), feed_config(seed, n_events),
                         SimConfig(round_trip_latency_ms=lat, events_per_step=2))
    mo = result_markouts(res)
    s = summarize(res)
    s["seed"] = seed
    s["n_events"] = n_events
    s["fills_cancel_in_flight"] = int(sum(f["was_cancel_in_flight"] for f in res.fills))
    s["fills_through"] = int(sum(f["through"] for f in res.fills))
    return strat, lat, seed, s, {k: v[np.isfinite(v)].tolist() for k, v in mo.items()}


def _agg_runs(runs: List[dict], mo_pool: Dict[str, List[float]]) -> dict:
    def ms(key):
        v = np.array([r[key] for r in runs], dtype=float)
        return {"mean": float(v.mean()), "std": float(v.std(ddof=1)) if len(v) > 1 else 0.0,
                "per_seed": v.tolist()}
    out = {k: ms(k) for k in ("pnl_usd", "sharpe_annualised", "sharpe_per_sqrt_s", "n_fills",
                              "inventory_rms_lots", "fill_rate_per_s", "frac_cancel_in_flight",
                              "frac_through_pickoff", "mean_queue_ahead_at_arrival_sh",
                              "fills_cancel_in_flight", "requotes", "deadband_skips")}
    sc = np.array(mo_pool["0"])
    out["spread_capture_bps"] = float(sc.mean()) if len(sc) else None
    out["markout_bps"] = {}
    out["adverse_selection_bps"] = {}   # markout(h) - spread capture  (<0 = adverse selection)
    out["markout_sem_bps"] = {}
    for h in HORIZONS_MS:
        v = np.array(mo_pool[str(h)])
        out["markout_bps"][str(h)] = float(v.mean()) if len(v) else None
        out["markout_sem_bps"][str(h)] = float(v.std(ddof=1) / np.sqrt(len(v))) if len(v) > 1 else None
        out["adverse_selection_bps"][str(h)] = float(v.mean() - sc.mean()) if len(v) and len(sc) else None
    out["n_fills_pooled"] = int(len(sc))
    return out


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--events", type=int, default=300_000)
    ap.add_argument("--seeds", type=int, default=8)
    ap.add_argument("--out", default=None)
    ap.add_argument("--workers", type=int, default=min(8, os.cpu_count() or 2))
    a = ap.parse_args()
    root = Path(__file__).resolve().parents[2]
    out_dir = Path(a.out) if a.out else root / "results"
    out_dir.mkdir(parents=True, exist_ok=True)

    seeds = [101 + 17 * i for i in range(a.seeds)]
    jobs = [(s, lat, sd, a.events) for s in STRATS for lat in LATENCIES_MS for sd in seeds]
    t0 = time.time()
    with ProcessPoolExecutor(max_workers=a.workers) as ex:
        results = list(ex.map(_job, jobs))
    print(f"ran {len(jobs)} simulations in {time.time() - t0:.1f}s")

    grid: Dict[str, Dict[str, dict]] = {s: {} for s in STRATS}
    for strat in STRATS:
        for lat in LATENCIES_MS:
            runs, pool = [], {k: [] for k in ["0"] + [str(h) for h in HORIZONS_MS]}
            for st, l, sd, s, mo in results:
                if st == strat and l == lat:
                    runs.append(s)
                    for k in pool:
                        pool[k].extend(mo[k])
            grid[strat][str(lat)] = _agg_runs(runs, pool)

    lats = list(LATENCIES_MS)
    def series(strat, key):
        return [grid[strat][str(l)][key]["mean"] for l in lats]
    edge = [o - b for o, b in zip(series("ofi_as", "pnl_usd"), series("as", "pnl_usd"))]
    edge_vs_naive = [o - b for o, b in zip(series("ofi_as", "pnl_usd"), series("naive", "pnl_usd"))]
    mo100 = [grid["ofi_as"][str(l)]["markout_bps"]["100"] for l in lats]
    cross = {
        "ofi_pnl_zero_crossing_ms": zero_crossing(lats, series("ofi_as", "pnl_usd")),
        "ofi_minus_as_pnl_edge_zero_crossing_ms": zero_crossing(lats, edge),
        "ofi_minus_naive_pnl_edge_zero_crossing_ms": zero_crossing(lats, edge_vs_naive),
        "ofi_markout_100ms_zero_crossing_ms": zero_crossing(lats, mo100),
        "ofi_minus_as_pnl_edge_usd_by_latency": dict(zip(map(str, lats), edge)),
        "ofi_minus_naive_pnl_edge_usd_by_latency": dict(zip(map(str, lats), edge_vs_naive)),
        "method": "linear interpolation between tested latencies of the first >0 -> <=0 sign change",
    }

    payload = {
        "config": {
            "events_per_run": a.events, "seeds": seeds, "latencies_ms": lats,
            "horizons_ms": list(HORIZONS_MS), "feed": {
                k: getattr(feed_config(0, 0), k) for k in (
                    "mu", "alpha", "beta", "jump_prob", "jump_min_ticks", "jump_max_ticks",
                    "sweep_max_events", "stub_prob", "wire_latency_mean_ns", "tick", "start_price")},
            "latency_model": "action reaches exchange at ts_recv(last seen event) + round_trip/2; "
                             "cancel-in-flight quotes stay live and fillable",
            "sharpe": "1s PnL buckets; annualised with sqrt(6.5*3600*252)",
            "strategies": {k: LABELS[k] for k in STRATS},
        },
        "results": grid,
        "latency_crossover": cross,
        "wall_clock_s": time.time() - t0,
    }
    (out_dir / "mm_study_results.json").write_text(json.dumps(payload, indent=2))
    _plots(grid, lats, cross, out_dir)
    _print_summary(grid, lats, cross)


def _plots(grid, lats, cross, out_dir: Path) -> None:
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    col = {"naive": "#c0504d", "as": "#4f81bd", "ofi_as": "#2e8b57"}
    plt.rcParams.update({"font.size": 10, "axes.spines.top": False, "axes.spines.right": False,
                         "axes.grid": True, "grid.alpha": 0.25})
    hs = [0] + list(HORIZONS_MS)
    xs = np.arange(len(hs))
    xl = ["0\n(capture)"] + [f"{h/1000:g}s" if h >= 1000 else f"{h}ms" for h in HORIZONS_MS]

    fig, ax = plt.subplots(1, 3, figsize=(17, 4.8))
    for lat_i, lat in enumerate((0.0, 2.0)):
        a = ax[lat_i]
        for s in STRATS:
            g = grid[s][str(lat)]
            y = [g["spread_capture_bps"]] + [g["markout_bps"][str(h)] for h in HORIZONS_MS]
            e = [0.0] + [g["markout_sem_bps"][str(h)] or 0.0 for h in HORIZONS_MS]
            a.errorbar(xs, y, yerr=np.array(e) * 1.96, marker="o", color=col[s], label=LABELS[s], capsize=3)
        a.axhline(0, color="k", lw=0.8)
        a.set_xticks(xs); a.set_xticklabels(xl)
        a.set_title(f"Signed markout vs fill mid — {lat:g} ms round trip")
        a.set_xlabel("horizon after fill"); a.set_ylabel("markout (bps, + = good for us)")
        a.legend(fontsize=8)
    a = ax[2]
    w = 0.26
    dec = ["100", "1000", "10000"]
    names = ["spread\ncapture (0ms)", "adv. sel.\n+100ms", "adv. sel.\n+1s", "adv. sel.\n+10s"]
    for i, s in enumerate(STRATS):
        g = grid[s]["0.0"]
        y = [g["spread_capture_bps"]] + [g["adverse_selection_bps"][h] for h in dec]
        a.bar(np.arange(4) + (i - 1) * w, y, w, color=col[s], label=LABELS[s])
    a.axhline(0, color="k", lw=0.8)
    a.set_xticks(range(4)); a.set_xticklabels(names)
    a.set_title("0 ms: spread capture minus adverse-selection decay"); a.set_ylabel("bps")
    a.legend(fontsize=8)
    fig.tight_layout(); fig.savefig(out_dir / "markout_curves.png", dpi=160); plt.close(fig)

    li = np.arange(len(lats))
    fig, ax = plt.subplots(1, 4, figsize=(20, 4.6))
    panels = [("pnl_usd", "Total PnL ($)"), ("sharpe_annualised", "Sharpe (annualised, 1s buckets)"),
              ("inventory_rms_lots", "Inventory RMS (lots)")]
    for a, (k, t) in zip(ax[:3], panels):
        for s in STRATS:
            m = np.array([grid[s][str(l)][k]["mean"] for l in lats])
            sd = np.array([grid[s][str(l)][k]["std"] for l in lats])
            a.errorbar(li, m, yerr=sd, marker="o", color=col[s], label=LABELS[s], capsize=3)
        a.axhline(0, color="k", lw=0.8)
        a.set_xticks(li); a.set_xticklabels([f"{l:g}" for l in lats])
        a.set_xlabel("round-trip latency (ms)"); a.set_title(t)
    ax[0].legend(fontsize=8)
    c = cross["ofi_minus_as_pnl_edge_zero_crossing_ms"]
    c2 = cross["ofi_pnl_zero_crossing_ms"]
    a = ax[3]
    edge = [cross["ofi_minus_as_pnl_edge_usd_by_latency"][str(l)] for l in lats]
    a.bar(li, edge, color=["#2e8b57" if e > 0 else "#c0504d" for e in edge])
    a.axhline(0, color="k", lw=0.8)
    a.set_xticks(li); a.set_xticklabels([f"{l:g}" for l in lats])
    a.set_xlabel("round-trip latency (ms)")
    ttl = "OFI alpha: PnL(OFI+AS) - PnL(AS), $"
    if c is not None:
        ttl += f"\nedge crosses zero at ~{c:.2f} ms"
    elif c2 is not None:
        ttl += f"\nOFI PnL crosses zero at ~{c2:.2f} ms"
    a.set_title(ttl)
    fig.suptitle("Latency-decay ablation: queue-aware OFI alpha vs round-trip latency", y=1.02)
    fig.tight_layout(); fig.savefig(out_dir / "latency_decay_ablation.png", dpi=160, bbox_inches="tight")
    plt.close(fig)


def _print_summary(grid, lats, cross) -> None:
    print(f"{'strategy':8s} {'lat':>5s} {'fills':>6s} {'pnl$':>9s} {'sharpe':>8s} {'invrms':>7s} "
          f"{'cap':>5s} {'+100ms':>7s} {'+1s':>6s} {'+10s':>6s} {'AS100':>6s} {'AS1s':>6s} {'AS10s':>6s}")
    for s in STRATS:
        for l in lats:
            g = grid[s][str(l)]
            mo, adv = g["markout_bps"], g["adverse_selection_bps"]
            f = lambda v: "   n/a" if v is None else f"{v:6.2f}"
            print(f"{s:8s} {l:5.1f} {g['n_fills']['mean']:6.0f} {g['pnl_usd']['mean']:9.1f} "
                  f"{g['sharpe_annualised']['mean']:8.0f} {g['inventory_rms_lots']['mean']:7.1f} "
                  f"{g['spread_capture_bps']:5.2f} {f(mo['100'])} {f(mo['1000'])} {f(mo['10000'])} "
                  f"{f(adv['100'])} {f(adv['1000'])} {f(adv['10000'])}")
    print({k: v for k, v in cross.items() if "crossing" in k})


if __name__ == "__main__":
    main()
