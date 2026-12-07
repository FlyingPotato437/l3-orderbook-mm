"""Multi-level Cont-Kukanov-Stoikov order flow imbalance + EWMA z-score normalisation.

The C++ QueueSimBook computes the same quantity per event on the hot path; this module is the
reference implementation (used by tests and for offline analysis) and owns the z-scoring.
"""
from __future__ import annotations

import math
from typing import Sequence, Tuple

Level = Tuple[float, float]  # (price, qty)


def level_ofi(prev_bid: Level, bid: Level, prev_ask: Level, ask: Level) -> float:
    """CKS order-flow-imbalance contribution of one book level for one update (>0 = buy pressure)."""
    pb0, qb0 = prev_bid
    pb1, qb1 = bid
    pa0, qa0 = prev_ask
    pa1, qa1 = ask
    e_bid = (qb1 if pb1 >= pb0 else 0.0) - (qb0 if pb1 <= pb0 else 0.0)
    e_ask = (qa1 if pa1 <= pa0 else 0.0) - (qa0 if pa1 >= pa0 else 0.0)
    return e_bid - e_ask


def multilevel_ofi(prev_bids: Sequence[Level], prev_asks: Sequence[Level],
                   bids: Sequence[Level], asks: Sequence[Level],
                   depth: int = 5, depth_decay: float = 0.5) -> float:
    """OFI_k summed over the top `depth` levels with weight exp(-depth_decay * k). Missing level = (0|inf, 0)."""
    inf = float("inf")

    def get(levels: Sequence[Level], k: int, empty_px: float) -> Level:
        return levels[k] if k < len(levels) else (empty_px, 0.0)

    total = 0.0
    for k in range(depth):
        total += math.exp(-depth_decay * k) * level_ofi(
            get(prev_bids, k, 0.0), get(bids, k, 0.0),
            get(prev_asks, k, inf), get(asks, k, inf))
    return total


class OFIZScore:
    """EWMA mean/variance z-score of a streaming signal. `update(x)` returns the z of x BEFORE absorbing it."""

    def __init__(self, alpha: float = 0.001, warmup: int = 200, clip: float = 6.0):
        self.alpha, self.warmup, self.clip = alpha, warmup, clip
        self.mean = 0.0
        self.var = 0.0
        self.n = 0

    def update(self, x: float) -> float:
        z = 0.0
        if self.n >= self.warmup and self.var > 1e-12:
            z = (x - self.mean) / math.sqrt(self.var)
            z = max(-self.clip, min(self.clip, z))
        a = self.alpha if self.n >= self.warmup else 1.0 / (self.n + 1)
        d = x - self.mean
        self.mean += a * d
        self.var = (1 - a) * (self.var + a * d * d)
        self.n += 1
        return z
