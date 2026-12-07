"""Draws the report's figures from data/ into figures/.

Usage: .venv/bin/python plot.py
Bar charts use the mean over all seeds (from summarize.py); time series show
seed 1.
"""
import csv
import os

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.lines import Line2D

from summarize import HERE, summarize

DATA = os.path.join(HERE, "data")
# One run of the sender before the velocity reset was added; see ../README.md.
PAPER_RULE = os.path.join(HERE, "paper_rule")
FIGURES = os.path.join(HERE, "figures")

# One fixed colour per algorithm in every figure.
COLOR = {
    "copa": "#257de0",
    "bbr": "#f47230",
    "bbr2": "#00b894",
    "bbr3": "#f2a600",
    "cubic": "#ee7fac",
    "copadefault": "#008a17",
    "copaguard": "#6a4ce2",
    "paperrule": "#b03a8c",
}
LABEL = {
    "copa": "Copa",
    "bbr": "BBR",
    "bbr2": "BBRv2",
    "bbr3": "BBRv3",
    "cubic": "Cubic",
    "copadefault": "Copa, default\nmode only",
    "copaguard": "Copa +\nloss guard",
    "paperrule": "Copa with the paper's\nvelocity rule",
}
MAIN = ["copa", "bbr", "bbr2", "bbr3", "cubic"]
INCUMBENTS = ["bbr", "bbr2", "bbr3", "cubic"]
TEXT, MUTED, GRID, NEUTRAL = "#191919", "#666666", "#e6e6e6", "#8a8a8a"

plt.rcParams.update({
    "font.size": 9,
    "text.color": TEXT,
    "axes.labelcolor": MUTED,
    "axes.titlesize": 10,
    "axes.titleweight": "bold",
    "axes.edgecolor": GRID,
    "axes.spines.top": False,
    "axes.spines.right": False,
    "axes.grid": True,
    "axes.grid.axis": "y",
    "axes.axisbelow": True,
    "grid.color": GRID,
    "grid.linewidth": 0.8,
    "xtick.color": MUTED,
    "ytick.color": MUTED,
    "xtick.labelcolor": MUTED,
    "ytick.labelcolor": MUTED,
    "lines.linewidth": 2,
    "lines.solid_capstyle": "round",
    "legend.frameon": False,
    "figure.dpi": 150,
    "savefig.bbox": "tight",
    "savefig.facecolor": "white",
})

SUMMARY = {(r["scenario"], r["flow"]): r for r in summarize(DATA)}


def stat(scenario, column, flow=0):
    return SUMMARY[(scenario, flow)][column]


def flow_series(scenario, flow, column, smooth=1, data=DATA):
    """(times, values) for one flow of the seed 1 run, as a rolling mean."""
    with open(os.path.join(data, scenario + "_seed1.flows.csv")) as f:
        rows = [r for r in csv.DictReader(f) if int(r["flow"]) == flow]
    times = [float(r["time_s"]) for r in rows]
    values = [float(r[column]) for r in rows]
    smoothed = [sum(values[max(0, i - smooth + 1): i + 1]) /
                len(values[max(0, i - smooth + 1): i + 1])
                for i in range(len(values))]
    return times, smoothed


def queue_series(scenario, column="queue_delay_mean_ms", data=DATA):
    with open(os.path.join(data, scenario + "_seed1.queue.csv")) as f:
        rows = list(csv.DictReader(f))
    return [float(r["time_s"]) for r in rows], [float(r[column]) for r in rows]


def bars(ax, algorithms, values, fmt="{:.1f}", width=0.5, offset=0, errors=None):
    xs = [i + offset for i in range(len(algorithms))]
    ax.bar(xs, values, width=width, color=[COLOR[a] for a in algorithms],
           yerr=errors, error_kw={"ecolor": MUTED, "elinewidth": 1, "capsize": 2})
    top = max(values) if max(values) > 0 else 1
    for i, (x, value) in enumerate(zip(xs, values)):
        tip = value + (errors[1][i] if errors else 0)
        ax.text(x, tip + 0.02 * top, fmt.format(value), ha="center",
                va="bottom", fontsize=8, color=TEXT)
    ax.set_ylim(0, top * 1.18)
    return top * 1.18


