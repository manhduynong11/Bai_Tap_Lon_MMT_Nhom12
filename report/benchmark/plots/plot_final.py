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


from matplotlib.ticker import FuncFormatter
NAVY,BLUE,GOLD,GREEN='#142F47','#1368AC','#BD521E','#007969'
plt.rcParams.update({'font.size':15,'text.color':NAVY,'axes.labelcolor':NAVY,
 'xtick.color':NAVY,'ytick.color':NAVY,'axes.edgecolor':'#CEDAE3','grid.alpha':.28})
def vn(v,k=2):
    return f'{v:,.{k}f}'.translate(str.maketrans(',.','.,'))
def draw(i,df,x,xlabel,title,path):
    g=df.groupby(x)
    m=g.mean(numeric_only=True)
    t=m.index.to_numpy()
    fig=plt.figure(figsize=(16,9),dpi=150)
    def note(a,b,s,size=15,color=NAVY,bold=False):
        fig.text(a,b,s,fontsize=size,color=color,weight='bold' if bold else 'normal')
    note(.05,.922,f'ETCHAT    /    NHÓM 12      •      KỊCH BẢN 0{i}',14,BLUE,True)
    note(.05,.846,['Số client và thông lượng giao tin','Kích thước thông điệp và độ trễ đầu cuối','Độ trễ giả lập và độ trễ đầu cuối','Khả năng khôi phục sau gián đoạn'][i-1],30,NAVY,True)
    def panel(left,name,unit):
        ax=fig.add_axes([left,.33,.382,.39])
        ax.set_title(name,loc='left',pad=18,fontsize=19,weight='bold')
        ax.set_ylabel(unit)
        ax.set_xlabel(xlabel,labelpad=9)
        ax.grid(False); ax.grid(axis='y',color='#AABBCB',alpha=.5)
        if i==2: ax.set_xscale('log',base=2)
        ax.set_xticks(t,[vn(v,0) for v in t],fontsize=12)
        ax.yaxis.set_major_formatter(FuncFormatter(lambda v,_:vn(v,2).rstrip('0').rstrip(',')))
        ax.margins(x=.06,y=.15)
        if i==2:
            ax.set_xlim(t[0]/1.35,t[-1]*1.35)
            ax.set_xlabel('Payload (byte) • thang log cơ số 2',labelpad=9)
        if i==1: ax.tick_params(axis='x',labelsize=11)
        return ax
    def line(ax,y,label,color,fmt='o-'):
        ax.errorbar(t,m[y],yerr=g[y].std(),fmt=fmt,color=color,lw=2.7,
                    markersize=7,capsize=4,elinewidth=1.5,label=label)
    a=panel(.091,'Độ trễ đầu cuối' + (' • thang log' if i==4 else ''),'ms')
    line(a,'e2e_mean_ms','Trung bình',BLUE)
    line(a,'e2e_p95_ms','P95',GOLD,'s--')
    if i==3: a.plot(t,2*t,':',color='#586474',lw=2.5,label='Hai chặng (2 × D)')
    if i==4:
        a.set_yscale('log')
        a.set_yticks([.1,1,10,100,1000,10000],['0,1','1','10','100','1.000','10.000'])
        a.set_ylim(.09,35000)
    else: a.set_ylim(bottom=0)
    a.legend(loc='upper right' if i==1 else 'upper left',frameon=False,fontsize=13)
    if i==4:
        b=panel(.575,'Thời gian khôi phục đầy đủ','ms')
        ok=m.recovery_mean_ms.notna()
        b.set_ylim(bottom=0,top=max(300,1.3*m.recovery_mean_ms.max()))
        b.set_xlim(-.6,len(t)-.4)
        b.set_xticks(range(len(t)),[str(int(k)) for k in t])
        b.bar(np.arange(len(t))[ok],m.recovery_mean_ms[ok],width=.55,color=GREEN,
              yerr=g.recovery_mean_ms.std()[ok],capsize=4)
        for pos,j in enumerate(t):
            if ok[j]: b.text(pos,m.recovery_mean_ms[j]+g.recovery_mean_ms.std()[j]+9,vn(m.recovery_mean_ms[j],0),ha='center',fontsize=13)
            elif j>0: b.text(pos,110,'0/15 ca\nđạt yêu cầu',ha='center',color=GOLD,weight='bold',fontsize=12)
        b.text(0,10,'—',ha='center')
    elif i==1:
        b=panel(.575,'Thông lượng trong cửa sổ đo','Lượt giao tin/s')
        line(b,'outbound_throughput_mps','Thông lượng',GREEN)
        b.set_ylim(bottom=0)
    else:
        b=fig.add_axes([.55,.314,.402,.42]); b.axis('off')
        b.set_title('Kết quả theo từng mức khảo sát',loc='left',fontsize=19,weight='bold',pad=14)
        rows=[[vn(j,0),vn(r.outbound_throughput_mps),vn(r.mdr_final_pct,2)+'%'] for j,r in m.iterrows()]
        tab=b.table(cellText=rows,colLabels=['Byte' if i==2 else 'D (ms)','Lượt giao/s','MDR'],cellLoc='center',bbox=[0,0,1,1],colWidths=[.28,.43,.29])
        tab.auto_set_font_size(False);tab.set_fontsize(15)
        for (r,c),cell in tab.get_celld().items():
            cell.set_edgecolor('white');cell.set_facecolor(NAVY if r==0 else ('#EDF4F8' if r%2 else '#F7FAFC'))
            if r==0:cell.set_text_props(color='white',weight='bold')
    last=m.iloc[-1]
    missing=int((df.expected_deliveries-df.unique_final).sum())
    ack=100*df.acked_msgs.sum()/df.attempted_msgs.sum()
    if i==1:
        info=f'{t[-1]} client đạt {vn(last.outbound_throughput_mps)} lượt giao/s. Toàn kịch bản có {missing} lượt giao chưa đến trước hạn.'
    elif i==2:
        info=f'Từ {vn(t[0],0)} đến {vn(t[-1],0)} byte, độ trễ trung bình tăng từ {vn(m.e2e_mean_ms.iloc[0],3)} lên {vn(last.e2e_mean_ms,3)} ms.'
    elif i==3:
        info=f'Với D = {t[-1]} ms, độ trễ trung bình đạt {vn(last.e2e_mean_ms)} ms, cao hơn 2 × D khoảng {vn(last.e2e_mean_ms-2*t[-1])} ms.'
    else:
        info=f'Ngắt {t[-1]} s   •   {vn(last.outbound_throughput_mps)} lượt giao/s    |    MDR chung {vn(last.mdr_final_pct)}%    |    Nhận lại {vn(last.outage_mdr_pct)}% tin bị lỡ'
    note(.05,.155,info,16,GREEN,True)
    note(.05,.094,f'Loopback   •   5 lượt/mức   •   Thanh sai số ±1 SD   •   ACK {vn(ack)}%   •   Không gửi kịp lịch {vn(df.missed_schedule.sum(),0)}/{vn(df.planned_msgs.sum(),0)} tin',13)
    note(.05,.049, 'ACK tính trên tin đã thử gửi. '+('Mốc 0 s không có gián đoạn. Cột chỉ tính các ca nhận đủ tin bị lỡ và nhận được tin mới.' if i==4 else 'Thông lượng tính trong 30 s. Hạn nhận thêm 10 s. P95 tính riêng từng lượt, sau đó lấy trung bình.'),12,'#455F75')
    fig.savefig(path);plt.close(fig)
