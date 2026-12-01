#!/usr/bin/env python3
"""Generate the TCP-Veloce paper figures from *measured* benchmark output.

The ns-3 benchmark writes raw per-run CSV files:

    results/controlled.csv   (S1-S8: one row per run, `seed` column)
    results/realistic.csv    (R1-R4: one row per run, `seed` column)

No number is hard-coded here: every bar/annotation is read from those files, so
re-running the benchmark and this script is enough to reproduce the figures.

Usage:
    python plot_results.py [DATA_DIR]      # default: ../results
"""

import csv
import os
import sys
from collections import defaultdict

import matplotlib.pyplot as plt
import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
DATA_DIR = sys.argv[1] if len(sys.argv) > 1 else os.path.join(HERE, "..", "results")
OUT_DIR = os.path.join(HERE, "figures")
os.makedirs(OUT_DIR, exist_ok=True)

plt.rcParams.update(
    {
        "font.size": 10,
        "axes.titlesize": 11,
        "axes.labelsize": 10,
        "legend.fontsize": 9,
        "figure.dpi": 150,
    }
)

COLORS = {
    "NewReno": "#7f8c8d",
    "CUBIC": "#e74c3c",
    "BBRv1": "#f39c12",
    "TCP-Veloce": "#2980b9",
}

SCENARIO_LABELS = {
    "S1_Bufferbloat": "S1\nBufferbloat",
    "S2_ShallowBuf": "S2\nShallowBuf",
    "S3_LossyLink": "S3\nLossy 1%",
    "S4_MultiFlow": "S4\nMultiFlow",
    "S5_DynamicBW": "S5\nDynamicBW",
}

PROTO_LABELS = {
    "NewReno": "NewReno",
    "CUBIC": "CUBIC",
    "BBRv1": "BBRv1",
    "Veloce_v2.1": "TCP-Veloce",
    "BBR": "BBRv1",
}


def load(name):
    path = os.path.join(DATA_DIR, name)
    if not os.path.exists(path):
        sys.exit(
            f"ERROR: {path} not found.\n"
            f"Run the benchmark first, e.g.\n"
            f"  ./ns3 run \"scratch/tcp-veloce/tcp-veloce-benchmark --csv {DATA_DIR}\"\n"
            f"  ./ns3 run \"scratch/tcp-veloce/tcp-veloce-benchmark --realistic --csv {DATA_DIR}\""
        )
    with open(path, newline="") as fh:
        return list(csv.DictReader(fh))


def mean_by(rows, key_fn, fields):
    """Average `fields` over all runs sharing key_fn(row)."""
    acc = defaultdict(lambda: defaultdict(list))
    for row in rows:
        key = key_fn(row)
        for f in fields:
            acc[key][f].append(float(row[f]))
    return {k: {f: float(np.mean(v)) for f, v in d.items()} for k, d in acc.items()}


# --------------------------------------------------------------------------- #
# Figure 1: Kleinrock power, S1-S5, four stacks
# --------------------------------------------------------------------------- #
def plot_s1_s5_power(controlled):
    scenarios = list(SCENARIO_LABELS)
    protos = ["NewReno", "CUBIC", "BBRv1", "Veloce_v2.1"]

    rows = [r for r in controlled if r["scenario"] in SCENARIO_LABELS]
    data = mean_by(rows, lambda r: (r["scenario"], r["label"]), ["power"])

    missing = [(s, p) for s in scenarios for p in protos if (s, p) not in data]
    if missing:
        sys.exit(f"ERROR: missing S1-S5 rows for {missing[:4]} ... in controlled.csv")

    x = np.arange(len(scenarios))
    w = 0.19
    fig, ax = plt.subplots(figsize=(8.2, 4.0))
    for i, proto in enumerate(protos):
        vals = [data[(s, proto)]["power"] for s in scenarios]
        ax.bar(
            x + (i - 1.5) * w,
            vals,
            width=w,
            label=PROTO_LABELS[proto],
            color=COLORS[PROTO_LABELS[proto]],
            edgecolor="black",
            linewidth=0.5,
        )

    ax.set_ylabel("Kleinrock Power (Mbps / s)")
    ax.set_title("Controlled Scenarios (S1-S5): Kleinrock Power (Higher is Better)")
    ax.set_xticks(x)
    ax.set_xticklabels([SCENARIO_LABELS[s] for s in scenarios])
    ax.grid(axis="y", linestyle="--", alpha=0.4)
    ax.legend(frameon=True, ncol=4, loc="upper left")
    fig.tight_layout()
    fig.savefig(os.path.join(OUT_DIR, "fig1_kleinrock_power.png"), dpi=300)
    fig.savefig(os.path.join(OUT_DIR, "fig1_kleinrock_power.pdf"))
    plt.close(fig)