def label_axis(ax, algorithms):
    ax.set_xticks(range(len(algorithms)))
    ax.set_xticklabels([LABEL[a] for a in algorithms], fontsize=8)
    ax.tick_params(axis="x", length=0)


def save(fig, name):
    os.makedirs(FIGURES, exist_ok=True)
    fig.savefig(os.path.join(FIGURES, name))
    plt.close(fig)


def single_flow_bars():
    buffers = [("buf1", "Buffer = 1 BDP"), ("deep", "Deep buffer, 8 BDP"),
               ("shallow", "Shallow buffer, 0.1 BDP")]
    metrics = [("utilization_pct", "Link utilisation (%)", "{:.0f}"),
               ("queue_delay_mean_ms", "Mean queueing delay (ms)", "{:.1f}"),
               ("retransmit_pct", "Bytes retransmitted (%)", "{:.1f}")]
    fig, axes = plt.subplots(3, 3, figsize=(11, 7.5), sharey="row")
    for row, (column, ylabel, fmt) in enumerate(metrics):
        tops = []
        for col, (suffix, title) in enumerate(buffers):
            ax = axes[row][col]
            tops.append(bars(ax, MAIN, [stat(f"single_{a}_{suffix}", column)
                                        for a in MAIN], fmt))
            label_axis(ax, MAIN)
            if row == 0:
                ax.set_title(title)
            if col == 0:
                ax.set_ylabel(ylabel)
        # The row shares one axis, so it must fit the tallest panel's labels.
        axes[row][0].set_ylim(0, max(tops))
    fig.suptitle("One flow alone on a 10 Mbit/s, 50 ms link", fontweight="bold",
                 x=0.07, ha="left")
    save(fig, "fig1_single_flow.png")


def timeseries_grid(scenarios, name, title, with_capacity=False):
    """A column per scenario: throughput on top, queueing delay below."""
    fig, axes = plt.subplots(2, len(scenarios), figsize=(2.6 * len(scenarios), 4.6),
                             sharex=True, sharey="row")
    for col, (scenario, algorithm) in enumerate(scenarios):
        top, bottom = axes[0][col], axes[1][col]
        if with_capacity:
            times, capacity = queue_series(scenario, "capacity_mbps")
            top.plot(times, capacity, color=NEUTRAL, linewidth=1.2)
        top.plot(*flow_series(scenario, 0, "throughput_mbps", smooth=5),
                 color=COLOR[algorithm], linewidth=1.5)
        bottom.plot(*queue_series(scenario), color=COLOR[algorithm], linewidth=1)
        top.set_title(LABEL[algorithm].replace("\n", " "))
        bottom.set_xlabel("Time (s)")
    axes[0][0].set_ylabel("Throughput (Mbit/s)")
    axes[1][0].set_ylabel("Queueing delay (ms)")
    axes[0][0].set_ylim(0, 11)
    axes[1][0].set_ylim(0, None)
    if with_capacity:
        fig.legend(handles=[Line2D([], [], color=NEUTRAL, linewidth=1.2,
                                   label="link capacity"),
                            Line2D([], [], color=TEXT, linewidth=1.5,
                                   label="throughput")],
                   loc="upper right", ncol=2, fontsize=8)
    fig.suptitle(title, fontweight="bold", x=0.07, ha="left")
    save(fig, name)


