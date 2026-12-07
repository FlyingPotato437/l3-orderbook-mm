import math
import os
import sys

import numpy as np
import pytest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))

from lob_mm import _lob_core as core  # noqa: E402
from lob_mm.analytics import markout_bps, spread_capture_bps, summarize, zero_crossing  # noqa: E402
from lob_mm.ofi import OFIZScore, level_ofi, multilevel_ofi  # noqa: E402
from lob_mm.simulator import SimConfig, run_simulation  # noqa: E402
from lob_mm.strategy import (  # noqa: E402
    AvellanedaStoikovMM, MarketState, NaiveSymmetricMM, OFIAvellanedaStoikovMM, TICK)

Bid, Ask = core.Side.Bid, core.Side.Ask
ET = core.EventType
PX = 1_000_000  # $100.00
MS = 1_000_000


def ev(t, typ, oid=0, side=Bid, px=0, qty=0, new_id=0):
    return core.L3Event(ts_event=t, ts_recv=t, order_id=oid, new_order_id=new_id, price=px,
                        qty=qty, side=side, type=typ)


# ------------------------------------------------------------------ _lob_core round trip
def test_orderbook_roundtrip():
    b = core.OrderBook()
    assert b.add_order(1, Bid, PX, 300) and b.add_order(2, Ask, PX + 100, 200)
    assert not b.add_order(1, Bid, PX, 100)  # duplicate id
    assert (b.best_bid(), b.best_ask()) == (PX, PX + 100)
    assert b.mid_price_ticks() == PX + 50 and b.spread_ticks() == 100
    assert b.cancel_order(1, 100) and b.best_bid_qty() == 200
    ok, done, px = b.execute_order(2, 50)
    assert (ok, done, px) == (True, 50, PX + 100) and b.best_ask_qty() == 150
    assert b.replace_order(1, 11, 400, PX - 100)
    assert b.best_bid() == PX - 100 and b.find_order(1) is None
    assert b.find_order(11)[:3] == (PX - 100, 400, Bid)
    lv = b.l2_levels(Bid, 5)
    assert len(lv) == 1 and lv[0].total_qty == 400 and lv[0].order_count == 1
    assert b.delete_order(11) and b.best_bid() == core.NO_PRICE
    assert b.apply(ev(5, ET.Add, 7, Bid, PX, 100)) and b.order_count() == 2


def test_l3event_fields_and_feed_generator_determinism():
    e = core.L3Event(ts_event=5, order_id=9, price=123, qty=7, side=Ask, type=ET.Cancel)
    assert (e.ts_event, e.ts_recv, e.order_id, e.side, e.type) == (5, 5, 9, Ask, ET.Cancel)
    g = core.GeneratorConfig()
    g.num_events, g.seed = 3000, 7
    a, b = core.generate_synthetic_events(g), core.generate_synthetic_events(g)
    assert len(a) == 3000 and [x.order_id for x in a] == [x.order_id for x in b]
    assert all(x.ts_recv >= x.ts_event + 5000 for x in a)
    book = core.OrderBook()
    for x in a:
        book.apply(x)
    assert book.best_bid() > 0 and book.best_ask() > book.best_bid() - 10**6


def test_itch_and_mbo_file_roundtrip(tmp_path):
    g = core.GeneratorConfig()
    g.num_events = 2000
    ev_ = core.generate_synthetic_events(g)
    core.write_itch_file(ev_, g, str(tmp_path / "x.itch"))
    core.write_mbo_file(ev_, str(tmp_path / "x.mbo"))
    ref = core.OrderBook()
    for x in ev_:
        ref.apply(x)
    for parsed in (core.read_itch_events(str(tmp_path / "x.itch")),
                   core.read_mbo_events(str(tmp_path / "x.mbo"))):
        assert len(parsed) > 1000
        b = core.OrderBook()
        for x in parsed:
            b.apply(x)
        assert (b.best_bid(), b.best_ask()) == (ref.best_bid(), ref.best_ask())


