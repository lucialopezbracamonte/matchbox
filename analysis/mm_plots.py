"""Inventory and PnL paths for the Avellaneda-Stoikov gamma sweep."""
import csv
from collections import defaultdict

import matplotlib.pyplot as plt

BLUE, AQUA, YELLOW = "#2a78d6", "#1baf7a", "#eda100"
INK, INK2, MUTED, GRID = "#0b0b0b", "#52514e", "#898781", "#e1e0d9"

plt.rcParams.update({
    "figure.facecolor": "#fcfcfb", "axes.facecolor": "#fcfcfb",
    "axes.edgecolor": MUTED, "axes.labelcolor": INK2, "text.color": INK,
    "xtick.color": MUTED, "ytick.color": MUTED, "grid.color": GRID,
    "font.size": 10, "axes.spines.top": False, "axes.spines.right": False,
})

series = defaultdict(lambda: ([], [], []))   # gamma -> (events, inv, pnl)
with open("results/mm_sim.csv") as f:
    for row in csv.DictReader(f):
        s = series[row["gamma"]]
        s[0].append(int(row["event"]) / 1e6)
        s[1].append(int(row["inventory"]))
        s[2].append(float(row["pnl"]) / 1e3)

colors = dict(zip(sorted(series, key=float), (BLUE, AQUA, YELLOW)))

fig, (ax1, ax2) = plt.subplots(2, 1, figsize=(10, 6.5), sharex=True)
for g in sorted(series, key=float):
    ev, inv, pnl = series[g]
    ax1.plot(ev, inv, color=colors[g], linewidth=1.0,
             label=f"gamma = {float(g):g}")
    ax2.plot(ev, pnl, color=colors[g], linewidth=1.2,
             label=f"gamma = {float(g):g}")
ax1.axhline(0, color=MUTED, linewidth=0.75, linestyle="--")
ax1.set_ylabel("inventory (shares)")
ax1.set_title("Avellaneda-Stoikov gamma sweep: risk aversion buys inventory "
              "control with expected PnL", loc="left")
ax1.legend(frameon=False, fontsize=9)
ax1.grid(axis="y", linewidth=0.5)
ax2.set_ylabel("mark-to-mid PnL (thousands of ticks)")
ax2.set_xlabel("simulated events (millions)")
ax2.legend(frameon=False, fontsize=9)
ax2.grid(axis="y", linewidth=0.5)
fig.tight_layout()
fig.savefig("results/mm_sim.png", dpi=150)
print("wrote results/mm_sim.png")
