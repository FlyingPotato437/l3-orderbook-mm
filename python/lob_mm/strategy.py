"""Quoting strategies. Prices in dollars; inventory in lots (100 sh)."""
from __future__ import annotations

import math
from dataclasses import dataclass
from typing import Optional

TICK = 0.01


@dataclass
class MarketState:
    mid: float
    best_bid: float
    best_ask: float
    inventory: float          # lots
    sigma: float              # $/sqrt(s)
    ofi_z: float = 0.0
    tau: float = 1.0          # seconds (infinite-horizon AS: constant)
    live_bid: Optional[float] = None
    live_ask: Optional[float] = None


@dataclass
class Quotes:
    bid: Optional[float]
    ask: Optional[float]
    toxic_bid: bool = False   # bid side under toxic flow => bypass queue-preservation deadband
    toxic_ask: bool = False


def _round_tick(p: float) -> float:
    return math.floor(p / TICK + 0.5) * TICK


class BaseMM:
    name = "base"

    def __init__(self, size_lots: int = 1, q_max: float = 10.0, min_half_spread: float = 0.0):
        self.size_lots, self.q_max, self.min_half_spread = size_lots, q_max, min_half_spread

    # subclasses supply reservation price + total spread
    def reservation(self, s: MarketState) -> float:
        return s.mid

    def spread(self, s: MarketState) -> float:
        raise NotImplementedError

    def _widen(self, s: MarketState):
        return 0.0, 0.0, False, False  # extra bid offset, extra ask offset, toxic flags

    def quote(self, s: MarketState) -> Quotes:
        r = self.reservation(s)
        half = max(self.spread(s) / 2.0, self.min_half_spread)
        wb, wa, tb, ta = self._widen(s)
        bid = _round_tick(r - half - wb)
        ask = _round_tick(r + half + wa)
        bid = min(bid, s.best_ask - TICK)         # post-only safe
        ask = max(ask, s.best_bid + TICK)
        if bid >= ask:                            # degenerate after clamps
            bid, ask = _round_tick(s.mid - TICK / 2), _round_tick(s.mid + TICK / 2)
        return Quotes(
            None if (s.inventory >= self.q_max) else round(bid, 2),
            None if (s.inventory <= -self.q_max) else round(ask, 2), tb, ta)

    def keep_live(self, live_px: float, target_px: float, toxic: bool) -> bool:
        """True => leave the resting quote alone (keeps queue priority)."""
        return abs(live_px - target_px) < TICK / 2


class NaiveSymmetricMM(BaseMM):
    """Quotes mid +/- fixed half spread; no inventory skew, no signal."""
    name = "naive"

    def __init__(self, half_spread: float = TICK / 2, size_lots: int = 1, q_max: float = 40.0):
        super().__init__(size_lots, q_max)
        self.half_spread = half_spread

    def spread(self, s: MarketState) -> float:
        return 2 * self.half_spread


class AvellanedaStoikovMM(BaseMM):
    """r = m - q*gamma*sigma^2*tau ;  delta = gamma*sigma^2*tau + (2/gamma) ln(1 + gamma/kappa)."""
    name = "as"

    def __init__(self, gamma: float = 0.1, kappa: float = 300.0, size_lots: int = 1,
                 q_max: float = 10.0, sigma_floor: float = 0.02, tau: float = 0.25):
        super().__init__(size_lots, q_max)
        self.gamma, self.kappa, self.sigma_floor, self.tau = gamma, kappa, sigma_floor, tau

    def reservation(self, s: MarketState) -> float:
        sg = max(s.sigma, self.sigma_floor)
        return s.mid - s.inventory * self.gamma * sg * sg * self.tau

    def spread(self, s: MarketState) -> float:
        sg = max(s.sigma, self.sigma_floor)
        return self.gamma * sg * sg * self.tau + (2.0 / self.gamma) * math.log1p(self.gamma / self.kappa)


class OFIAvellanedaStoikovMM(AvellanedaStoikovMM):
    """AS + beta*OFI_z reservation shift, queue-preservation deadband, asymmetric toxic-flow widening."""
    name = "ofi_as"

    def __init__(self, gamma: float = 0.1, kappa: float = 300.0, beta: float = 0.02,
                 max_shift: float = 3 * TICK, toxic_z: float = 2.5, widen_per_z: float = 0.004,
                 pull_z: float = 3.0, deadband: float = 1.5 * TICK, **kw):
        super().__init__(gamma=gamma, kappa=kappa, **kw)
        self.beta, self.max_shift = beta, max_shift
        self.toxic_z, self.widen_per_z, self.pull_z, self.deadband = toxic_z, widen_per_z, pull_z, deadband

    def reservation(self, s: MarketState) -> float:
        shift = max(-self.max_shift, min(self.max_shift, self.beta * s.ofi_z))
        return super().reservation(s) + shift

    def _widen(self, s: MarketState):
        z = s.ofi_z
        wb = wa = 0.0
        tb = ta = False
        if z <= -self.toxic_z:      # selling pressure: bids are about to be hit by informed flow
            wb, tb = self.widen_per_z * (-z - self.toxic_z + 1.0), True
        elif z >= self.toxic_z:     # buying pressure: asks are toxic
            wa, ta = self.widen_per_z * (z - self.toxic_z + 1.0), True
        return wb, wa, tb, ta

    def quote(self, s: MarketState) -> Quotes:
        q = super().quote(s)
        if s.ofi_z <= -self.pull_z:
            q.bid = None
        elif s.ofi_z >= self.pull_z:
            q.ask = None
        return q

    def keep_live(self, live_px: float, target_px: float, toxic: bool) -> bool:
        if toxic:
            return abs(live_px - target_px) < TICK / 2
        return abs(live_px - target_px) < self.deadband
