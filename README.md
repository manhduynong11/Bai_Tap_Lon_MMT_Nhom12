# ET4230 – Đề 12: Ứng Dụng Chat Đa Người Dùng Qua Socket (`ETChat/1.0`)

Dự án Bài tập lớn học phần **Mạng máy tính (ET4230 – Bản cập nhật 10/2026)** thực hiện **Đề 12: Ứng dụng chat đa người dùng qua socket** trên nền tảng **C++17 + Winsock2** (tương thích chéo POSIX), thiết kế theo kiến trúc hệ thống phân tán thực tế:

- **TCP Length-Prefixed Framing (`[4-byte Big-Endian Length] + [UTF-8 JSON Envelope]`):** Gửi nguyên khối 1 buffer (header + payload) chống dính gói (TCP coalescing), chịu trễ giữa khung (`mid-frame stall tolerance 5s`) chống cắt gói (TCP fragmentation), kèm kiểm tra toàn vẹn **`CRC-32`** tầng ứng dụng.
- **Server đa luồng chống nghẽn Slow Consumer:** Tách biệt luồng đọc/ghi kết hợp **Per-Client Bounded Outbound Queue (`max = 1024` frames)**, cơ chế **Backpressure**, đóng socket an toàn không race condition và thu hồi luồng worker đã kết thúc (`reap_finished_workers`).
- **Bảo mật & Phân quyền RBAC:** Băm mật khẩu bằng **Salted Iterated SHA-256 (10.000 vòng, mặc định trong `configs/server.json`)**, cấp `session_token` 128-bit, phân quyền phòng chat (`OWNER` / `ADMIN` / `MEMBER` + `SYS_ADMIN`) hỗ trợ phòng kín (`private`), `INVITE`, `KICK`, `MUTE` / `UNMUTE`, `SET_ADMIN`, `REVOKE_ADMIN`.
- **Chịu lỗi mạng & Khôi phục phiên tự động hai chiều:** Phát hiện kết nối nửa mở (**Half-Open TCP**) bằng **Application Heartbeat (`PING`/`PONG`)** có Watchdog ở **cả Server và Client**, giữ phiên trong `Grace Period (60s)`, chống nhân đôi tin bằng **Idempotency Cache (`msg_id` + `SERVER_ACK`)**, tự động kết nối lại với **Exponential Backoff + Jitter** và đồng bộ bù nghiêm ngặt theo thứ tự `RESUME_OK -> SYNC_BATCH -> live`.

---

## 1. Môi trường & Công cụ

- **Hệ điều hành:** Windows 10/11 (64-bit).
- **Trình biên dịch C++:** MinGW-W64 `g++` hỗ trợ `C++17` (đã kiểm chứng trên `g++ 12.1.0`) + thư viện hệ thống `ws2_32` (Winsock 2.2).
- **Thư viện JSON:** `nlohmann/json` (`src/json.hpp`, header-only, đi kèm sẵn).
- **Python 3.10+:** Chỉ dùng cho `plots/plot.py` (`pandas`, `matplotlib`) để xuất đồ thị và bảng thống kê từ dữ liệu đo thực tế `results/*.csv`.

---

## 2. Hướng dẫn Biên dịch & Kiểm thử Nhanh

Mở **PowerShell** tại thư mục gốc của repository:

```powershell
# 1. Biên dịch toàn bộ 6 chương trình thực thi vào thư mục build/
powershell -ExecutionPolicy Bypass -File .\scripts\build_all.ps1

# Hoặc biên dịch lẻ từng file theo chuẩn:
# g++ -std=c++17 -O2 src/server.cpp -o build/server.exe -lws2_32

# 2. Chạy kiểm thử Framing (Mốc 1: 50 gói ngắn dính nhau + gói lớn 16 KiB)
.\build\test_framing.exe

# 3. Chạy kiểm thử Tích hợp Hệ thống (SHA-256, CRC32, Auth, RBAC, Dedup, Half-Open & Delta Sync)
.\build\test_system.exe
```

---

## 3. Hướng dẫn Chạy Ứng dụng (Cùng máy hoặc Đa máy qua LAN)

### 3.1. Khởi động Chat Server (trên Máy A, ví dụ IP LAN `192.168.1.10`)
```powershell
.\build\server.exe --config configs/server.json --host 0.0.0.0 --port 9000
```

### 3.2. Khởi động nhiều Chat Client (trên Máy B, Máy C hoặc nhiều cửa sổ Terminal)
```powershell
# Cửa sổ Client 1 (tự đăng ký & đăng nhập nhanh)
.\build\client.exe --host 192.168.1.10 --port 9000 --user alice --pass 123456 --register

# Cửa sổ Client 2
.\build\client.exe --host 192.168.1.10 --port 9000 --user bob --pass 123456 --register
```