def fairness():
    algorithms = ["copadefault", "copa", "bbr", "bbr2", "bbr3", "cubic"]
    fig, axes = plt.subplots(2, 3, figsize=(11, 5.6), sharex=True, sharey=True)
    for ax, algorithm in zip(axes.flat, algorithms):
        scenario = f"pair_{algorithm}"
        ax.plot(*flow_series(scenario, 0, "throughput_mbps", smooth=10),
                color=COLOR[algorithm])
        ax.plot(*flow_series(scenario, 1, "throughput_mbps", smooth=10),
                color=COLOR[algorithm], linestyle=(0, (1, 1.6)))
        ax.set_title("{}\nJain index {:.3f}".format(
            LABEL[algorithm].replace("\n", " "), stat(scenario, "jain")))
        ax.set_ylim(0, 11)
    for ax in axes[1]:
        ax.set_xlabel("Time (s)")
    for ax in axes[:, 0]:
        ax.set_ylabel("Throughput (Mbit/s)")
    axes[0][0].legend(handles=[
        Line2D([], [], color=TEXT, label="first flow"),
        Line2D([], [], color=TEXT, linestyle=(0, (1, 1.6)),
               label="second flow, joins at 10 s")], loc="upper right", fontsize=8)
    fig.subplots_adjust(hspace=0.32)  # room for the two-line panel titles
    fig.suptitle("Two flows of the same algorithm sharing a 10 Mbit/s link "
                 "(2 BDP buffer)", fontweight="bold", x=0.07, y=1.0, ha="left")
    save(fig, "fig3_fairness.png")


def versus_share():
    conditions = [("{copa}_then_{other}_buf2", 0, "Copa first, 2 BDP buffer"),
                  ("{other}_then_{copa}_buf2", 1, "Incumbent first, 2 BDP buffer"),
                  ("{copa}_then_{other}_deep", 0, "Copa first, 8 BDP buffer")]
    variants = ["copadefault", "copa"]
    fig, axes = plt.subplots(1, 3, figsize=(11, 3.6), sharey=True)
    for ax, (pattern, copa_flow, title) in zip(axes, conditions):
        for k, variant in enumerate(variants):
            names = [pattern.format(copa=variant, other=o) for o in INCUMBENTS]
            shares = [stat(n, "share_pct", copa_flow) for n in names]
            errors = [[s - stat(n, "share_min_pct", copa_flow) for s, n in zip(shares, names)],
                      [stat(n, "share_max_pct", copa_flow) - s for s, n in zip(shares, names)]]
            xs = [i + (k - 0.5) * 0.36 for i in range(len(INCUMBENTS))]
            ax.bar(xs, shares, width=0.32, color=COLOR[variant], yerr=errors,
                   error_kw={"ecolor": MUTED, "elinewidth": 1, "capsize": 2})
            for x, share, high in zip(xs, shares, errors[1]):
                ax.text(x, share + high + 1.2, f"{share:.0f}", ha="center",
                        va="bottom", fontsize=8, color=TEXT)
        ax.axhline(50, color=NEUTRAL, linewidth=1)
        ax.set_xticks(range(len(INCUMBENTS)))
        ax.set_xticklabels(["vs " + LABEL[o] for o in INCUMBENTS])
        ax.tick_params(axis="x", length=0)
        ax.set_title(title)
        ax.set_ylim(0, 62)
    axes[0].text(len(INCUMBENTS) - 0.5, 51, "equal share", ha="right",
                 va="bottom", fontsize=8, color=MUTED)
    axes[0].set_ylabel("Copa's share of throughput (%)")
    axes[0].legend(handles=[
        plt.Rectangle((0, 0), 1, 1, color=COLOR[v],
                      label=LABEL[v].replace("\n", " ")) for v in variants],
        loc="upper left", fontsize=8)
    fig.suptitle("Copa against one competing flow: what competitive mode changes",
                 fontweight="bold", x=0.07, y=1.06, ha="left")
    save(fig, "fig4_versus_share.png")