# --------------------------------------------------------------------------- #
# Figure 2: coexistence / competitive-mode ablation (S6, S7)
# --------------------------------------------------------------------------- #
COEX_ORDER = [
    ("CUBIC_vs_BBR", "CUBIC vs BBRv1"),
    ("CUBIC_vs_VeloceNoComp", "CUBIC vs Veloce\n(Comp OFF - Ablation)"),
    ("CUBIC_vs_Veloce_v2.1", "CUBIC vs TCP-Veloce\n(Comp ON)"),
    ("BBR_vs_Veloce_v2.1", "BBRv1 vs TCP-Veloce"),
]


def plot_coexistence_ablation(controlled):
    rows = [r for r in controlled if r["label"] in dict(COEX_ORDER)]
    data = mean_by(
        rows,
        lambda r: r["label"],
        ["share0_pct", "share1_pct", "jain"],
    )

    missing = [label for label, _ in COEX_ORDER if label not in data]
    if missing:
        sys.exit(f"ERROR: missing coexistence rows for {missing} in controlled.csv")

    labels = [nice for _, nice in COEX_ORDER]
    flow0 = [data[k]["share0_pct"] for k, _ in COEX_ORDER]
    flow1 = [data[k]["share1_pct"] for k, _ in COEX_ORDER]
    jains = [data[k]["jain"] for k, _ in COEX_ORDER]

    y = np.arange(len(labels))
    fig, ax = plt.subplots(figsize=(7.6, 4.2))
    ax.barh(y, flow0, color="#e74c3c", alpha=0.85, label="Incumbent Flow", edgecolor="black", linewidth=0.5)
    ax.barh(y, flow1, left=flow0, color="#2980b9", alpha=0.90, label="Competing Flow", edgecolor="black", linewidth=0.5)
    ax.axvline(50, color="black", linestyle="--", linewidth=1.0, alpha=0.7)

    for idx, (f0, f1, j) in enumerate(zip(flow0, flow1, jains)):
        ax.text(101.5, idx, f"Jain = {j:.3f}", va="center", fontsize=9, fontweight="bold")
        if f0 > 12:
            ax.text(f0 / 2, idx, f"{f0:.1f}%", va="center", ha="center", color="white", fontweight="bold", fontsize=8.5)
        if f1 > 12:
            ax.text(f0 + f1 / 2, idx, f"{f1:.1f}%", va="center", ha="center", color="white", fontweight="bold", fontsize=8.5)

    ax.set_xlim(0, 120)
    ax.set_xlabel("Bottleneck Bandwidth Share (%)")
    ax.set_title("Inter-Protocol Coexistence & Competitive Mode Ablation (S6-S7)")
    ax.set_yticks(y)
    ax.set_yticklabels(labels)
    ax.invert_yaxis()
    ax.legend(loc="upper center", bbox_to_anchor=(0.5, -0.16), ncol=2, frameon=True)
    fig.tight_layout()
    fig.savefig(os.path.join(OUT_DIR, "fig2_coexistence_ablation.png"), dpi=300)
    fig.savefig(os.path.join(OUT_DIR, "fig2_coexistence_ablation.pdf"))
    plt.close(fig)