# ------------------------------------------------------------------ exact FIFO queue position
def _setup_queue():
    """bid book: id1=100, id2=200 ahead of our quote; ask at PX+100."""
    sim = core.QueueSimBook()
    t = 1000
    sim.process(ev(t, ET.Add, 100, Ask, PX + 100, 1000))
    sim.process(ev(t + 1, ET.Add, 1, Bid, PX, 100))
    sim.process(ev(t + 2, ET.Add, 2, Bid, PX, 200))
    mirror = core.OrderBook()  # reference: a real strategy order inside a plain OrderBook
    mirror.add_order(100, Ask, PX + 100, 1000)
    mirror.add_order(1, Bid, PX, 100)
    mirror.add_order(2, Bid, PX, 200)
    assert sim.place(Bid, PX, 100, now=t + 3, delay_ns=0)
    # next market event (order BEHIND us) triggers our arrival first
    sim.process(ev(t + 4, ET.Add, 3, Bid, PX, 500))
    mirror.add_order(999, Bid, PX, 100, 0, True)
    mirror.add_order(3, Bid, PX, 500)
    return sim, mirror


def test_fifo_queue_position_exact():
    sim, mirror = _setup_queue()
    assert sim.queue_ahead(Bid) == 300 == mirror.queue_ahead(999)
    sim.process(ev(2000, ET.Add, 4, Bid, PX, 300))        # another order behind us
    mirror.add_order(4, Bid, PX, 300)
    assert sim.queue_ahead(Bid) == 300

    # cancel of an order BEHIND us must not move us
    sim.process(ev(2001, ET.Delete, 3, Bid, PX, 500)); mirror.delete_order(3)
    assert sim.queue_ahead(Bid) == 300 == mirror.queue_ahead(999)
    sim.process(ev(2002, ET.Cancel, 4, Bid, PX, 100)); mirror.cancel_order(4, 100)
    assert sim.queue_ahead(Bid) == 300 == mirror.queue_ahead(999)

    # cancel 100 sh of an order AHEAD of us
    sim.process(ev(2003, ET.Cancel, 1, Bid, PX, 100)); mirror.cancel_order(1, 100)
    assert sim.queue_ahead(Bid) == 200 == mirror.queue_ahead(999)

    # execute the rest of the queue ahead: ahead -> 0, no fill yet
    sim.process(ev(2004, ET.Execute, 2, Bid, PX, 200)); mirror.execute_order(2, 200)
    assert sim.queue_ahead(Bid) == 0 == mirror.queue_ahead(999)
    assert sim.drain_fills() == []

    # a 50 sh execution of an order behind us => we fill 50 of our 100
    sim.process(ev(2005, ET.Execute, 4, Bid, PX, 50))
    fills = sim.drain_fills()
    assert len(fills) == 1 and fills[0].qty == 50 and fills[0].price == PX
    assert not fills[0].through and not fills[0].cancel_in_flight
    assert sim.quote_state(Bid).rem == 50
    sim.process(ev(2006, ET.Execute, 4, Bid, PX, 50))
    assert sum(f.qty for f in sim.drain_fills()) == 50 and not sim.quote_state(Bid).live


def test_replace_ahead_reduces_queue_and_behind_does_not():
    sim, _ = _setup_queue()
    sim.process(ev(3000, ET.Replace, 1, Bid, PX + 0, 100, new_id=50))  # ahead order loses priority
    assert sim.queue_ahead(Bid) == 200
    sim.process(ev(3001, ET.Replace, 3, Bid, PX, 100, new_id=51))      # behind order replaced
    assert sim.queue_ahead(Bid) == 200


def test_trade_through_price_fills_us_in_full():
    sim, _ = _setup_queue()
    sim.process(ev(3000, ET.Add, 7, Bid, PX - 100, 100))
    sim.process(ev(3001, ET.Execute, 7, Bid, PX - 100, 100))  # sell executes BELOW our bid
    f = sim.drain_fills()
    assert len(f) == 1 and f[0].qty == 100 and f[0].through


# ------------------------------------------------------------------ cancel-in-flight pick-off
def _inflight_sim():
    sim = core.QueueSimBook()
    sim.process(ev(1000, ET.Add, 100, Ask, PX + 100, 1000))
    assert sim.place(Bid, PX, 100, now=1001, delay_ns=0)
    sim.process(ev(1002, ET.Add, 3, Bid, PX, 500))         # arrival: empty level => ahead 0
    assert sim.quote_state(Bid).live and sim.queue_ahead(Bid) == 0
    return sim