Các lệnh tương tác tiêu biểu trong `client.exe`:
- `/users` hoặc `/users general`: Xem danh sách thành viên kèm trạng thái `ONLINE` / `RECONNECTING` / `OFFLINE` và vai trò RBAC.
- `/create nhom12 private` $\rightarrow$ `/invite nhom12 bob` $\rightarrow$ `/promote nhom12 bob` $\rightarrow$ `/mute nhom12 charlie 30` $\rightarrow$ `/kick nhom12 charlie`.
- `/dm bob Xin chao rieng!`: Nhắn riêng 1-1.
- `/ping`: Đo độ trễ RTT tầng ứng dụng trực tiếp.
- `/disconnect_sim 6`: Ngắt cưỡng bức kết nối TCP (`RST`) trong 6 giây để trình diễn khả năng tự động `SESSION_RESUME` + đồng bộ bù tin nhắn nhỡ (`[SYNCED]`) + xả hàng đợi Outbox.

*(Chi tiết kịch bản demo 2 máy và cách bắt gói Wireshark xem tại [`demo/DEMO_2_MAY_VA_WIRESHARK.md`](demo/DEMO_2_MAY_VA_WIRESHARK.md)).*

---

## 4. Tái lập Toàn bộ 04 Kịch bản Thực nghiệm & Vẽ Biểu đồ (5 Seeds)

```powershell
# Bước 1: Chạy thực nghiệm tự động trên socket thật (đọc tham số từ configs/benchmark.json)
.\build\benchmark.exe --config configs/benchmark.json --kb ALL --seeds 5 --results-dir results

# (Tùy chọn chạy nhanh 1 kịch bản khi bảo vệ:
#  .\build\benchmark.exe --config configs/benchmark.json --kb 1 --seeds 3 --results-dir results)

# (Tùy chọn đo thực tế giữa 2 máy LAN cho KB1/KB2 khi Máy A đang chạy server.exe:
#  .\build\benchmark.exe --config configs/benchmark.json --kb 2 --seeds 3 --remote-host 192.168.1.10 --remote-port 9000)

# Bước 2: Tạo môi trường Python (lần đầu) và vẽ toàn bộ biểu đồ có Error Bars (±1 SD)
python -m venv .venv
.\.venv\Scripts\pip install matplotlib pandas
.\.venv\Scripts\python .\plots\plot.py
```

Kết quả sinh ra gồm:
- Dữ liệu thô: `results/kb1_scalability.csv`, `results/kb2_payload_nagle.csv`, `results/kb3_network_impairment.csv`, `results/kb4_heartbeat_recovery.csv` và bảng tổng hợp `results/SUMMARY_STATS.md`.
- Biểu đồ khoa học: `plots/kb1_scalability.png`, `plots/kb2_payload_nagle.png`, `plots/kb3_network_impairment.png`, `plots/kb4_heartbeat_recovery.png`.

### 4.1. Cấu hình Môi trường Đo & Công thức Chỉ tiêu

- **Môi trường kiểm thử thực tế:**
  - Hệ điều hành: Windows 11 (`Microsoft Windows NT 10.0.26200.0`, 64-bit).
  - CPU: `Intel64 Family 6 Model 141 Stepping 1` (12 logical processors).
  - Trình biên dịch C++: MinGW-W64 `g++ 12.1.0` (`-std=c++17 -O2 -Wall -Wextra -lws2_32`), Winsock 2.2; tự động nạp động `winmm.dll` (`timeBeginPeriod(1)`) trong `benchmark.exe` và `fault_proxy.exe` để đạt độ phân giải timer `1 ms`.
  - Môi trường Python phân tích/vẽ đồ thị: `Python 3.14.0`, `pandas 3.1.2`, `matplotlib 3.11.2`.
