#!/usr/bin/env python3
"""
ET4230 - De 12: Scientific Plotting & Statistical Aggregation Script
Reads raw experimental CSV data from results/*.csv (5 random seeds per configuration),
computes Mean +/- Standard Deviation (1 SD error bars), exports aggregated summary
tables, and renders publication-ready charts in plots/*.png.
"""

from pathlib import Path
import sys

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import pandas as pd


plt.rcParams.update({
    "figure.dpi": 150,
    "savefig.dpi": 180,
    "font.size": 10,
    "axes.titlesize": 11,
    "axes.labelsize": 10,
    "legend.fontsize": 9,
    "axes.grid": True,
    "grid.alpha": 0.3,
})


def plot_kb1(results_dir: Path, plots_dir: Path) -> None:
    csv_path = results_dir / "kb1_scalability.csv"
    if not csv_path.exists():
        print(f"[SKIP] {csv_path} not found")
        return

    df = pd.read_csv(csv_path)
    grp = df.groupby(["room_size", "clients"], as_index=False).agg(
        out_mps_mean=("outbound_throughput_mps", "mean"),
        out_mps_std=("outbound_throughput_mps", "std"),
        p95_mean=("e2e_lat_p95_ms", "mean"),
        p95_std=("e2e_lat_p95_ms", "std"),
        mean_lat=("e2e_lat_mean_ms", "mean"),
        mean_lat_std=("e2e_lat_mean_ms", "std"),
        mdr_mean=("delivery_ratio_pct", "mean"),
    ).fillna(0.0)

    fig, axes = plt.subplots(1, 2, figsize=(12, 4.8))
    markers = {10: "o", 25: "s"}
    colors = {10: "#1f77b4", 25: "#d62728"}

    for rsize, sub in grp.groupby("room_size"):
        sub = sub.sort_values("clients")
        m = markers.get(int(rsize), "^")
        c = colors.get(int(rsize), "#2ca02c")
        axes[0].errorbar(
            sub["clients"], sub["out_mps_mean"], yerr=sub["out_mps_std"],
            marker=m, color=c, capsize=4, linewidth=2,
            label=f"Quy mo phong M = {rsize} nguoi"
        )
        axes[1].errorbar(
            sub["clients"], sub["p95_mean"], yerr=sub["p95_std"],
            marker=m, color=c, capsize=4, linewidth=2,
            label=f"P95 Latency (M = {rsize})"
        )
        axes[1].errorbar(
            sub["clients"], sub["mean_lat"], yerr=sub["mean_lat_std"],
            marker=m, color=c, capsize=3, linewidth=1.3, linestyle="--",
            label=f"Mean Latency (M = {rsize})"
        )

    axes[0].set_title("KB1-A: Thong luong tin nhan chieu ra theo So Client & Quy mo phong")
    axes[0].set_xlabel("So client dong thoi N (clients)")
    axes[0].set_ylabel("Thong luong tin nhan phat (msg/s)")
    axes[0].legend()

    axes[1].set_title("KB1-B: Do tre dau-cuoi (Mean & P95) theo Tai dong thoi")
    axes[1].set_xlabel("So client dong thoi N (clients)")
    axes[1].set_ylabel("Do tre End-to-End (ms)")
    axes[1].set_ylim(bottom=0)
    axes[1].legend()

    fig.suptitle("Kich ban 1: Kha nang mo rong & He so khuech dai Broadcast (5 seeds, Mean ± 1 SD)", fontweight="bold")
    fig.tight_layout()
    out_file = plots_dir / "kb1_scalability.png"
    fig.savefig(out_file)
    plt.close(fig)
    print(f"[OK] Saved {out_file}")