def test_cancel_in_flight_adverse_pickoff():
    latency = 2 * MS
    t = 10 * MS
    sim = _inflight_sim()
    assert sim.cancel(Bid, now=t, delay_ns=latency)
    assert sim.quote_state(Bid).cancel_pending and sim.quote_state(Bid).live
    # informed sell sweeps at t + latency/2 -> cancel has not landed yet
    sim.process(ev(t + latency // 2, ET.Execute, 3, Bid, PX, 100))
    f = sim.drain_fills()
    assert len(f) == 1 and f[0].cancel_in_flight and f[0].qty == 100


def test_cancel_after_landing_avoids_fill():
    latency = 2 * MS
    t = 10 * MS
    sim = _inflight_sim()
    sim.cancel(Bid, now=t, delay_ns=latency)
    sim.process(ev(t + latency + 1, ET.Execute, 3, Bid, PX, 100))
    assert sim.drain_fills() == [] and not sim.quote_state(Bid).live


def test_requote_keeps_old_quote_live_until_cancel_lands():
    sim = _inflight_sim()
    t = 10 * MS
    assert sim.requote(Bid, PX - 100, 100, now=t, delay_ns=MS)
    sim.process(ev(t + MS // 2, ET.Execute, 3, Bid, PX, 100))      # old quote fills in flight
    assert sim.drain_fills()[0].cancel_in_flight
    sim.process(ev(t + 2 * MS, ET.Add, 9, Bid, PX - 100, 100))      # new quote lands afterwards
    assert sim.quote_state(Bid).live and sim.quote_state(Bid).price == PX - 100


def test_post_only_rejects_marketable_quote():
    sim = core.QueueSimBook()
    sim.process(ev(1000, ET.Add, 100, Ask, PX + 100, 1000))
    sim.place(Bid, PX + 100, 100, now=1001, delay_ns=0)
    sim.process(ev(1002, ET.Add, 1, Bid, PX, 100))
    assert not sim.quote_state(Bid).live and sim.n_rejected_cross == 1


# ------------------------------------------------------------------ OFI
def test_ofi_sign_python_and_engine():
    prev_b, prev_a = [(100.0, 500.0)], [(101.0, 500.0)]
    assert multilevel_ofi(prev_b, prev_a, [(100.0, 800.0)], prev_a) == 300.0     # bid depth added
    assert multilevel_ofi(prev_b, prev_a, prev_b, [(101.0, 900.0)]) == -400.0    # ask depth added
    assert multilevel_ofi(prev_b, prev_a, prev_b, [(102.0, 500.0)]) == 500.0     # ask lifted
    assert multilevel_ofi(prev_b, prev_a, [(99.0, 500.0)], prev_a) == -500.0     # bid dropped
    assert level_ofi((100, 5), (100, 5), (101, 5), (101, 5)) == 0
    # deeper levels are down-weighted
    deep = multilevel_ofi([(100, 1), (99, 100)], [(101, 1), (102, 100)],
                          [(100, 1), (99, 200)], [(101, 1), (102, 100)], depth_decay=1.0)
    assert deep == pytest.approx(100 * math.exp(-1.0))

    sim = core.QueueSimBook()
    sim.set_ofi_params(5e6, 0.5)
    sim.process(ev(1000, ET.Add, 1, Ask, PX + 100, 500))
    sim.process(ev(1001, ET.Add, 2, Bid, PX, 500))
    base = sim.observe().ofi
    sim.process(ev(1002, ET.Add, 3, Bid, PX, 1000))   # buy-side depth
    assert sim.last_event_ofi() == 1000 and sim.observe().ofi > base
    sim.process(ev(1003, ET.Add, 4, Ask, PX + 100, 3000))
    assert sim.last_event_ofi() == -3000 and sim.observe().ofi < 0


def test_ofi_zscore_normalises():
    z = OFIZScore(alpha=0.01, warmup=50)
    rng = np.random.default_rng(0)
    for x in rng.normal(0, 100, 2000):
        z.update(x)
    assert z.update(300.0) == pytest.approx(3.0, abs=0.7)
    assert z.update(-300.0) < -2


# ------------------------------------------------------------------ strategies
def _state(**kw):
    d = dict(mid=100.005, best_bid=100.0, best_ask=100.01, inventory=0.0, sigma=0.3)
    d.update(kw)
    return MarketState(**d)


def test_avellaneda_stoikov_math_and_inventory_skew():
    s = AvellanedaStoikovMM(gamma=0.1, kappa=100.0, tau=1.0)
    st = _state()
    assert s.spread(st) == pytest.approx(0.1 * 0.09 + 20 * math.log(1.001))
    assert s.reservation(st) == st.mid
    assert s.reservation(_state(inventory=5)) == pytest.approx(st.mid - 5 * 0.1 * 0.09)
    assert s.reservation(_state(inventory=5)) < st.mid < s.reservation(_state(inventory=-5))
    wide = dict(best_bid=99.0, best_ask=101.0, mid=100.0)
    flat, long_, short = (s.quote(_state(inventory=q, **wide)) for q in (0, 8, -8))
    assert long_.bid < flat.bid and long_.ask < flat.ask      # long: lean quotes down to sell
    assert short.bid > flat.bid and short.ask > flat.ask      # short: lean quotes up to buy
    assert s.quote(_state(inventory=10)).bid is None and s.quote(_state(inventory=-10)).ask is None


def test_naive_is_symmetric_and_ofi_shifts_quotes_with_deadband():
    n = NaiveSymmetricMM(half_spread=0.03)
    q = n.quote(_state(best_bid=99.0, best_ask=101.0, mid=100.0, inventory=7, ofi_z=5))
    assert q.bid == pytest.approx(99.97) and q.ask == pytest.approx(100.03)
    o = OFIAvellanedaStoikovMM(gamma=0.1, kappa=100.0, tau=1.0, toxic_z=9, pull_z=99)
    wide = dict(best_bid=99.0, best_ask=101.0, mid=100.0)
    up, dn, flat = (o.quote(_state(ofi_z=z, **wide)) for z in (2.0, -2.0, 0.0))
    assert up.bid > flat.bid and dn.bid < flat.bid
    assert o.reservation(_state(ofi_z=2.0, **wide)) > o.reservation(_state(ofi_z=0.0, **wide))
    # sub-1.5-tick drift keeps queue priority, but toxic side retreats immediately
    assert o.keep_live(100.00, 100.01, toxic=False) and not o.keep_live(100.00, 100.01, toxic=True)
    assert not o.keep_live(100.00, 100.03, toxic=False)
    sell = OFIAvellanedaStoikovMM(toxic_z=2.0, pull_z=99.0).quote(_state(ofi_z=-3.0, best_bid=99, best_ask=101, mid=100))
    assert sell.toxic_bid and not sell.toxic_ask
    assert OFIAvellanedaStoikovMM(pull_z=3.0).quote(_state(ofi_z=-3.5)).bid is None


# ------------------------------------------------------------------ analytics
def test_markout_computation():
    mid_ts = np.array([0, 10, 20, 30], dtype=np.uint64) * MS
    mid = np.array([100.0, 100.0, 100.10, 100.20])
    ts = np.array([10 * MS, 10 * MS], dtype=np.uint64)
    side = np.array([1.0, -1.0])
    px = np.array([99.99, 100.01])       # we bought at 99.99, sold at 100.01
    mid0 = np.array([100.0, 100.0])
    cap = spread_capture_bps(side, px, mid0)
    assert cap == pytest.approx([1.0, 1.0])                         # 1 bp half-spread each
    m10 = markout_bps(ts, side, px, mid0, mid_ts, mid, 10)          # mid(t+10ms)=100.10
    assert m10[0] == pytest.approx((100.10 - 99.99) / 100 * 1e4)
    assert m10[1] == pytest.approx(-(100.10 - 100.01) / 100 * 1e4)  # sold, then price rose
    assert np.isnan(markout_bps(ts, side, px, mid0, mid_ts, mid, 1000)).all()  # beyond data
    assert zero_crossing([0, 1, 2], [2.0, 1.0, -1.0]) == pytest.approx(1.5)
    assert zero_crossing([0, 1], [1.0, 2.0]) is None


# ------------------------------------------------------------------ simulator end to end
def test_simulator_smoke_and_determinism():
    g = core.GeneratorConfig()
    g.num_events, g.seed = 60_000, 5
    g.mu, g.alpha, g.beta = 2500.0, 1500.0, 2500.0
    r1 = run_simulation(OFIAvellanedaStoikovMM(), g, SimConfig(round_trip_latency_ms=0.5, events_per_step=2))
    r2 = run_simulation(OFIAvellanedaStoikovMM(), g, SimConfig(round_trip_latency_ms=0.5, events_per_step=2))
    s1, s2 = summarize(r1), summarize(r2)
    assert s1["n_fills"] > 0 and s1["pnl_usd"] == s2["pnl_usd"] and s1["n_fills"] == s2["n_fills"]
    assert all(set(f) >= {"ts", "side", "px", "mid_at_fill", "was_cancel_in_flight"} for f in r1.fills)
    assert s1["deadband_skips"] > 0 and np.isfinite(s1["sharpe_annualised"])
    # fills respect the tick grid and 100 sh clip size
    assert all(abs(round(f["px"] / TICK) * TICK - f["px"]) < 1e-9 and f["qty"] <= 100 for f in r1.fills)
