"""ETChat v2: validate raw run CSVs and plot measured mean ± sample SD.
No data generation or replacement. Run from any directory."""
import argparse
from pathlib import Path
import numpy as np
import pandas as pd
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

ROOT = Path(__file__).resolve().parents[1]
CASES = [
    ("kb1_clients", "clients", "Số client đồng thời", "KB1 — Số client đồng thời"),
    ("kb2_payload", "payload_bytes", "Kích thước payload (byte)", "KB2 — Kích thước thông điệp"),
    ("kb3_delay", "delay_ms", "Độ trễ giả lập một chiều (ms)", "KB3 — Độ trễ mạng"),
    ("kb4_outage", "outage_sec", "Thời gian ngắt kết nối (s)", "KB4 — Mất kết nối"),
]
plt.rcParams.update({"font.family": "DejaVu Sans", "font.size": 11, "axes.spines.top": False,
                     "axes.spines.right": False, "figure.facecolor": "white", "axes.grid": True,
                     "grid.alpha": .2, "axes.axisbelow": True})
BLUE, GREEN, GOLD = "#185F99", "#20856B", "#D47B23"

def validate(df, x):
    assert not df.empty, "CSV is empty"
    assert not df.duplicated([x, "seed"]).any(), "Duplicate seed/config rows"
    assert (df.expected_deliveries == df.attempted_msgs * df.room_size).all(), "Unexpected denominator"
    assert (df.attempted_msgs <= df.planned_msgs).all()
    assert (df.acked_msgs <= df.attempted_msgs).all()
    assert (df.raw_unique_final <= df.unique_final).all()
    assert (df.unique_in_window <= df.unique_final).all()
    assert (df.unique_final <= df.expected_deliveries).all()
    assert np.allclose(df.outbound_throughput_mps, df.unique_in_window/df.window_sec, atol=1e-5)
    assert np.allclose(df.mdr_final_pct, 100*df.unique_final/df.expected_deliveries, atol=1e-5, equal_nan=True)
    assert (df.outage_raw_delivered <= df.outage_delivered).all()
    assert (df.outage_delivered <= df.outage_expected).all()
    assert (df.victims_recovered <= df.affected_clients).all()
    issues=[]
    if (df.missed_schedule > 0).any(): issues.append("Some planned sends missed the time window")
    if (df.schedule_lag_p95_ms > 1000/df.rate_per_sender_mps).any(): issues.append("P95 schedule lag exceeds send period")
    if (df.unexpected_deliveries > 0).any(): issues.append("Unexpected delivery IDs detected")
    if (df.e2e_samples != df.unique_final).any(): issues.append("Missing E2E timestamp samples")
    if (df.groupby(x).seed.nunique() != 5).any(): issues.append("Not exactly 5 seeds/config: preliminary data")
    return issues

def series(ax, df, x, y, label, color, fmt="o-", pct=False):
    grp=df.groupby(x)[y].agg(["mean","std","count"])
    grp=grp[grp["count"]>0]
    if grp.empty: return
    ax.errorbar(grp.index, grp["mean"], yerr=grp["std"] if grp["std"].notna().any() else None, fmt=fmt,
                color=color, capsize=4, linewidth=2, markersize=5, label=label)
    if pct: ax.set_ylim(0,105)
    ax.legend(loc="best", fontsize=9)
def decorate(ax, df, x, x_label, ylabel, title):
    ax.set_title(title, fontweight="bold", loc="left", fontsize=12)
    ax.set_xlabel(x_label); ax.set_ylabel(ylabel)
    ticks=sorted(df[x].unique())
    if x=="payload_bytes":
        ax.set_xscale("log",base=2)
        ax.set_xticks(ticks, [str(int(v)) for v in ticks])
    else: ax.set_xticks(ticks)

