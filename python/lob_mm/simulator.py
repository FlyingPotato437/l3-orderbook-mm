"""Event-driven MM simulator over the C++ exact-FIFO QueueSimBook.

Clocks: the strategy observes the book at `ts_recv` of the last event it has seen (so market-data
wire lag ts_recv - ts_event is explicit). An action sent at t_obs reaches the matching engine at
t_obs + decision_latency + round_trip/2. A cancel in flight leaves the old quote live in the queue,
so it can still be filled (adverse pick-off) until the cancel lands.
"""
from __future__ import annotations

import math
from dataclasses import dataclass, field
from typing import Dict, List, Optional, Sequence

import numpy as np

from . import _lob_core as core
from .ofi import OFIZScore
from .strategy import BaseMM, MarketState, TICK

LOT = 100
PX_PER_TICK = 100           # lob price units per $0.01 tick
USD = 1e-4                  # lob price unit -> dollars
HORIZONS_MS = (10, 100, 500, 1000, 5000, 10000)
LATENCIES_MS = (0.0, 0.5, 2.0, 10.0, 50.0)


@dataclass
class SimConfig:
    round_trip_latency_ms: float = 0.0
    decision_latency_us: float = 0.0
    events_per_step: int = 4
    ofi_tau_ms: float = 1.0
    ofi_depth_decay: float = 0.5
    ofi_z_alpha: float = 0.002
    sigma_halflife_s: float = 3.0
    sigma_init: float = 0.3


@dataclass
class SimResult:
    strategy: str
    latency_ms: float
    fills: List[dict] = field(default_factory=list)
    equity_t: np.ndarray = None
    equity: np.ndarray = None
    stats: Dict[str, float] = field(default_factory=dict)
    mid_ts: np.ndarray = None
    mid: np.ndarray = None


def _to_px(price_usd: float) -> int:
    return int(round(price_usd / TICK)) * PX_PER_TICK


def run_simulation(strategy: BaseMM, gen_cfg: "core.GeneratorConfig", cfg: SimConfig,
                   events: Optional[Sequence] = None) -> SimResult:
    eng = core.QueueSimBook()
    eng.set_ofi_params(cfg.ofi_tau_ms * 1e6, cfg.ofi_depth_decay)
    if events is not None:
        eng.load_events(list(events))
    else:
        eng.load_generated(gen_cfg)

    delay = int(cfg.decision_latency_us * 1e3 + cfg.round_trip_latency_ms * 1e6 / 2.0)
    z = OFIZScore(alpha=cfg.ofi_z_alpha)
    inv = 0.0           # shares
    cash = 0.0
    fills: List[dict] = []
    eq_t: List[float] = []
    eq: List[float] = []
    sigma2 = cfg.sigma_init ** 2
    last_mid, last_t = None, None
    skips = 0
    requotes = 0
    n_dec = 0
    qty_sz = strategy.size_lots * LOT
    sides = (core.Side.Bid, core.Side.Ask)
    t0 = None

    while eng.advance(cfg.events_per_step):
        o = eng.observe()
        if o.best_bid == 0 or o.best_ask == 0:
            continue
        t = o.t_obs
        if t0 is None:
            t0 = t
        mid = o.mid * USD
        for f in eng.drain_fills():
            sgn = 1.0 if f.side == core.Side.Bid else -1.0
            px = f.price * USD
            inv += sgn * f.qty
            cash -= sgn * px * f.qty
            fills.append(dict(ts=f.ts, arrive_ts=f.arrive_ts, side=sgn, px=px, qty=f.qty,
                              mid_at_fill=f.mid_pre * USD, was_cancel_in_flight=bool(f.cancel_in_flight),
                              through=bool(f.through), ahead0=f.ahead0))
        # EWMA volatility ($/sqrt(s)) from the observed mid
        if last_mid is not None and t > last_t:
            dt = (t - last_t) * 1e-9
            a = 1.0 - math.exp(-dt / cfg.sigma_halflife_s * math.log(2))
            sigma2 += a * ((mid - last_mid) ** 2 / dt - sigma2)
        last_mid, last_t = mid, t
        zf = z.update(o.ofi)
        eq_t.append((t - t0) * 1e-9)
        eq.append(cash + inv * mid)
        n_dec += 1

        qb, qa = eng.quote_state(sides[0]), eng.quote_state(sides[1])
        st = MarketState(mid=mid, best_bid=o.best_bid * USD, best_ask=o.best_ask * USD,
                         inventory=inv / LOT, sigma=math.sqrt(max(sigma2, 1e-12)), ofi_z=zf,
                         live_bid=qb.price * USD if qb.live else None,
                         live_ask=qa.price * USD if qa.live else None)
        qt = strategy.quote(st)
        for side, qs, tgt, toxic in ((sides[0], qb, qt.bid, qt.toxic_bid), (sides[1], qa, qt.ask, qt.toxic_ask)):
            if qs.busy:
                continue
            if tgt is None:
                if qs.live:
                    eng.cancel(side, t, delay)
                continue
            tpx = _to_px(tgt)
            if not qs.live:
                eng.place(side, tpx, qty_sz, t, delay)
            elif tpx != qs.price:
                if strategy.keep_live(qs.price * USD, tgt, toxic):
                    skips += 1
                else:
                    eng.requote(side, tpx, qty_sz, t, delay)
                    requotes += 1

    fills.extend(dict(ts=f.ts, arrive_ts=f.arrive_ts, side=1.0 if f.side == core.Side.Bid else -1.0,
                      px=f.price * USD, qty=f.qty, mid_at_fill=f.mid_pre * USD,
                      was_cancel_in_flight=bool(f.cancel_in_flight), through=bool(f.through),
                      ahead0=f.ahead0) for f in eng.drain_fills())
    mts, mmid = eng.mid_series()
    res = SimResult(strategy=strategy.name, latency_ms=cfg.round_trip_latency_ms, fills=fills,
                    equity_t=np.asarray(eq_t), equity=np.asarray(eq),
                    mid_ts=np.asarray(mts), mid=np.asarray(mmid) * USD)
    res.stats = dict(n_decisions=n_dec, n_placed=eng.n_placed, n_arrived=eng.n_arrived,
                     n_cancel_sent=eng.n_cancel_sent, n_rejected_cross=eng.n_rejected_cross,
                     deadband_skips=skips, requotes=requotes, final_inventory_shares=inv,
                     final_cash=cash, final_mid=last_mid if last_mid else 0.0)
    return res