- **Công thức tính các chỉ tiêu chính:**
  - **Thông lượng chiều ra (`outbound_throughput_mps`, msg/s):** $R_{\text{out}} = N_{\text{delivered}} / T_{\text{run}}$ (trong đó $T_{\text{run}}$ đo bằng `std::chrono::steady_clock`).
  - **Application Goodput (`goodput_kbps` / `goodput_mbps`):** $G_{\text{KB/s}} = (N_{\text{delivered}} \cdot L_{\text{payload}}) / (1024 \cdot T_{\text{run}})$ và $G_{\text{Mbps}} = (8 \cdot N_{\text{delivered}} \cdot L_{\text{payload}}) / (10^6 \cdot T_{\text{run}})$.
  - **Hiệu suất đóng khung (`framing_efficiency_pct`, %):** $\eta = 100 \times L_{\text{payload}} / (4 + L_{\text{json\_envelope}})$.
  - **Tỷ lệ giao tin (`mdr_raw_pct`, `mdr_final_pct`, %):** $\text{MDR}_{\text{raw}} = 100 \times N_{\text{first\_try}} / N_{\text{expected}}$; $\text{MDR}_{\text{final}} = 100 \times (N_{\text{final}} - N_{\text{app\_dup}}) / N_{\text{expected}}$.
  - **Tỷ lệ trùng tin ứng dụng (`duplicate_rate_pct`, %):** $D = 100 \times N_{\text{app\_dup}} / \max(1, N_{\text{final}})$ (đo trực tiếp theo cặp `(bot, scope, seq)` và kèm 2 cột độc lập `server_dedup_hits`, `client_filtered_dups`).
  - **Thời gian phát hiện lỗi (`detect_time_mean_ms`, ms):** Khoảng thời gian đơn điệu từ lúc tiêm sự cố (`fault_injected_us`) tới khi observer nhận `PRESENCE_EVENT (status="RECONNECTING")`.
  - **Thời gian khôi phục (`recover_time_mean_ms`, ms):** Khoảng thời gian từ lúc mở lại mạng tới khi `SESSION_RESUME` nhận `RESUME_OK`.
  - **Chi phí Heartbeat chuẩn hóa (`pings_per_conn_sec`):** Tổng gói `PING` do Server phát chia cho tích phân kết nối hoạt động (`active_connections × dt_s`) trong cửa sổ đo.

---

## 5. Cấu trúc Thư mục & Phân công 05 Thành viên

| Thành viên | Phụ trách kỹ thuật & Mã nguồn chính |
| :--- | :--- |
| **Thành viên 1** | Đặc tả giao thức `PROTOCOL.md`, tương thích socket `src/net_compat.hpp`, đóng khung 4-byte + `CRC32` `src/protocol.hpp`, `src/test_framing.cpp`, phân tích gói tin Wireshark (`.pcapng`). |
| **Thành viên 2** | Lõi Server đa luồng `src/server_engine.hpp`, `src/server.cpp`, hàng đợi gửi giới hạn & Backpressure, Heartbeat Watchdog phát hiện Half-Open TCP & Grace Period. |
| **Thành viên 3** | Băm mật khẩu `src/crypto_utils.hpp`, xác thực & phân quyền RBAC `src/auth_rbac.hpp`, định tuyến nhóm/DM + khử trùng `msg_id` + đồng bộ `seq` `src/chat_router.hpp`, lưu trữ WAL `src/storage.hpp`. |
| **Thành viên 4** | Lõi Client tự phục hồi `src/client_core.hpp` (Exponential Backoff + Jitter, Outbox retry), giao diện gợi ý `/` + `Tab` `src/console_ui.hpp` & `src/client.cpp`, kiểm thử tích hợp `src/test_system.cpp` và vận hành Demo đa máy. |
| **Thành viên 5** | Bộ giả lập lỗi mạng `src/fault_proxy.hpp` / `src/fault_proxy.cpp`, công cụ đo `src/benchmark.cpp`, xử lý thống kê & vẽ đồ thị `plots/plot.py`. |

---

## 6. Khai báo Công cụ & Tài liệu Tham khảo

- **Thư viện mã nguồn mở kế thừa:** `src/json.hpp` sử dụng thư viện [nlohmann/json](https://github.com/nlohmann/json) (MIT License).
- **Khai báo sử dụng AI hỗ trợ:** Nhóm có sử dụng trợ lý AI làm công cụ hỗ trợ rà soát kiến trúc, gợi ý mẫu mã nguồn và script vẽ biểu đồ; toàn bộ cơ chế giao thức, mã nguồn, bài kiểm thử và số liệu đo thực tế trên socket đều được nhóm kiểm tra, biên dịch, chạy thực nghiệm thực tế và chịu trách nhiệm bảo vệ.
- **Tài liệu tham khảo chính:**
  1. Giáo trình / Bài giảng học phần *Mạng máy tính (ET4230)*, Trường Điện – Điện tử, Đại học Bách khoa Hà Nội.
  2. J. F. Kurose, K. W. Ross, *Computer Networking: A Top-Down Approach*, 8th Edition, Pearson.
  3. W. R. Stevens, B. Fenner, A. M. Rudoff, *UNIX Network Programming, Volume 1: The Sockets Networking API*, 3rd Edition.
  4. Microsoft Docs, *Windows Sockets 2 (Winsock) Reference* (`winsock2.h`, `TCP_NODELAY`, `SO_LINGER`, `SO_RCVTIMEO`).
  5. RFC 9293 (*Transmission Control Protocol (TCP)*), RFC 896 (J. Nagle, *Congestion Control in IP/TCP Internetworks*) & RFC 6234 (*US Secure Hash Algorithms SHA-256*).