def make_plot(df,x,xlabel,title,path,issues):
    kb4=x=="outage_sec"
    fig, axes=plt.subplots(2,2,figsize=(12,7.4),constrained_layout=True)
    fig.suptitle(title,fontsize=19,fontweight="bold",color="#12354E")
    ax=axes[0,0]
    series(ax,df,x,"outbound_throughput_mps","Lượt giao tin/s",BLUE)
    decorate(ax,df,x,xlabel,"Lượt giao tin/s","A. Thông lượng trong cửa sổ đo")
    ax.set_ylim(bottom=0)
    ax=axes[0,1]
    series(ax,df,x,"e2e_mean_ms","Mean",BLUE)
    series(ax,df,x,"e2e_p95_ms","P95",GOLD,"s--")
    if x=="delay_ms":
        xx=np.array(sorted(df[x].unique()))
        ax.plot(xx,2*xx,":",color="#666666",label="Thành phần giả lập 2D")
        ax.legend(fontsize=9)
    decorate(ax,df,x,xlabel,"ms","B. Độ trễ đầu cuối")
    ax.set_ylim(bottom=0)
    ax=axes[1,0]
    series(ax,df,x,"mdr_final_pct","MDR sau thời hạn nhận",GREEN,pct=True)
    series(ax,df,x,"ack_success_pct","ACK từ server",BLUE,"s--",pct=True)
    if kb4: series(ax,df,x,"outage_mdr_pct","MDR tin trong thời gian ngắt",GOLD,"^:",pct=True)
    decorate(ax,df,x,xlabel,"%","C. Tỷ lệ thành công")
    ax=axes[1,1]
    if kb4:
        series(ax,df,x,"recovery_mean_ms","Từ hết ngắt đến phục hồi",GREEN)
        series(ax,df,x,"recovery_max_ms","Max trong mỗi lượt",GOLD,"s--")
        decorate(ax,df,x,xlabel,"ms","D. Thời gian khôi phục (chỉ ca thành công)")
        ax.set_ylim(bottom=0)
        ax2=ax.twinx()
        series(ax2,df,x,"recovery_success_pct","Client phục hồi (%)",BLUE,"^:",True)
        ax2.set_ylabel("% client phục hồi")
        if ax2.get_legend_handles_labels()[0]:
            ax2.legend(loc="lower right",fontsize=8)
        if ax.get_legend_handles_labels()[0]:
            ax.legend(loc="upper left",fontsize=8)
        else:
            ax.text(.5,.5,"Không có ca khôi phục hoàn chỉnh",transform=ax.transAxes,ha="center",va="center",color="#8A4D16")
    else:
        series(ax,df,x,"goodput_mbps","Dữ liệu payload",BLUE)
        decorate(ax,df,x,xlabel,"Mbps","D. Goodput (chỉ tiêu bổ trợ)")
        ax.set_ylim(bottom=0)
    n=int(df.groupby(x).seed.nunique().min())
    label=f"Mean ± SD qua tối thiểu {n} seed/cấu hình; loopback; 1 SD không phải CI."
    if issues: label+=" | DỮ LIỆU SƠ BỘ / xem VALIDATION.txt"
    fig.supxlabel(label,fontsize=9,color="#555555")
    fig.savefig(path,dpi=180,bbox_inches="tight")
    plt.close(fig)
def main():
    ap=argparse.ArgumentParser()
    ap.add_argument("--results-dir",type=Path,default=ROOT/"results_v2")
    ap.add_argument("--plots-dir",type=Path,default=ROOT/"plots_v2")
    args=ap.parse_args(); args.plots_dir.mkdir(parents=True,exist_ok=True)
    warnings=[]
    summaries=[]
    for name,x,xlabel,title in CASES:
        path=args.results_dir/(name+".csv")
        if not path.exists(): continue
        df=pd.read_csv(path)
        issues=validate(df,x)
        warnings.append(name+": "+("; ".join(issues) if issues else "OK: consistency checks passed"))
        cols=["outbound_throughput_mps","e2e_mean_ms","e2e_p95_ms","mdr_final_pct","ack_success_pct","goodput_mbps"]
        if x=="outage_sec": cols+=["outage_mdr_pct","recovery_success_pct","recovery_mean_ms","recovery_max_ms","total_interruption_mean_ms"]
        g=df.groupby(x)[cols].agg(["mean","std","count"])
        g.columns=["_".join(c) for c in g.columns]
        g.to_csv(args.plots_dir/(name+"_summary.csv"))
        make_plot(df,x,xlabel,title,args.plots_dir/(name+".png"),issues)
        summaries.append(name)
    if not summaries: raise SystemExit("No v2 CSVs found in "+str(args.results_dir))
    (args.plots_dir/"VALIDATION.txt").write_text("\n".join(warnings)+"\n",encoding="utf-8")
    print("\n".join(warnings))
if __name__=="__main__": main()