def versus_timeseries():
    variants = ["copadefault", "copa"]
    fig, axes = plt.subplots(3, 2, figsize=(10, 6.8), sharex=True, sharey="row")
    for col, variant in enumerate(variants):
        scenario = f"{variant}_then_bbr_buf2"
        axes[0][col].plot(*flow_series(scenario, 0, "throughput_mbps", smooth=10),
                          color=COLOR[variant], label=LABEL[variant].replace("\n", " "))
        axes[0][col].plot(*flow_series(scenario, 1, "throughput_mbps", smooth=10),
                          color=COLOR["bbr"], label="BBR, joins at 10 s")
        axes[0][col].legend(loc="upper right", fontsize=8)
        axes[0][col].set_title(LABEL[variant].replace("\n", " ") + " vs BBR")
        axes[1][col].plot(*queue_series(scenario), color=NEUTRAL, linewidth=1)
        axes[2][col].plot(*flow_series(scenario, 0, "copa_inverse_delta"),
                          color=COLOR[variant], linewidth=1.5)
        axes[2][col].set_xlabel("Time (s)")
    axes[0][0].set_ylabel("Throughput (Mbit/s)")
    axes[1][0].set_ylabel("Queueing delay (ms)")
    axes[2][0].set_ylabel("Copa's 1/δ")
    axes[0][0].set_ylim(0, 13.5)  # headroom for the legend
    fig.suptitle("Copa then BBR on a 10 Mbit/s link (2 BDP buffer)",
                 fontweight="bold", x=0.07, ha="left")
    save(fig, "fig5_versus_bbr.png")


def random_loss():
    rates = [("0", "single_{}_buf1"), ("0.1", "lossy_{}_1"), ("1", "lossy_{}_10"),
             ("5", "lossy_{}_50")]
    fig, ax = plt.subplots(figsize=(6.4, 3.8))
    for algorithm in MAIN:
        ax.plot(range(len(rates)),
                [stat(pattern.format(algorithm), "throughput_mbps") for _, pattern in rates],
                color=COLOR[algorithm], marker="o", markersize=6,
                markeredgecolor="white", markeredgewidth=1.5,
                label=LABEL[algorithm].replace("\n", " "))
    ax.set_xticks(range(len(rates)))
    ax.set_xticklabels([r + "%" for r, _ in rates])
    ax.set_xlabel("Packets dropped at random")
    ax.set_ylabel("Throughput (Mbit/s)")
    ax.set_ylim(0, 11)
    ax.legend(loc="lower left", fontsize=8)
    ax.set_title("Throughput on a 10 Mbit/s link with random loss", loc="left")
    save(fig, "fig6_random_loss.png")


def shallow_buffer():
    algorithms = ["copa", "copaguard", "bbr", "bbr2", "bbr3", "cubic"]
    panels = [("single_{}_shallow", "retransmit_pct", "Bytes retransmitted (%)",
               "Shallow buffer (0.1 BDP)", "{:.1f}"),
              ("single_{}_shallow", "throughput_mbps", "Throughput (Mbit/s)",
               "Shallow buffer (0.1 BDP)", "{:.1f}"),
              ("lossy_{}_50", "throughput_mbps", "Throughput (Mbit/s)",
               "5% random loss, 1 BDP buffer", "{:.1f}")]
    fig, axes = plt.subplots(1, 3, figsize=(12.5, 3.6))
    for ax, (pattern, column, ylabel, title, fmt) in zip(axes, panels):
        bars(ax, algorithms, [stat(pattern.format(a), column) for a in algorithms], fmt)
        label_axis(ax, algorithms)
        ax.set_ylabel(ylabel)
        ax.set_title(title)
    fig.suptitle("The loss guard: what it fixes and what it costs",
                 fontweight="bold", x=0.07, y=1.06, ha="left")
    save(fig, "fig8_loss_guard.png")


def shallow_timeseries():
    variants = ["copa", "copaguard"]
    fig, axes = plt.subplots(3, 2, figsize=(10, 6.8), sharex=True, sharey="row")
    for col, variant in enumerate(variants):
        scenario = f"single_{variant}_shallow"
        times, window = flow_series(scenario, 0, "cwnd_bytes")
        axes[0][col].plot(times, [w / 1460 for w in window], color=COLOR[variant],
                          linewidth=1.5)
        axes[0][col].set_title(LABEL[variant].replace("\n", " "))
        axes[1][col].plot(*queue_series(scenario), color=NEUTRAL, linewidth=1)
        axes[2][col].plot(*flow_series(scenario, 0, "copa_min_rtt_ms"),
                          color=COLOR[variant], linewidth=1.5)
        axes[2][col].set_xlabel("Time (s)")
    axes[0][0].set_ylabel("Congestion window (packets)")
    axes[1][0].set_ylabel("Queueing delay (ms)")
    axes[2][0].set_ylabel("Copa's RTTmin estimate (ms)")
    axes[2][0].set_ylim(50, 57)
    fig.suptitle("One Copa flow on a buffer of about 5 packets (0.1 BDP)",
                 fontweight="bold", x=0.07, ha="left")
    save(fig, "fig10_shallow_buffer.png")