def plot_kb2(results_dir: Path, plots_dir: Path) -> None:
    csv_path = results_dir / "kb2_payload_nagle.csv"
    if not csv_path.exists():
        print(f"[SKIP] {csv_path} not found")
        return

    df = pd.read_csv(csv_path)
    grp = df.groupby(["tcp_nodelay", "payload_bytes"], as_index=False).agg(
        goodput_mean=("goodput_mbps", "mean"),
        goodput_std=("goodput_mbps", "std"),
        lat_mean=("e2e_lat_mean_ms", "mean"),
        lat_std=("e2e_lat_mean_ms", "std"),
        p95_mean=("e2e_lat_p95_ms", "mean"),
        p95_std=("e2e_lat_p95_ms", "std"),
        eff_mean=("framing_efficiency_pct", "mean"),
    ).fillna(0.0)

    fig, axes = plt.subplots(1, 2, figsize=(12, 4.8))
    styles = {
        1: ("TCP_NODELAY = 1 (Tat Nagle)", "o", "#1f77b4"),
        0: ("TCP_NODELAY = 0 (Bat Nagle)", "s", "#ff7f0e"),
    }

    for nd, sub in grp.groupby("tcp_nodelay"):
        sub = sub.sort_values("payload_bytes")
        label, mk, col = styles.get(int(nd), (f"nodelay={nd}", "^", "#2ca02c"))
        x_kb = sub["payload_bytes"] / 1024.0
        axes[0].errorbar(
            x_kb, sub["goodput_mean"], yerr=sub["goodput_std"],
            marker=mk, color=col, capsize=4, linewidth=2, label=label
        )
        axes[1].errorbar(
            x_kb, sub["lat_mean"], yerr=sub["lat_std"],
            marker=mk, color=col, capsize=4, linewidth=2, label=f"Mean ({label})"
        )
        axes[1].errorbar(
            x_kb, sub["p95_mean"], yerr=sub["p95_std"],
            marker=mk, color=col, capsize=3, linewidth=1.3, linestyle="--", label=f"P95 ({label})"
        )

    axes[0].set_xscale("log", base=2)
    axes[0].set_title("KB2-A: Goodput ung dung theo Kich thuoc thong diep")
    axes[0].set_xlabel("Kich thuoc Payload (KiB - thang log2, MSS ≈ 1.43 KiB)")
    axes[0].set_ylabel("Application Goodput (Mbps)")
    axes[0].axvline(1460.0 / 1024.0, color="gray", linestyle=":", label="Nguong Ethernet MSS (1460 B)")
    axes[0].legend()

    axes[1].set_xscale("log", base=2)
    axes[1].set_title("KB2-B: Anh huong cua Nagle's Algorithm & Phan manh TCP len Do tre")
    axes[1].set_xlabel("Kich thuoc Payload (KiB - thang log2)")
    axes[1].set_ylabel("Do tre End-to-End (ms)")
    axes[1].axvline(1460.0 / 1024.0, color="gray", linestyle=":", label="Nguong Ethernet MSS (1460 B)")
    axes[1].legend(fontsize=8)

    fig.suptitle("Kich ban 2: Co thong diep, Phan manh TCP & Thuat toan Nagle (5 seeds, Mean ± 1 SD)", fontweight="bold")
    fig.tight_layout()
    out_file = plots_dir / "kb2_payload_nagle.png"
    fig.savefig(out_file)
    plt.close(fig)
    print(f"[OK] Saved {out_file}")


def plot_kb3(results_dir: Path, plots_dir: Path) -> None:
    csv_path = results_dir / "kb3_network_impairment.csv"
    if not csv_path.exists():
        print(f"[SKIP] {csv_path} not found")
        return

    df = pd.read_csv(csv_path)
    grp = df.groupby(["drop_rate", "one_way_delay_ms"], as_index=False).agg(
        p95_mean=("e2e_lat_p95_ms", "mean"),
        p95_std=("e2e_lat_p95_ms", "std"),
        raw_mean=("mdr_raw_pct", "mean"),
        raw_std=("mdr_raw_pct", "std"),
        fin_mean=("mdr_final_pct", "mean"),
        fin_std=("mdr_final_pct", "std"),
    ).fillna(0.0)

    fig, axes = plt.subplots(1, 2, figsize=(12, 4.8))
    palette = ["#2ca02c", "#ff7f0e", "#d62728", "#9467bd"]

    for idx, (dr, sub) in enumerate(grp.groupby("drop_rate")):
        sub = sub.sort_values("one_way_delay_ms")
        col = palette[idx % len(palette)]
        pct_lbl = f"Drop = {dr * 100:.0f}%"
        axes[0].errorbar(
            sub["one_way_delay_ms"], sub["p95_mean"], yerr=sub["p95_std"],
            marker="o", color=col, capsize=4, linewidth=2, label=pct_lbl
        )
        axes[1].errorbar(
            sub["one_way_delay_ms"], sub["raw_mean"], yerr=sub["raw_std"],
            marker="x", color=col, capsize=3, linewidth=1.5, linestyle="--",
            label=f"Truoc khoi phuc ({pct_lbl})"
        )
        axes[1].errorbar(
            sub["one_way_delay_ms"], sub["fin_mean"], yerr=sub["fin_std"],
            marker="o", color=col, capsize=4, linewidth=2,
            label=f"Sau SESSION_RESUME ({pct_lbl})"
        )

    axes[0].set_title("KB3-A: Do tre P95 theo Do tre mang & Ty le dut ket noi")
    axes[0].set_xlabel("Do tre duong truyen 1 chieu gia lap (ms)")
    axes[0].set_ylabel("Do tre End-to-End P95 (ms)")
    axes[0].set_ylim(bottom=0)
    axes[0].legend()

    axes[1].set_title("KB3-B: Ty le gui thanh cong Truoc vs Sau Khoi phuc (Delta Sync)")
    axes[1].set_xlabel("Do tre duong truyen 1 chieu gia lap (ms)")
    axes[1].set_ylabel("Ty le giao tin thanh cong (%)")
    axes[1].set_ylim(0, 105)
    axes[1].legend(fontsize=8)

    fig.suptitle("Kich ban 3: Suy hao duong truyen & Kha nang chong mat tin (5 seeds, Mean ± 1 SD)", fontweight="bold")
    fig.tight_layout()
    out_file = plots_dir / "kb3_network_impairment.png"
    fig.savefig(out_file)
    plt.close(fig)
    print(f"[OK] Saved {out_file}")


