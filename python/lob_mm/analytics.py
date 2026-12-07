"""Markouts, Sharpe, inventory stats and latency-crossover analytics."""
from __future__ import annotations

import math
from typing import Dict, Sequence

import numpy as np

from .simulator import HORIZONS_MS, SimResult


def markout_bps(fill_ts: np.ndarray, side: np.ndarray, px: np.ndarray, mid_ref: np.ndarray,
                mid_ts: np.ndarray, mid: np.ndarray, horizon_ms: float) -> np.ndarray:
    """Signed markout in bps: side*(mid(t+h) - px)/mid_ref. NaN where t+h is past the data."""
    out = np.full(len(fill_ts), np.nan)
    if len(fill_ts) == 0:
        return out
    tq = fill_ts.astype(np.float64) + horizon_ms * 1e6
    idx = np.searchsorted(mid_ts, tq.astype(np.uint64), side="right") - 1
    ok = (tq <= mid_ts[-1]) & (idx >= 0)
    out[ok] = side[ok] * (mid[idx[ok]] - px[ok]) / mid_ref[ok] * 1e4
    return out


def spread_capture_bps(side: np.ndarray, px: np.ndarray, mid_at_fill: np.ndarray) -> np.ndarray:
    return side * (mid_at_fill - px) / mid_at_fill * 1e4


def fill_arrays(res: SimResult):
    f = res.fills
    return (np.array([x["ts"] for x in f], dtype=np.uint64), np.array([x["side"] for x in f]),
            np.array([x["px"] for x in f]), np.array([x["mid_at_fill"] for x in f]),
            np.array([x["qty"] for x in f], dtype=float))


def result_markouts(res: SimResult, horizons_ms: Sequence[float] = HORIZONS_MS) -> Dict[str, np.ndarray]:
    ts, side, px, mid0, _ = fill_arrays(res)
    d = {"0": spread_capture_bps(side, px, mid0)} if len(ts) else {"0": np.array([])}
    for h in horizons_ms:
        d[str(h)] = markout_bps(ts, side, px, mid0, res.mid_ts, res.mid, h)
    return d


def sharpe(equity_t: np.ndarray, equity: np.ndarray, bucket_s: float = 1.0,
           periods_per_year: float = 6.5 * 3600 * 252) -> Dict[str, float]:
    if len(equity_t) < 3:
        return {"sharpe_per_sqrt_s": 0.0, "sharpe_annualised": 0.0}
    edges = np.arange(0.0, equity_t[-1] + bucket_s, bucket_s)
    idx = np.searchsorted(equity_t, edges, side="right") - 1
    eq = equity[np.clip(idx, 0, len(equity) - 1)]
    d = np.diff(eq)
    sd = d.std(ddof=1) if len(d) > 2 else 0.0
    s = float(d.mean() / sd) if sd > 0 else 0.0
    return {"sharpe_per_sqrt_s": s / math.sqrt(bucket_s),
            "sharpe_annualised": s * math.sqrt(periods_per_year / bucket_s)}


def summarize(res: SimResult, horizons_ms: Sequence[float] = HORIZONS_MS) -> Dict[str, object]:
    ts, side, px, mid0, qty = fill_arrays(res)
    mo = result_markouts(res, horizons_ms)
    n = len(ts)
    dur = float(res.equity_t[-1]) if len(res.equity_t) else 0.0
    inv = np.zeros(0)
    if n:
        inv = np.cumsum(side * qty)
    out = {
        "strategy": res.strategy, "latency_ms": res.latency_ms, "n_fills": int(n),
        "duration_s": dur,
        "pnl_usd": float(res.equity[-1]) if len(res.equity) else 0.0,
        "spread_capture_bps": float(np.nanmean(mo["0"])) if n else 0.0,
        "markout_bps": {h: (float(np.nanmean(mo[h])) if n and np.isfinite(mo[h]).any() else None)
                        for h in mo if h != "0"},
        "fill_rate_per_s": n / dur if dur else 0.0,
        "fill_rate_per_arrived_quote": n / max(1, res.stats["n_arrived"]),
        "frac_cancel_in_flight": float(np.mean([x["was_cancel_in_flight"] for x in res.fills])) if n else 0.0,
        "frac_through_pickoff": float(np.mean([x["through"] for x in res.fills])) if n else 0.0,
        "mean_queue_ahead_at_arrival_sh": float(np.mean([x["ahead0"] for x in res.fills])) if n else 0.0,
        "inventory_rms_lots": float(np.sqrt(np.mean((inv / 100.0) ** 2))) if n else 0.0,
        "final_inventory_lots": res.stats["final_inventory_shares"] / 100.0,
    }
    out.update(sharpe(res.equity_t, res.equity))
    out.update({k: float(v) for k, v in res.stats.items() if k in
                ("n_placed", "n_arrived", "n_cancel_sent", "n_rejected_cross", "deadband_skips", "requotes")})
    return out


def zero_crossing(xs: Sequence[float], ys: Sequence[float]):
    """First x where y crosses from >0 to <=0 (linear interpolation), else None."""
    for i in range(1, len(xs)):
        if ys[i - 1] > 0 >= ys[i]:
            return float(xs[i - 1] + (xs[i] - xs[i - 1]) * ys[i - 1] / (ys[i - 1] - ys[i]))
    return None