def mode_misfire():
    variants = ["copadefault", "copa"]
    fig, axes = plt.subplots(2, 2, figsize=(10, 4.8), sharex=True, sharey="row")
    for col, variant in enumerate(variants):
        scenario = f"pair_{variant}"
        axes[0][col].plot(*queue_series(scenario), color=COLOR[variant], linewidth=1)
        axes[0][col].set_title("Two flows of " + LABEL[variant].replace("\n", " "))
        axes[1][col].plot(*flow_series(scenario, 0, "copa_inverse_delta"),
                          color=COLOR[variant], linewidth=1.5)
        axes[1][col].plot(*flow_series(scenario, 1, "copa_inverse_delta"),
                          color=COLOR[variant], linewidth=1.5, linestyle=(0, (1, 1.6)))
        axes[1][col].set_xlabel("Time (s)")
    axes[0][0].set_ylabel("Queueing delay (ms)")
    axes[1][0].set_ylabel("Each flow's 1/δ")
    axes[1][0].legend(handles=[
        Line2D([], [], color=TEXT, linewidth=1.5, label="first flow"),
        Line2D([], [], color=TEXT, linewidth=1.5, linestyle=(0, (1, 1.6)),
               label="second flow")], loc="upper left", fontsize=8)
    fig.suptitle("Two Copa flows mistaking each other for a buffer-filling flow",
                 fontweight="bold", x=0.07, ha="left")
    save(fig, "fig9_mode_misfire.png")


def velocity_reset():
    scenario = "single_copa_buf1"
    fig, axes = plt.subplots(3, 2, figsize=(10, 6.8), sharex=True, sharey="row")
    for col, (variant, data) in enumerate([("paperrule", PAPER_RULE), ("copa", DATA)]):
        times, window = flow_series(scenario, 0, "cwnd_bytes", data=data)
        axes[0][col].plot(times, [w / 1460 for w in window], color=COLOR[variant],
                          linewidth=1.5)
        axes[0][col].set_title(LABEL[variant].replace("\n", " "))
        axes[1][col].plot(*queue_series(scenario, data=data), color=NEUTRAL, linewidth=1)
        axes[2][col].plot(*flow_series(scenario, 0, "copa_inverse_delta", data=data),
                          color=COLOR[variant], linewidth=1.5)
        axes[2][col].set_xlabel("Time (s)")
    axes[0][0].set_ylabel("Congestion window (packets)")
    axes[1][0].set_ylabel("Queueing delay (ms)")
    axes[2][0].set_ylabel("Copa's 1/δ")
    fig.suptitle("One Copa flow alone (1 BDP buffer): before and after the "
                 "velocity reset", fontweight="bold", x=0.07, ha="left")
    save(fig, "fig11_velocity_reset.png")


if __name__ == "__main__":
    single_flow_bars()
    timeseries_grid([(f"single_{a}_buf1", a) for a in MAIN], "fig2_single_timeseries.png",
                    "One flow alone, 1 BDP buffer: throughput and queueing delay over time")
    fairness()
    versus_share()
    versus_timeseries()
    random_loss()
    timeseries_grid([(f"varying_{a}", a) for a in MAIN],
                    "fig7_varying_link.png",
                    "A link whose capacity changes every 10 s (1 BDP buffer)",
                    with_capacity=True)
    shallow_buffer()
    shallow_timeseries()
    mode_misfire()
    velocity_reset()
    print("wrote", sorted(os.listdir(FIGURES)))