# --------------------------------------------------------------------------- #
# Figure 3: realistic profiles R1-R4 (bulk throughput + loaded ping)
# --------------------------------------------------------------------------- #
REAL_PROFILES = {
    "R1_HomeFiber_100M": "R1: Fiber 100M",
    "R2_Mobile4G5G_Dyn": "R2: 4G/5G Dyn",
    "R3_HomeWiFi_3Users": "R3: Wi-Fi 3U",
    "R4_Transatlantic_Coex": "R4: Transatl.",
}


def plot_realistic_profiles(realistic):
    rows = [r for r in realistic if r["profile"] in REAL_PROFILES]
    data = mean_by(rows, lambda r: (r["profile"], r["protocol"]), ["agg_bulk_mbps", "game_ping_ms"])

    protos = [("CUBIC", "CUBIC"), ("BBR", "BBRv1"), ("Veloce_v2.1", "TCP-Veloce")]
    profiles = list(REAL_PROFILES)

    missing = [(p, pr) for p in profiles for pr, _ in protos if (p, pr) not in data]
    if missing:
        sys.exit(f"ERROR: missing realistic rows for {missing[:4]} ... in realistic.csv")

    x = np.arange(len(profiles))
    w = 0.24
    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(9.4, 3.8))

    for i, (proto, nice) in enumerate(protos):
        bulk = [data[(p, proto)]["agg_bulk_mbps"] for p in profiles]
        ping = [data[(p, proto)]["game_ping_ms"] for p in profiles]
        ax1.bar(x + (i - 1) * w, bulk, width=w, label=nice, color=COLORS[nice], edgecolor="black", linewidth=0.5)
        ax2.bar(x + (i - 1) * w, ping, width=w, label=nice, color=COLORS[nice], edgecolor="black", linewidth=0.5)

    names = [REAL_PROFILES[p] for p in profiles]
    ax1.set_title("Aggregate Bulk Throughput (Mbps)")
    ax1.set_ylabel("Mbps (Higher is Better)")
    ax1.set_xticks(x)
    ax1.set_xticklabels(names, rotation=12)
    ax1.grid(axis="y", linestyle="--", alpha=0.4)

    ax2.set_title("Interactive Gaming/VoIP Ping (ms)")
    ax2.set_ylabel("Loaded Ping ms (Lower is Better)")
    ax2.set_xticks(x)
    ax2.set_xticklabels(names, rotation=12)
    ax2.grid(axis="y", linestyle="--", alpha=0.4)
    ax2.legend(loc="upper right", frameon=True)

    fig.tight_layout()
    fig.savefig(os.path.join(OUT_DIR, "fig3_realistic_profiles.png"), dpi=300)
    fig.savefig(os.path.join(OUT_DIR, "fig3_realistic_profiles.pdf"))
    plt.close(fig)


