// ETChat benchmark v2: one independent variable per scenario.
// Uses the original server, client and fault-proxy implementation.
#include "client_core.hpp"
#include "fault_proxy.hpp"
#include "server_engine.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <numeric>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {
using I64 = std::int64_t;
using namespace std::chrono;
const double NA = std::numeric_limits<double>::quiet_NaN();
I64 now_us() { return protocol::steady_now_us(); }
void sleep_until_us(I64 t) {
    for (;;) {
        I64 left = t - now_us();
        if (left <= 0) return;
        std::this_thread::sleep_for(microseconds(left));
    }
}
void require(bool ok, const std::string& msg) {
    if (!ok) throw std::runtime_error(msg);
}
double mean(const std::vector<double>& x) {
    return x.empty() ? NA : std::accumulate(x.begin(), x.end(), 0.0) / x.size();
}
double percentile(std::vector<double> x, double p) {
    if (x.empty()) return NA;
    std::sort(x.begin(), x.end());
    return x[static_cast<std::size_t>(std::max(0.0, std::ceil(p * x.size()) - 1.0))];
}
double ratio(double a, double b) { return b > 0 ? 100.0 * a / b : NA; }
void cell(std::ostream& f, double x) {
    f << ',';
    if (std::isfinite(x)) f << std::fixed << std::setprecision(6) << x;
}
struct Config {
    int clients, room_size, payload, rate, duration, settle_ms, drain;
    std::vector<unsigned> seeds;
    std::vector<int> client_counts, sizes, delays, outages;
    int fault_start, victims;
    static Config load(const std::string& path) {
        std::ifstream in(path);
        require(in.good(), "Cannot open config: " + path);
        nlohmann::json j; in >> j;
        auto c = j.at("common");
        Config k{c.at("clients"), c.at("room_size"), c.at("payload_bytes"),
            c.at("messages_per_second"), c.at("duration_sec"), c.at("settle_ms"),
            c.at("drain_sec"), j.at("seeds").get<std::vector<unsigned>>(),
            j.at("kb1_clients").get<std::vector<int>>(),
            j.at("kb2_payload_bytes").get<std::vector<int>>(),
            j.at("kb3_one_way_delay_ms").get<std::vector<int>>(),
            j.at("kb4_outage_sec").get<std::vector<int>>(),
            j.at("kb4_fault_start_sec"), j.at("kb4_affected_clients")};
        require(k.room_size >= 2 && k.clients >= k.room_size && k.clients % k.room_size == 0,
                "common.clients must be a multiple of room_size >= 2");
        require(k.rate > 0 && k.rate <= 1000 && k.duration > 0 && k.settle_ms >= 0 && k.drain > 0,
                "Invalid common timing");
        require(k.payload >= 1 && k.payload <= 16384, "Invalid payload");
        require(k.victims > 0 && k.victims < k.room_size, "Victims must leave healthy senders in room 0");
        require(k.fault_start >= 0 && k.fault_start < k.duration, "Invalid fault_start");
        require(!k.seeds.empty() && std::set<unsigned>(k.seeds.begin(), k.seeds.end()).size()==k.seeds.size(), "Invalid seeds");
        require(!k.client_counts.empty() && !k.sizes.empty() && !k.delays.empty() && !k.outages.empty(), "Empty scenario");
        for (int n : k.client_counts) require(n >= k.room_size && n % k.room_size == 0, "KB1 clients must be a multiple of room_size");
        for (int n : k.sizes) require(n >= 1 && n <= 16384, "Invalid KB2 payload");
        for (int n : k.delays) require(n >= 0 && n <= 1000, "Invalid KB3 delay");
        for (int n : k.outages) require(n >= 0 && k.fault_start + n < k.duration && n < 60, "Outage must end before send window and grace period");
        return k;
    }
};
struct Attempt { std::string id; I64 start; };
struct Delivery { I64 received; I64 source; bool recovered; };
struct Receiver {
    std::mutex mu;
    std::unordered_map<std::string, Delivery> received;
    std::vector<I64> duplicate_times;
    std::unordered_map<std::string,I64> acknowledgments;
    I64 resume_us = 0;
};
struct VictimTimes { I64 fault = 0; I64 restore = 0; };
struct SendWorkers {
    std::vector<std::thread> threads;
    ~SendWorkers() { join(); }
    void join() { for (auto& t : threads) if (t.joinable()) t.join(); }
};
std::string payload(int bytes, unsigned seed, int sender, int seq) {
    static constexpr char chars[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 ";
    std::uint32_t s = seed ^ (static_cast<unsigned>(sender)*2654435761u) ^ static_cast<unsigned>(seq);
    std::string out(static_cast<std::size_t>(bytes), ' ');
    for (char& c : out) { s = 1664525u*s + 1013904223u; c=chars[(s>>16)%(sizeof(chars)-1)]; }
    return out;
}
const char* file_name(int kb) {
    switch (kb) {
        case 1: return "kb1_clients.csv";
        case 2: return "kb2_payload.csv";
        case 3: return "kb3_delay.csv";
        default: return "kb4_outage.csv";
    }
}
void write_header(std::ostream& f) {
    f << "scenario,seed,clients,room_size,payload_bytes,delay_ms,outage_sec,affected_clients,"
         "senders,rate_per_sender_mps,window_sec,drain_sec,planned_msgs,attempted_msgs,missed_schedule,"
         "acked_msgs,expected_deliveries,unique_in_window,unique_final,raw_unique_final,duplicate_deliveries,"
         "outbound_throughput_mps,goodput_mbps,mdr_final_pct,mdr_raw_pct,ack_success_pct,"
         "e2e_mean_ms,e2e_p95_ms,e2e_samples,schedule_lag_p95_ms,unexpected_deliveries,"
         "server_dedup_hits,client_filtered_dups,slow_consumer_drops,"
         "outage_expected,outage_delivered,outage_raw_delivered,outage_mdr_pct,"
         "victims_recovered,recovery_success_pct,recovery_mean_ms,recovery_max_ms,total_interruption_mean_ms\n";
}
void run_case(const Config& c, int kb, int value, unsigned seed, std::ostream& csv, std::ostream* victim_csv) {
    const int n = kb==1 ? value : c.clients;
    const int bytes = kb==2 ? value : c.payload;
    const int delay = kb==3 ? value : 0;
    const int outage = kb==4 ? value : 0;
    // KB4 has exactly the same 17 healthy senders for every outage setting, including 0 s.
    const int reserved = kb==4 ? c.victims : 0;
    const int affected = outage > 0 ? reserved : 0;
    const int senders_count = n-reserved;
    const int slots = c.rate*c.duration;
    const I64 period = 1000000LL/c.rate;
    const I64 window_us = I64(c.duration)*1000000;
    std::cout << "[KB" << kb << "] value=" << value << " seed=" << seed << " clients=" << n << std::endl;

    // Receiver state declared before bots: callbacks remain valid during exception cleanup.
    std::vector<Receiver> receivers(static_cast<std::size_t>(n));
    std::vector<std::vector<Attempt>> attempts(n);
    std::vector<std::vector<double>> lags(n);
    std::vector<VictimTimes> faults(reserved);
    server_engine::ServerConfig sc;
    sc.host="127.0.0.1"; sc.port=0; sc.persist_to_disk=false; sc.verbose=false;
    // Keep production heartbeat, queue, history, password and grace defaults.
    server_engine::ChatServerEngine server(sc);
    require(server.start(), "Server start failed");
    std::unique_ptr<fault_proxy::TcpFaultProxy> proxy;
    std::uint16_t port=server.bound_port();
    // Always pass KB3 traffic through the proxy, even D=0, for a matched baseline.
    if (kb==3) {
        fault_proxy::ProxyConfig pc;
        pc.target_port=port; pc.one_way_delay_ms=0; pc.jitter_ms=0; pc.seed=seed;
        proxy=std::make_unique<fault_proxy::TcpFaultProxy>(pc);
        require(proxy->start(), "Proxy start failed");
        port=proxy->bound_port();
    }
    std::vector<std::unique_ptr<client_core::ChatClientCore>> bots;
    bots.reserve(n);
    for (int i=0;i<n;++i) {
        client_core::ClientConfig cc; cc.host="127.0.0.1"; cc.port=port;
        bots.emplace_back(std::make_unique<client_core::ChatClientCore>(cc));
        auto& b=*bots.back();
        b.set_event_callback([&,i](const protocol::Envelope& env) {
            const I64 t=now_us();
            Receiver& r=receivers[i];
            if (env.type==protocol::msg_type::RESUME_OK) {
                std::lock_guard<std::mutex> lock(r.mu);
                if (!r.resume_us) r.resume_us=t;
            }
            if (env.type==protocol::msg_type::SERVER_ACK) {
                std::lock_guard<std::mutex> lock(r.mu);
                r.acknowledgments.emplace(env.meta.value("ack_msg_id",env.msg_id),t);
                return;
            }
            if (env.type!=protocol::msg_type::GROUP_MSG) return;
            I64 source=env.meta.value("client_send_us", I64(0));
            bool recovered=env.meta.value("synced",false)||env.meta.value("retry",false);
            std::lock_guard<std::mutex> lock(r.mu);
            if (!r.received.emplace(env.msg_id,Delivery{t,source,recovered}).second) r.duplicate_times.push_back(t);
        });
        const std::string u="u"+std::to_string(i);
        const std::string room="r"+std::to_string(i/c.room_size);
        require(b.connect_socket(), "Connect failed for "+u);
        require(b.register_account(u,"pw123",nullptr,10000), "Register failed for "+u);
        require(b.login(u,"pw123",nullptr,10000), "Login failed for "+u);
        require(i%c.room_size==0 ? b.create_room(room,false,nullptr,10000)
                                : b.join_room(room,nullptr,10000), "Room setup failed for "+u);
    }
    if (proxy) proxy->set_delay_and_jitter(delay,0);
    std::this_thread::sleep_for(milliseconds(c.settle_ms));

    // Common start/end and seeded per-sender phase; no wait-for-ACK in send loop.
    const I64 start=now_us()+1000000;
    const I64 end=start+window_us;
    const I64 deadline=end+I64(c.drain)*1000000;
    SendWorkers workers;
    for (int i=reserved;i<n;++i) {
        attempts[i].reserve(slots);
        lags[i].reserve(slots);
        workers.threads.emplace_back([&,i] {
            std::mt19937 rng(seed+static_cast<unsigned>(i)*131u);
            std::uniform_int_distribution<I64> phase(0,period-1);
            const I64 first=start+phase(rng);
            const std::string room="r"+std::to_string(i/c.room_size);
            for (int s=0;s<slots;++s) {
                const I64 scheduled=first+s*period;
                sleep_until_us(scheduled);
                const std::string data=payload(bytes,seed,i,s);
                const I64 t=now_us();
                if (t>=end) break;
                lags[i].push_back(static_cast<double>(t-scheduled)/1000.0);
                auto id=bots[i]->send_group_message(room,data,true);
                attempts[i].push_back({std::move(id),t});
            }
        });
    }
    if (affected) {
        sleep_until_us(start+I64(c.fault_start)*1000000);
        for (int i=0;i<affected;++i) {
            faults[i].fault=now_us();
            faults[i].restore=faults[i].fault+I64(outage)*1000000;
            // Original client hook: closes TCP and prevents reconnect for outage_ms.
            bots[i]->simulate_abrupt_disconnect(outage*1000);
        }
    }
    sleep_until_us(end);
    workers.join();
    sleep_until_us(deadline);
    // Snapshot counts after stopping all callback producers. Filter late receipts by the fixed deadline.
    std::uint64_t filtered=0,acked=0;
    for (int i=0;i<n;++i) {
        filtered+=bots[i]->duplicate_deliveries_filtered();

    }
    const auto stats=server.stats();
    for (auto& b:bots) b->stop();
    if (proxy) proxy->stop();
    server.stop();

    std::uint64_t attempted=0,expected=0,inwin=0,final=0,raw=0,dups=0,unexpected=0;
    std::uint64_t om=0,og=0,oraw=0,recovered_victims=0;
    std::vector<double> latency,lag,recovery,total_interrupt;
    std::set<std::string> ids;
    std::vector<std::uint64_t> recognized(n,0);
    std::vector<std::uint64_t> vexp(reserved,0), vgot(reserved,0), vraw(reserved,0);
    std::vector<I64> last_missed(reserved,0), first_new(reserved,0);
    for (int i=0;i<n;++i) {
        attempted+=attempts[i].size();
        lag.insert(lag.end(),lags[i].begin(),lags[i].end());
        for (const auto& a:attempts[i]) {
            require(ids.insert(a.id).second, "Non-unique source msg_id");
            auto ack=receivers[i].acknowledgments.find(a.id);
            if (ack!=receivers[i].acknowledgments.end() && ack->second<=deadline) ++acked;
            expected+=c.room_size;
            const int base=(i/c.room_size)*c.room_size;
            for (int r=base;r<base+c.room_size;++r) {
                const bool is_victim=r<affected;
                const bool during=is_victim && a.start>=faults[r].fault && a.start<faults[r].restore;
                if (during) ++vexp[r];
                auto it=receivers[r].received.find(a.id);
                if (it==receivers[r].received.end() || it->second.received>deadline) continue;
                const auto& d=it->second;
                ++recognized[r]; ++final;
                if (d.received<end) ++inwin;
                if (!d.recovered) ++raw;
                if (d.source>0 && d.received>=d.source) latency.push_back((d.received-d.source)/1000.0);
                if (during) {
                    ++vgot[r]; if (!d.recovered) ++vraw[r];
                    last_missed[r]=std::max(last_missed[r],d.received);
                }
                if (is_victim && a.start>=faults[r].restore && d.received>=faults[r].restore) {
                    if (!first_new[r] || d.received<first_new[r]) first_new[r]=d.received;
                }
            }
        }
    }
    for (int r=0;r<n;++r) {
        for (I64 t:receivers[r].duplicate_times) if (t<=deadline) ++dups;
        std::uint64_t seen=0;
        for (const auto& entry:receivers[r].received) if (entry.second.received<=deadline) ++seen;
        if (seen>recognized[r]) unexpected+=seen-recognized[r];
    }
    for (int r=0;r<affected;++r) {
        om+=vexp[r]; og+=vgot[r]; oraw+=vraw[r];
        I64 resume=receivers[r].resume_us;
        bool resumed=resume>=faults[r].restore-2000 && resume<=deadline;
        bool success=resumed && vexp[r]>0 && vgot[r]==vexp[r] && first_new[r]>0;
        double rec=NA,inter=NA;
        if (success) {
            I64 finish=std::max({resume,last_missed[r],first_new[r]});
            rec=std::max(0.0,(finish-faults[r].restore)/1000.0);
            inter=(finish-faults[r].fault)/1000.0;
            ++recovered_victims; recovery.push_back(rec); total_interrupt.push_back(inter);
        }
        if (victim_csv) {
            *victim_csv << seed << ',' << outage << ',' << r << ',' << vexp[r] << ',' << vgot[r] << ',' << vraw[r] << ',' << success;
            cell(*victim_csv,resumed?(resume-faults[r].restore)/1000.0:NA);
            cell(*victim_csv,rec); cell(*victim_csv,inter); *victim_csv << '\n';
        }
    }
    const std::uint64_t planned=static_cast<std::uint64_t>(senders_count)*slots;
    csv << "KB" << kb << ',' << seed << ',' << n << ',' << c.room_size << ',' << bytes << ',' << delay << ',' << outage << ',' << affected
        << ',' << senders_count << ',' << c.rate << ',' << c.duration << ',' << c.drain
        << ',' << planned << ',' << attempted << ',' << (planned-attempted) << ',' << acked << ',' << expected << ',' << inwin
        << ',' << final << ',' << raw << ',' << dups;
    cell(csv,double(inwin)/c.duration); cell(csv,8.0*bytes*inwin/(1e6*c.duration));
    cell(csv,ratio(final,expected)); cell(csv,ratio(raw,expected)); cell(csv,ratio(acked,attempted));
    cell(csv,mean(latency)); cell(csv,percentile(latency,.95));
    csv << ',' << latency.size(); cell(csv,percentile(lag,.95));
    csv << ',' << unexpected << ',' << stats.deduplicated_retries << ',' << filtered << ',' << stats.slow_consumer_drops
        << ',' << om << ',' << og << ',' << oraw;
    cell(csv,ratio(og,om)); csv << ',' << recovered_victims;
    cell(csv,ratio(recovered_victims,affected)); cell(csv,mean(recovery));
    cell(csv,recovery.empty()?NA:*std::max_element(recovery.begin(),recovery.end()));
    cell(csv,mean(total_interrupt)); csv << '\n'; csv.flush();
    if (victim_csv) victim_csv->flush();
    std::cout << "  attempted=" << attempted << "/" << planned << " deliveries=" << final << "/" << expected
              << " in window=" << inwin << " P95=" << percentile(latency,.95) << " ms";
    if (affected) std::cout << " recovered=" << recovered_victims << "/" << affected;
    std::cout << std::endl;
    if (attempted!=planned || unexpected || latency.size()!=final)
        std::cout << "  WARNING: check missed_schedule, unexpected_deliveries, e2e_samples before interpretation.\n";
}
}
int main(int argc,char** argv) {
    net_compat::ScopedHighResTimer timer;
    std::string cfg="configs/benchmark.json", out="results_v2", which="ALL";
    int seed_limit=0;
    try {
        for(int i=1;i<argc;++i) {
            std::string a=argv[i];
            if(a=="--help"||a=="-h") {
                std::cout<<"benchmark [--config configs/benchmark.json] [--kb ALL|1|2|3|4] [--seeds N] [--results-dir results_v2]\n";
                return 0;
            }
            require(i+1<argc,"Missing value for "+a);
            std::string v=argv[++i];
            if(a=="--config")cfg=v; else if(a=="--results-dir")out=v;
            else if(a=="--kb")which=v; else if(a=="--seeds")seed_limit=std::stoi(v);
            else throw std::runtime_error("Unknown option: "+a);
        }
        require(which=="ALL"||which=="1"||which=="2"||which=="3"||which=="4","Invalid --kb");
        Config c=Config::load(cfg);
        require(seed_limit>=0 && seed_limit<=static_cast<int>(c.seeds.size()),"Invalid --seeds");
        if(seed_limit) c.seeds.resize(seed_limit);
        std::filesystem::create_directories(out);
        std::string err;
        require(net_compat::initialize(err),"Socket initialization failed: "+err);
        try {
            for(int kb=1;kb<=4;++kb) {
                if(which!="ALL"&&which!=std::to_string(kb))continue;
                std::string file=out+"/"+file_name(kb);
                std::ofstream f(file);
                require(f.good(),"Cannot write "+file);
                write_header(f);
                std::ofstream vf;
                if(kb==4) {
                    vf.open(out+"/kb4_victims.csv");
                    require(vf.good(),"Cannot write victim CSV");
                    vf<<"seed,outage_sec,victim_index,expected_missed,received_missed,raw_missed,recovered,resume_after_restore_ms,recovery_ms,interruption_ms\n";
                }
                const auto& values=kb==1?c.client_counts:kb==2?c.sizes:kb==3?c.delays:c.outages;
                for(int val:values) for(unsigned seed:c.seeds) run_case(c,kb,val,seed,f,kb==4?&vf:nullptr);
            }
        } catch(...) { net_compat::cleanup(); throw; }
        net_compat::cleanup();
        std::cout<<"Completed. CSVs: "<<out<<std::endl;
        return 0;
    } catch(const std::exception& e) { std::cerr<<"Benchmark failed: "<<e.what()<<std::endl; return 1; }
}
