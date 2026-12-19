#!/usr/bin/env python3
"""Draw the M6 graph for the Generators module (Hamza, 242812).

usage: plot_experiment.py results.csv out.png

X axis: number of generator start requests
Y axis: average waiting time (ms)
Three panels share one y axis: all requests, critical (priority 1)
requests, and lowest-priority (priority 5) requests.
"""
import csv
import sys

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt

FCFS = "#257de0"      # categorical slot 1
PRIO = "#f47230"      # categorical slot 2
INK, INK2, GRID = "#191919", "#666666", "#e6e6e6"


def main(src, dst):
    rows = list(csv.DictReader(open(src)))
    n = [int(r["n"]) for r in rows]
    col = lambda k: [float(r[k]) / 1000.0 for r in rows]   # ms -> s for ticks

    panels = [
        ("All requests", "fcfs_wait", "prio_wait"),
        ("Critical requests (priority 1)", "fcfs_wait_critical", "prio_wait_critical"),
        ("Lowest priority (priority 5)", "fcfs_wait_low", "prio_wait_low"),
    ]
    plt.rcParams.update({"font.size": 10, "text.color": INK,
                         "axes.labelcolor": INK2, "xtick.color": INK2,
                         "ytick.color": INK2})
    fig, axes = plt.subplots(1, 3, figsize=(13, 4.4), sharey=True)
    for ax, (title, fk, pk) in zip(axes, panels):
        ends = {fk: col(fk)[-1], pk: col(pk)[-1]}
        close = abs(ends[fk] - ends[pk]) < 2.5        # labels would collide
        for key, color, name in ((fk, FCFS, "FCFS"), (pk, PRIO, "Priority")):
            y = col(key)
            dy = 0
            if close:
                dy = 8 if key == fk else -8
            ax.plot(n, y, color=color, lw=2, marker="o", ms=5,
                    markeredgecolor="white", markeredgewidth=1.5, label=name)
            ax.annotate(f"{name} {y[-1]:.1f}s", (n[-1], y[-1]),
                        xytext=(6, dy), textcoords="offset points",
                        va="center", fontsize=9, color=INK)
        ax.set_title(title, loc="left", fontsize=11, color=INK)
        ax.set_xscale("log", base=2)
        ax.set_xticks(n)
        ax.set_xticklabels([str(v) for v in n])
        ax.set_xlim(n[0] * 0.8, n[-1] * 2.6)
        ax.set_xlabel("Number of generator start requests")
        ax.grid(axis="y", color=GRID, lw=0.8)
        for s in ("top", "right", "left"):
            ax.spines[s].set_visible(False)
        ax.spines["bottom"].set_color("#bdbdbd")
        ax.tick_params(length=0)
    axes[0].set_ylabel("Average waiting time (s)")
    axes[0].legend(frameon=False, loc="upper left")
    fig.suptitle("Generator start requests: FCFS vs non-preemptive Priority "
                 "(2 start slots, 50 random workloads per point)",
                 x=0.01, ha="left", fontsize=12, color=INK)
    fig.tight_layout()
    fig.savefig(dst, dpi=150)
    print("wrote", dst)


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2])