def plot_kb4(results_dir: Path, plots_dir: Path) -> None:
    csv_path = results_dir / "kb4_heartbeat_recovery.csv"
    if not csv_path.exists():
        print(f"[SKIP] {csv_path} not found")
        return

    df = pd.read_csv(csv_path)
    grp = df.groupby(["fault_mode", "hb_timeout_ms", "hb_interval_ms"], as_index=False).agg(
        det_mean=("detect_time_mean_ms", "mean"),
        det_std=("detect_time_mean_ms", "std"),
        rec_mean=("recover_time_mean_ms", "mean"),
        rec_std=("recover_time_mean_ms", "std"),
        pings_mean=("control_pings_per_sec", "mean"),
        pings_std=("control_pings_per_sec", "std"),
        mdr_mean=("mdr_final_pct", "mean"),
    ).fillna(0.0)

    fig, axes = plt.subplots(1, 2, figsize=(12, 4.8))
    mode_styles = {
        "abrupt_rst": ("Abrupt TCP RST (OS bao loi ngay)", "o", "#1f77b4"),
        "half_open_blackhole": ("Half-Open Blackhole (Can Heartbeat)", "s", "#d62728"),
    }

    for mode, sub in grp.groupby("fault_mode"):
        sub = sub.sort_values("hb_timeout_ms")
        lbl, mk, col = mode_styles.get(mode, (mode, "^", "#2ca02c"))
        x_labels = [f"{int(r.hb_interval_ms)}/{int(r.hb_timeout_ms)}" for _, r in sub.iterrows()]
        axes[0].errorbar(
            sub["hb_timeout_ms"], sub["det_mean"], yerr=sub["det_std"],
            marker=mk, color=col, capsize=4, linewidth=2, label=lbl
        )

    # Theoretical reference band for Half-Open detection: [T_to, T_to + T_hb]
    bh = grp[grp["fault_mode"] == "half_open_blackhole"].sort_values("hb_timeout_ms")
    if not bh.empty:
        axes[0].fill_between(
            bh["hb_timeout_ms"],
            bh["hb_timeout_ms"],
            bh["hb_timeout_ms"] + bh["hb_interval_ms"],
            color="#d62728", alpha=0.12,
            label="Dai ly thuyet Half-Open [T_to, T_to + T_hb]"
        )

    axes[0].set_title("KB4-A: Thoi gian phat hien mat ket noi (T_detect) vs Ly thuyet")
    axes[0].set_xlabel("Nguong Heartbeat Timeout T_to (ms)")
    axes[0].set_ylabel("Thoi gian phat hien T_detect (ms)")
    axes[0].legend(fontsize=8)

    # Right panel: Control overhead (pings/sec) vs Detection Time trade-off on Half-Open
    if not bh.empty:
        ax2 = axes[1]
        ax2_r = ax2.twinx()
        l1 = ax2.errorbar(
            bh["hb_interval_ms"], bh["pings_mean"], yerr=bh["pings_std"],
            marker="^", color="#9467bd", capsize=4, linewidth=2,
            label="Chi phi goi PING (frames/s)"
        )
        l2 = ax2_r.errorbar(
            bh["hb_interval_ms"], bh["rec_mean"], yerr=bh["rec_std"],
            marker="D", color="#2ca02c", capsize=4, linewidth=2, linestyle="--",
            label="Thoi gian Resume & Sync T_recover (ms)"
        )
        ax2.set_title("KB4-B: Danh doi Chi phi Heartbeat vs Thoi gian Khoi phuc Phien")
        ax2.set_xlabel("Chu ky gui Heartbeat T_hb (ms)")
        ax2.set_ylabel("Chi phi dieu khien Server PING (frames/s)", color="#9467bd")
        ax2_r.set_ylabel("Thoi gian khoi phuc phien T_recover (ms)", color="#2ca02c")
        ax2_r.grid(False)

        lines = [l1, l2]
        labels = [l.get_label() for l in lines]
        ax2.legend(lines, labels, loc="upper right", fontsize=8)

    fig.suptitle("Kich ban 4: Phat hien Half-Open TCP & Khoi phuc phien (5 seeds, Mean ± 1 SD)", fontweight="bold")
    fig.tight_layout()
    out_file = plots_dir / "kb4_heartbeat_recovery.png"
    fig.savefig(out_file)
    plt.close(fig)
    print(f"[OK] Saved {out_file}")