if __name__=='__main__':
    parser=argparse.ArgumentParser()
    parser.add_argument('--results-dir',type=Path,default=ROOT/'results_v2')
    parser.add_argument('--plots-dir',type=Path,default=ROOT/'plots_final')
    args=parser.parse_args()
    out=args.plots_dir
    out.mkdir(exist_ok=True,parents=True)
    logs=[]
    for i,(name,x,label,title) in enumerate(CASES,1):
        d=pd.read_csv(args.results_dir/(name+'.csv'))
        levels=[[10,20,50,100,200],[64,256,512,1024,4096,16384],[0,25,50,100,150,250],[0,1,3,5,10,20]][i-1]
        if sorted(d[x].unique())!=levels or not all(sorted(a.seed)==list(range(101,106)) for _,a in d.groupby(x)):
            raise ValueError("Check levels and seeds")
        assert (d.window_sec==30).all() and (d.drain_sec==10).all()
        assert np.allclose(d.ack_success_pct,100*d.acked_msgs/d.attempted_msgs)
        if i==4:
            v=pd.read_csv(args.results_dir/'kb4_victims.csv')
            for r in d[d.outage_sec>0].itertuples():
                a=v[(v.seed==r.seed)&(v.outage_sec==r.outage_sec)]
                assert len(a)==3 and a.recovered.sum()==r.victims_recovered
                assert a.received_missed.sum()==r.outage_delivered and a.expected_missed.sum()==r.outage_expected
                assert np.isclose(a.recovery_ms.mean(),r.recovery_mean_ms,equal_nan=True)
            if d[d.outage_sec==20].victims_recovered.sum()!=0: raise ValueError('Update KB4 note for new data')
        issues=validate(d,x)
        logs.append(name+' - '+(', '.join(issues) if issues else 'OK'))
        if any('Some planned sends' not in msg for msg in issues):
            raise ValueError(logs[-1])
        draw(i,d,x,label,title,out/(name+'.png'))
        print(logs[-1])
    (out/'VALIDATION.txt').write_text('\n'.join(logs),encoding='utf-8')
    print('Done: 4 PNG')
