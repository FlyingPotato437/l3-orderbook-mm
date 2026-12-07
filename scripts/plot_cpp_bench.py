"""Plot recorded benchmark results without changing their units or scope."""
import argparse
import json
from pathlib import Path

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input", type=Path, nargs="?", default=Path("results/cpp_benchmarks.json"))
    parser.add_argument("output", type=Path, nargs="?", default=Path("results/cpp_latency_benchmark.png"))
    args = parser.parse_args()
    payload = json.loads(args.input.read_text())
    modes = [payload["modes"][name] for name in ("zero_alloc", "naive")]
    names = ["OrderBook", "NaiveOrderBook"]
    colors = ["#006a72", "#be5326"]
    fig, axes = plt.subplots(1, 3, figsize=(12, 4), layout="constrained")
    for i, (mode, name, color) in enumerate(zip(modes, names, colors)):
        x = [j + (i - .5) * .33 for j in range(3)]
        bars = axes[0].bar(x, [mode["latency_ns"][p] for p in ("p50", "p99", "p99.9")],
                           width=.33, label=name, color=color)
        axes[0].bar_label(bars, fmt="%.1f", fontsize=8, padding=3)
    axes[0].set(xticks=range(3), xticklabels=["p50", "p99", "p99.9"],
                title="Batch-average latency", ylabel="ns / message")
    axes[0].legend(frameon=False, fontsize=8)
    for ax, key, divisor, title, ylabel, fmt in [
        (axes[1], "msgs_per_sec", 1e6, "Replay throughput", "Million messages / sec", "%.2f"),
        (axes[2], "allocations", 1, "Book allocation calls", "Calls", "{:,.0f}"),
    ]:
        bars = ax.bar(names, [mode[key] / divisor for mode in modes], color=colors)
        ax.bar_label(bars, fmt=fmt, padding=3, fontsize=9)
        ax.set(title=title, ylabel=ylabel)
    for ax in axes:
        ax.margins(y=.25)
        ax.spines[["top", "right"]].set_visible(False)
        ax.grid(axis="y", alpha=.18)
        ax.set_axisbelow(True)
    source = "Synthetic ITCH 5.0" if payload["synthetic"] else "Recorded feed"
    fig.suptitle(f"{source} replay · {payload['selected_events']:,} events · batch size {payload['batch_size']}",
                 fontweight="bold")
    fig.savefig(args.output, dpi=170)


if __name__ == "__main__":
    main()