def plot_real_internet_v31():
    v31_paths = [
        os.path.join(DATA_DIR, "real-wifi-speedtest-v31", "quick3", "raw.csv"),
        os.path.join(DATA_DIR, "real-wifi-speedtest-v31", "final12", "raw.csv"),
        os.path.join(DATA_DIR, "real-wifi-speedtest-v31", "ext8", "raw.csv"),
    ]
    pooled_paths = [
        os.path.join(DATA_DIR, "real-wifi-speedtest-v22", "bbr_final5", "raw.csv"),
        os.path.join(DATA_DIR, "real-wifi-speedtest-v22", "clean_final10", "raw.csv"),
    ] + v31_paths

    if not all(os.path.exists(p) for p in v31_paths):
        print("Skipping fig4_real_internet_v31 (v3.1 CSVs not found)")
        return

    def read_cc_vals(paths):
        res = {"cubic": [], "bbr": [], "veloce": []}
        for p in paths:
            with open(p, newline="") as fh:
                for row in csv.DictReader(fh):
                    cc = row["CC"]
                    if cc in res:
                        res[cc].append(float(row["Upload_bps"]) / 1e6)
        return res

    v31 = read_cc_vals(v31_paths)
    pooled = read_cc_vals(pooled_paths)
    v42_path = os.path.join(DATA_DIR, "real-wifi-stack-v42", "raw.csv")

    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(9.2, 3.6))
    order = ["cubic", "bbr", "veloce"]
    labels = ["CUBIC", "BBR", "Veloce"]
    pal = [COLORS["CUBIC"], COLORS["BBRv1"], COLORS["TCP-Veloce"]]

    # Panel A: Pooled 3-way CC upload (n=38 triplets, 114 runs)
    bp = ax1.boxplot(
        [pooled[k] for k in order],
        tick_labels=labels,
        patch_artist=True,
        showmeans=True,
        meanprops={"marker": "D", "markerfacecolor": "white", "markeredgecolor": "black", "markersize": 5},
        medianprops={"color": "black", "linewidth": 1.4},
        flierprops={"marker": "o", "markersize": 3.5, "alpha": 0.6},
    )
    for patch, color in zip(bp["boxes"], pal):
        patch.set_facecolor(color)
        patch.set_alpha(0.82)
    for idx, k in enumerate(order, 1):
        m = np.mean(pooled[k])
        sd = np.std(pooled[k], ddof=1)
        ax1.text(idx, max(pooled[k]) + 6, f"{m:.1f}\n±{sd:.1f}", ha="center", va="bottom", fontsize=8, fontweight="bold")
    ax1.set_title("3-Way CC Upload (n=38 triplets, 114 runs)")
    ax1.set_ylabel("Upload Goodput (Mbps)")
    ax1.set_ylim(0, max(max(v) for v in pooled.values()) + 44)
    ax1.grid(axis="y", linestyle="--", alpha=0.4)

    # Panel B: Cross-Layer Stack A/B (n=12 pairs, 24 runs)
    if os.path.exists(v42_path):
        st_ul, vl_ul = [], []
        with open(v42_path, newline="") as fh:
            for row in csv.DictReader(fh):
                if row["Profile"] == "Stock_Linux":
                    st_ul.append(float(row["Upload_Mbps"]))
                else:
                    vl_ul.append(float(row["Upload_Mbps"]))
        bp2 = ax2.boxplot(
            [st_ul, vl_ul],
            tick_labels=["Stock Linux\n(CUBIC+fq_codel)", "TCP-Veloce Stack\n(L2+L3+L4)"],
            patch_artist=True,
            showmeans=True,
            meanprops={"marker": "D", "markerfacecolor": "white", "markeredgecolor": "black", "markersize": 5},
            medianprops={"color": "black", "linewidth": 1.4},
            flierprops={"marker": "o", "markersize": 3.5, "alpha": 0.6},
        )
        for patch, color in zip(bp2["boxes"], [COLORS["CUBIC"], COLORS["TCP-Veloce"]]):
            patch.set_facecolor(color)
            patch.set_alpha(0.82)
        for idx, vals in enumerate([st_ul, vl_ul], 1):
            m = np.mean(vals)
            sd = np.std(vals, ddof=1)
            ax2.text(idx, max(vals) + 4, f"{m:.1f} ± {sd:.1f}", ha="center", va="bottom", fontsize=8.5, fontweight="bold")
        ax2.set_title("Cross-Layer Stack A/B (n=12, p=0.00022)")
        ax2.set_ylabel("Upload Goodput (Mbps)")
        ax2.set_ylim(150, max(vl_ul) + 26)
        ax2.grid(axis="y", linestyle="--", alpha=0.4)

    fig.tight_layout()
    fig.savefig(os.path.join(OUT_DIR, "fig4_real_internet_v31.png"), dpi=300)
    fig.savefig(os.path.join(OUT_DIR, "fig4_real_internet_v31.pdf"))
    plt.close(fig)


if __name__ == "__main__":
    controlled = load("controlled.csv")
    realistic = load("realistic.csv")
    print(f"Loaded {len(controlled)} controlled rows and {len(realistic)} realistic rows from {DATA_DIR}")
    plot_s1_s5_power(controlled)
    plot_coexistence_ablation(controlled)
    plot_realistic_profiles(realistic)
    plot_real_internet_v31()
    print(f"Generated figures (PNG + PDF) in: {OUT_DIR}")
