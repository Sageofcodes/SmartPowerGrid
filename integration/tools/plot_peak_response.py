#!/usr/bin/env python3
"""Extra-feature graph: response disabled vs enabled (group, B19).

X: simulated demand level (MW) = demand scale x nominal 1110 MW
Panel 1: overload duration (s) in the measurement window
Panel 2: average unserved + curtailed load (MW)
"""
import csv
import sys

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

NOMINAL_MW = 1110.0
OFF, ON = "#257de0", "#f47230"
INK, INK2, GRID = "#191919", "#666666", "#e6e6e6"

rows = list(csv.DictReader(open(sys.argv[1])))
def series(resp, key):
    pts = [(float(r["scale"]) * NOMINAL_MW, float(r[key])) for r in rows if r["response"] == resp]
    pts.sort()
    return [p[0] for p in pts], [p[1] for p in pts]

plt.rcParams.update({"font.size": 10, "text.color": INK, "axes.labelcolor": INK2,
                     "xtick.color": INK2, "ytick.color": INK2})
fig, axes = plt.subplots(1, 2, figsize=(11.5, 4.4))
panels = [("Overload duration (demand > generation)", "overload_s", "Seconds in 20 s window"),
          ("Unserved + curtailed load", "avg_unserved_mw", "Average MW")]
for ax, (title, key, ylab) in zip(axes, panels):
    for resp, color, name in (("off", OFF, "Response disabled"), ("on", ON, "Response enabled")):
        x, y = series(resp, key)
        ax.plot(x, y, color=color, lw=2, marker="o", ms=5, markeredgecolor="white",
                markeredgewidth=1.5, label=name)
        ax.annotate(f"{y[-1]:.0f}", (x[-1], y[-1]), xytext=(6, 0), textcoords="offset points",
                    va="center", fontsize=9, color=INK)
    ax.axvline(1150, color="#bdbdbd", lw=1, ls="--")
    ax.text(1152, ax.get_ylim()[1] * 0.04, "base generation 1150 MW", fontsize=8,
            color=INK2, va="bottom")
    ax.set_title(title, loc="left", fontsize=11, color=INK)
    ax.set_xlabel("Simulated demand level (MW)")
    ax.set_ylabel(ylab)
    ax.grid(axis="y", color=GRID, lw=0.8)
    for s in ("top", "right", "left"):
        ax.spines[s].set_visible(False)
    ax.spines["bottom"].set_color("#bdbdbd")
    ax.tick_params(length=0)
axes[0].legend(frameon=False, loc="center right")
fig.suptitle("Automatic Peak-Demand Response: measured on the running system "
             "(one 20 s run per point)", x=0.01, ha="left", fontsize=12, color=INK)
fig.tight_layout()
fig.savefig(sys.argv[2], dpi=150)
print("wrote", sys.argv[2])
