#!/usr/bin/env python3
"""Draw the M6 graph for the Distribution Controller (Umair Aslam, 242791).

usage: plot_experiment.py results.csv out.png

X axis: number of feeder service requests
Panel 1 (the required graph): average waiting time
Panel 2: average response time (arrival -> first served), the metric
         Round Robin is designed to improve
"""
import csv
import sys

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt

RR, SJF = "#257de0", "#f47230"     # categorical slots 1 and 2
INK, INK2, GRID = "#191919", "#666666", "#e6e6e6"


def main(src, dst):
    rows = list(csv.DictReader(open(src)))
    n = [int(r["n"]) for r in rows]
    col = lambda k: [float(r[k]) / 1000.0 for r in rows]

    panels = [("Average waiting time", "rr_wait", "sjf_wait"),
              ("Average response time (until first served)", "rr_response",
               "sjf_response")]
    plt.rcParams.update({"font.size": 10, "text.color": INK,
                         "axes.labelcolor": INK2, "xtick.color": INK2,
                         "ytick.color": INK2})
    fig, axes = plt.subplots(1, 2, figsize=(11, 4.4), sharey=True)
    for ax, (title, rk, sk) in zip(axes, panels):
        ends = {rk: col(rk)[-1], sk: col(sk)[-1]}
        close = abs(ends[rk] - ends[sk]) < 1.0
        for key, color, name in ((rk, RR, "Round Robin"), (sk, SJF, "SJF")):
            y = col(key)
            ax.plot(n, y, color=color, lw=2, marker="o", ms=5,
                    markeredgecolor="white", markeredgewidth=1.5, label=name)
            dy = (8 if key == rk else -8) if close else 0
            ax.annotate(f"{name} {y[-1]:.1f}s", (n[-1], y[-1]),
                        xytext=(6, dy), textcoords="offset points",
                        va="center", fontsize=9, color=INK)
        ax.set_title(title, loc="left", fontsize=11, color=INK)
        ax.set_xscale("log", base=2)
        ax.set_xticks(n)
        ax.set_xticklabels([str(v) for v in n])
        ax.set_xlim(n[0] * 0.8, n[-1] * 3.2)
        ax.set_xlabel("Number of feeder service requests")
        ax.grid(axis="y", color=GRID, lw=0.8)
        for s in ("top", "right", "left"):
            ax.spines[s].set_visible(False)
        ax.spines["bottom"].set_color("#bdbdbd")
        ax.tick_params(length=0)
    axes[0].set_ylabel("Time (s)")
    axes[0].legend(frameon=False, loc="upper left")
    fig.suptitle("Feeder service requests: Round Robin (500 ms quantum) vs SJF "
                 "(1 crew, 50 random workloads per point)",
                 x=0.01, ha="left", fontsize=12, color=INK)
    fig.tight_layout()
    fig.savefig(dst, dpi=150)
    print("wrote", dst)


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2])