def export_summary_table(results_dir: Path) -> None:
    summary_lines = ["# Tong hop Thong ke Ket qua Thuc nghiem (5 Seeds: Mean ± SD)\n"]

    for fname, group_cols, metric_cols in [
        ("kb1_scalability.csv", ["room_size", "clients"],
         ["outbound_throughput_mps", "goodput_kbps", "e2e_lat_mean_ms", "e2e_lat_p95_ms", "delivery_ratio_pct"]),
        ("kb2_payload_nagle.csv", ["tcp_nodelay", "payload_bytes"],
         ["goodput_mbps", "e2e_lat_mean_ms", "e2e_lat_p95_ms", "framing_efficiency_pct"]),
        ("kb3_network_impairment.csv", ["drop_rate", "one_way_delay_ms"],
         ["mdr_raw_pct", "mdr_final_pct", "duplicate_rate_pct", "e2e_lat_p95_ms"]),
        ("kb4_heartbeat_recovery.csv", ["fault_mode", "hb_interval_ms", "hb_timeout_ms"],
         ["detect_time_mean_ms", "recover_time_mean_ms", "mdr_final_pct", "control_pings_per_sec"]),
    ]:
        fpath = results_dir / fname
        if not fpath.exists():
            continue
        df = pd.read_csv(fpath)
        summary_lines.append(f"\n## {fname}\n")
        header = "| " + " | ".join(group_cols + [f"{m} (Mean ± SD)" for m in metric_cols]) + " |"
        sep = "| " + " | ".join(["---"] * (len(group_cols) + len(metric_cols))) + " |"
        summary_lines.append(header)
        summary_lines.append(sep)

        for keys, sub in df.groupby(group_cols):
            if not isinstance(keys, tuple):
                keys = (keys,)
            row_cells = [str(k) for k in keys]
            for m in metric_cols:
                mean_v = sub[m].mean()
                std_v = sub[m].std() if len(sub) > 1 else 0.0
                row_cells.append(f"{mean_v:.2f} ± {std_v:.2f}")
            summary_lines.append("| " + " | ".join(row_cells) + " |")

    out_md = results_dir / "SUMMARY_STATS.md"
    out_md.write_text("\n".join(summary_lines) + "\n", encoding="utf-8")
    print(f"[OK] Saved statistical summary table to {out_md}")


def main() -> int:
    repo_root = Path(__file__).resolve().parent.parent
    results_dir = repo_root / "results"
    plots_dir = repo_root / "plots"
    plots_dir.mkdir(parents=True, exist_ok=True)

    plot_kb1(results_dir, plots_dir)
    plot_kb2(results_dir, plots_dir)
    plot_kb3(results_dir, plots_dir)
    plot_kb4(results_dir, plots_dir)
    export_summary_table(results_dir)
    return 0


if __name__ == "__main__":
    sys.exit(main())
