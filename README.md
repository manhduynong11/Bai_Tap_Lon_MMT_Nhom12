# ET4230 – Đề 12: Ứng Dụng Chat Đa Người Dùng Qua Socket (`ETChat/1.0`)

Dự án Bài tập lớn học phần **Mạng máy tính (ET4230 – Bản cập nhật 10/2026)** thực hiện **Đề 12: Ứng dụng chat đa người dùng qua socket** trên nền tảng **C++17 + Winsock2** (tương thích chéo POSIX), thiết kế theo kiến trúc hệ thống phân tán thực tế:

- **TCP Length-Prefixed Framing (`[4-byte Big-Endian Length] + [UTF-8 JSON Envelope]`):** Chống dính gói (TCP coalescing) và phân mảnh gói (TCP fragmentation khi vượt ngưỡng `MSS = 1460 B`), kèm kiểm tra toàn vẹn **`CRC-32`** tầng ứng dụng.
- **Server đa luồng chống nghẽn Slow Consumer:** Tách biệt luồng đọc/ghi kết hợp **Per-Client Bounded Outbound Queue (`max = 1024` frames)** và cơ chế **Backpressure**.
- **Bảo mật & Phân quyền RBAC:** Băm mật khẩu bằng **Salted Iterated SHA-256**, cấp `session_token` 128-bit, phân quyền phòng chat (`OWNER` / `ADMIN` / `MEMBER` + `SYS_ADMIN`) hỗ trợ phòng kín (`private`), `INVITE`, `KICK`, `MUTE` / `UNMUTE`, `SET_ADMIN`, `REVOKE_ADMIN`.
- **Chịu lỗi mạng & Khôi phục phiên tự động:** Phát hiện kết nối nửa mở (**Half-Open TCP**) bằng **Application Heartbeat (`PING`/`PONG`)**, giữ phiên trong `Grace Period (60s)`, chống nhân đôi tin bằng **Idempotency Cache (`msg_id` + `SERVER_ACK`)**, tự động kết nối lại với **Exponential Backoff + Jitter** và đồng bộ bù tin nhắn nhỡ qua **`SESSION_RESUME` $\rightarrow$ `SYNC_BATCH` (`seq`)**.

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
# Bước 1: Chạy thực nghiệm tự động trên socket thật cho cả 4 kịch bản x 5 seeds (101..105)
.\build\benchmark.exe --kb ALL --seeds 5 --results-dir results

# (Hoặc chạy nhanh kịch bản nhỏ trong lúc bảo vệ, ví dụ chỉ KB1 với 3 seeds:
#  .\build\benchmark.exe --kb 1 --seeds 3 --results-dir results)

# Bước 2: Tạo môi trường Python (lần đầu) và vẽ toàn bộ biểu đồ có Error Bars (±1 SD)
python -m venv .venv
.\.venv\Scripts\pip install matplotlib pandas
.\.venv\Scripts\python .\plots\plot.py
```

Kết quả sinh ra gồm:
- Dữ liệu thô: `results/kb1_scalability.csv`, `results/kb2_payload_nagle.csv`, `results/kb3_network_impairment.csv`, `results/kb4_heartbeat_recovery.csv` và bảng tổng hợp `results/SUMMARY_STATS.md`.
- Biểu đồ khoa học: `plots/kb1_scalability.png`, `plots/kb2_payload_nagle.png`, `plots/kb3_network_impairment.png`, `plots/kb4_heartbeat_recovery.png`.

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
  1. J. F. Kurose, K. W. Ross, *Computer Networking: A Top-Down Approach*, 8th Edition, Pearson.
  2. W. R. Stevens, B. Fenner, A. M. Rudoff, *UNIX Network Programming, Volume 1: The Sockets Networking API*, 3rd Edition.
  3. Microsoft Docs, *Windows Sockets 2 (Winsock) Reference* (`winsock2.h`, `TCP_NODELAY`, `SO_LINGER`, `SO_RCVTIMEO`).
  4. RFC 896 (J. Nagle, *Congestion Control in IP/TCP Internetworks*) & RFC 6234 (*US Secure Hash Algorithms SHA-256*).
