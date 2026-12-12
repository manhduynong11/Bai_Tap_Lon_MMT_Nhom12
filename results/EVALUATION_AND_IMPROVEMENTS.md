# Nhận Xét Kết Quả Thực Nghiệm, Đánh Giá Hệ Thống & Phương Pháp Cải Thiện (ET4230 – Đề 12)

Tài liệu này tổng hợp phân tích khoa học trực tiếp từ bộ số liệu đo mới trên socket thật (`results/kb1..kb4_*.csv`, 05 seeds `101..105`, tổng `175` lượt chạy độc lập trong `377.8s`) và 04 biểu đồ trong `plots/`.

---

## 1. Nhận Xét Kết Quả Thực Nghiệm (Phân biệt Quan sát vs Giải thích Lý thuyết)

### 1.1. Kịch bản 1 (`kb1_scalability.csv` & `plots/kb1_scalability.png`): Mở rộng tải & Khuếch đại Broadcast
- **Kết quả quan sát:**
  - Tỷ lệ giao tin thành công đạt `100.00 ± 0.00%` trên mọi cấu hình từ `N = 10` đến `N = 200` client đồng thời.
  - Với quy mô phòng `M = 10`, thông lượng phát chiều ra tăng gần tuyến tính từ `2,166.26 ± 175.79 msg/s` (`N = 10`) lên `37,573.72 ± 476.05 msg/s` (`N = 200`), độ trễ trung bình giữ dưới `0.80 ms` (`P95 ≤ 2.29 ms`).
  - Khi tăng quy mô phòng lên `M = 25` (hệ số fan-out gấp `2.5×`), ở `N = 200` thông lượng chiều ra đạt đỉnh **`88,565.30 ± 3,617.63 msg/s`** (`22.14 MB/s` application goodput) và độ trễ `P95` tăng lên `4.24 ± 0.56 ms`.
- **Giải thích lý thuyết mạng:**
  - Mỗi tin nhắn vào phòng có `M` thành viên tạo ra `M` bản sao gửi ra chiều xuống ($R_{\text{out}} = M \cdot R_{\text{in}}$). Nhờ kiến trúc **tách luồng Đọc/Ghi + Per-Client Bounded Outbound Queue + Micro-Batching** (nhả mutex trước khi gọi `send_frame`), Server không bị nghẽn khóa khi đẩy gần `89,000 frames/s`.

### 1.2. Kịch bản 2 (`kb2_payload_nagle.csv` & `plots/kb2_payload_nagle.png`): Cỡ gói, Phân mảnh TCP (`MSS`) & Thuật toán Nagle
- **Kết quả quan sát:**
  - Hiệu suất đóng khung (`framing_efficiency_pct`) tăng đúng theo hàm $\frac{L}{L + \text{Header+Envelope}}$: từ **`22.07%`** tại `64 B` lên `69.38%` (`512 B`), `90.06%` (`2 KiB`), `97.31%` (`8 KiB`) và **`98.64%`** tại `16 KiB`.
  - Goodput ứng dụng tăng mạnh theo cỡ payload: từ `2.34–2.43 Mbps` (`64 B`) lên **`527.11–548.09 Mbps`** (`16 KiB`, tương đương ~11–12 TCP segments `MSS = 1460 B` ghép lại chính xác `100%`).
  - Tại gói nhỏ nhất `64 B`, tắt Nagle (`TCP_NODELAY = 1`) cho độ trễ tốt và ổn định hơn (`Mean = 30.45 ± 0.17 ms`, `P95 = 31.85 ± 0.26 ms`) so với bật Nagle (`Mean = 31.75 ± 2.69 ms`, `P95 = 37.58 ± 13.33 ms`).
- **Giải thích kết quả bất thường (Lý thuyết vs Thực nghiệm):**
  - Dù đường truyền giả lập trong KB2 chỉ đặt `lan_link_delay_ms = 2 ms` (kỳ vọng RTT lý thuyết `≈ 4–6 ms`), độ trễ đo thực tế đạt nền `~30.5 ms` ở cả 2 chế độ. Nguyên nhân là **độ phân giải bộ định thời mặc định của hệ điều hành Windows (`15.625 ms` / tick)**: khi `TcpFaultProxy` gọi `condition_variable::wait_for(2ms)`, OS đánh thức luồng ở nhịp tick kế tiếp (`~15.6 ms` mỗi chiều $\times$ 2 chiều C$\rightarrow$S và S$\rightarrow$C $\approx 31.2\text{ ms}$). Chính độ lượng tử hóa `15.6 ms` này làm mờ bớt khác biệt giữa bật/tắt Nagle ở các cỡ gói lớn `2–16 KiB`.

### 1.3. Kịch bản 3 (`kb3_network_impairment.csv` & `plots/kb3_network_impairment.png`): Suy hao mạng & Khả năng chống mất tin
- **Kết quả quan sát:**
  - Ở `drop_rate = 0%`, `MDR_raw = MDR_final = 100.00%` và `P95 Latency` tăng tuyến tính theo độ trễ 1 chiều giả lập: `1.31 ms` (`0 ms`) $\rightarrow$ `77.55 ms` (`25 ms`) $\rightarrow$ `190.23 ms` (`75 ms`) $\rightarrow$ `373.41 ms` (`150 ms`).
  - Khi tiêm sự cố đứt kết nối `5%` và `15%`, tỷ lệ giao tin ngay lần đầu (`MDR_raw`) sụt nghiêm trọng xuống **`46.86%–68.65%`** (`drop 5%`) và **`35.33%–42.30%`** (`drop 15%`).
  - Nhờ cơ chế tự động kết nối lại (`SESSION_RESUME` + `SYNC_BATCH` + `Outbox Retry` + khử trùng `msg_id`), tỷ lệ giao tin cuối cùng (`MDR_final`) phục hồi về **`99.18%–100.00%`** với **`duplicate_rate_pct = 0.00 ± 0.00%`** trên toàn bộ 60 lượt đo.
- **Giải thích phần hụt nhỏ `< 0.9%` tại `drop = 15%`, `delay = 75–150 ms`:** Một số rất ít client gặp chuỗi đứt kết nối liên tiếp khiến `Exponential Backoff` dãn thời gian chờ vượt quá cửa sổ chờ `wait_for_ack(6000 ms)` của bài đo.

### 1.4. Kịch bản 4 (`kb4_heartbeat_recovery.csv` & `plots/kb4_heartbeat_recovery.png`): Phát hiện Half-Open TCP & Đánh đổi Heartbeat
- **Kết quả quan sát:**
  - Với lỗi `abrupt_rst`, hệ điều hành báo lỗi socket tức thì nên `T_detect = 1.00 ± 0.00 ms` bất kể cấu hình Heartbeat.
  - Với lỗi `half_open_blackhole` (cắt đường truyền âm thầm không gửi `FIN`/`RST`), thời gian phát hiện tỷ lệ thuận tuyến tính với `T_to`: **`819.67 ± 13.92 ms`** (`T_to = 900 ms`), **`1,695.67 ± 14.79 ms`** (`1800 ms`), và **`3,465.80 ± 39.91 ms`** (`3600 ms`).
  - Thời gian khôi phục phiên & đồng bộ bù (`T_recover`) chỉ từ `56–73 ms` (`MDR_final = 100.00 ± 0.00%`, `Duplicate = 0.00%`), trong khi chi phí gói điều khiển `PING` giảm nghịch biến từ `25.60 frames/s` (`T_hb = 300 ms`) xuống `12.13` (`600 ms`) và `7.07 frames/s` (`1200 ms`).
- **Giải thích sai lệch nhỏ so với lý thuyết `[T_to, T_to + T_hb]`:** `T_detect` thực đo thấp hơn `T_to` khoảng `80–135 ms` vì trước thời điểm kích hoạt Blackhole đã có khoảng thời gian nhàn rỗi nhẹ (~100 ms) kể từ gói cuối cùng nhận từ victim, nên bộ đếm `idle_ms` của Watchdog đã tích lũy sẵn trước đó.

---

## 2. Đánh Giá Tổng Thể Hệ Thống

### Điểm mạnh đạt được
1. **Đúng bản chất Mạng máy tính & Hệ thống thực tế:** Raw TCP Winsock2, 4-byte Big-Endian Framing + `CRC-32`, tách luồng Đọc/Ghi + Bounded Outbound Queue chống Slow Consumer, Salted SHA-256 + Room RBAC, Heartbeat phát hiện Half-Open TCP và đảm bảo *Effectively-Once Delivery* (`0%` tin trùng).
2. **Tái lập khoa học & Tính tin cậy cao:** 100% kiểm thử đơn vị/tích hợp (`test_framing`, `test_system`) đạt `PASS`; 175 lượt chạy benchmark trên socket thật có độ lệch chuẩn thấp và giải thích khớp lý thuyết.
3. **Trải nghiệm Demo hoàn thiện:** Giao diện CLI có gợi ý `/` + `Tab` autocomplete cho lệnh/phòng/user, chống tin nhắn chen ngang dòng đang gõ và có sẵn lệnh `/disconnect_sim`.

### Hạn chế hiện tại (Cần trình bày trung thực trong Báo cáo)
1. **Mô hình `2 thread / client` (Thread-per-connection):** Chạy rất tốt tới ~200–500 client, nhưng ở quy mô hàng chục nghìn kết nối đồng thời sẽ tốn bộ nhớ stack và chi phí chuyển ngữ cảnh CPU hơn mô hình Event-driven (`IOCP` / `epoll`).
2. **Đo thực nghiệm hiện chạy trên Loopback + TCP Proxy:** `TcpFaultProxy` hoạt động ở tầng Transport (Layer 4) với độ phân giải timer mặc định Windows (`15.6 ms`), chưa mô phỏng được rớt gói IP đơn lẻ (Layer 3 packet loss gây TCP Retransmission) và chưa có bộ dữ liệu đối chứng trên 2 máy LAN thật.
3. **Gửi khung làm 2 syscall & Chưa có TLS/E2EE:** `protocol::send_frame` gọi `send_all` 2 lần (header rồi payload); dữ liệu truyền dạng bản rõ JSON (phù hợp bắt gói Wireshark học thuật nhưng hệ thống thực tế cần bọc TLS 1.3).

---

## 3. Phương Pháp Cải Thiện Đề Xuất (Ưu tiên theo Mức độ Tác động)

| Ưu tiên | Hạng mục cải thiện | Cách thực hiện cụ thể | Lợi ích mang lại |
| :---: | :--- | :--- | :--- |
| **P1 (Cấp bách cho nộp bài)** | **Bổ sung chế độ đo 2 máy LAN thật (`--remote-host`) & Bắt gói Wireshark `.pcapng`** | Thêm tham số `--remote-host <IP> --remote-port 9000` vào `src/benchmark.cpp`, chạy thực tế giữa 2 laptop cùng Wi-Fi/LAN và lưu trace vào `demo/lan_2hosts.pcapng`. | Đáp ứng trọn vẹn quy định bắt buộc Mục II và có bảng đối chứng *Loopback vs LAN thật* trong báo cáo. |
| **P1 (Cấp bách cho nộp bài)** | **Hoàn thiện `report/` (Báo cáo 15–25 trang, Slide, Bảng phân công 5 TV) & Script đóng gói ZIP** | Viết báo cáo đầy đủ 9 phần theo Mục III từ số liệu trên; tạo `scripts/package_submission.ps1` loại bỏ `build/`, `.venv/`, `data/`, `.git/`. | Hoàn tất 30% điểm Báo cáo & Checklist Mục VII. |
| **P2 (Tối ưu Mạng & Đo đạc)** | **Gộp 1 buffer gửi trong `protocol::send_frame` & tăng độ phân giải timer proxy (`timeBeginPeriod(1)`)** | Ghép `[4B Length + Payload]` vào 1 buffer liên tục trước khi gọi `send_all` (giảm 50% syscall, tránh bẫy write-write-read của Nagle); dùng `timeBeginPeriod(1)` (`-lwinmm`) hoặc spin-wait cuối trong `fault_proxy.hpp`. | Loại bỏ nhiễu lượng tử `15.6 ms` của Windows ở KB2, giúp tách bạch cực rõ hiệu ứng Nagle trên gói nhỏ `64 B`. |
| **P3 (Mở rộng Production)** | **Chuyển sang `WSAPoll` / `IOCP` + Nén `zlib` + Bọc TLS 1.3** | Thay mô hình 2 thread/client bằng I/O Multiplexing (`IOCP` trên Windows) kết hợp Thread Pool xử lý logic; bổ sung tùy chọn `--tls` (OpenSSL/Schannel). | Mở rộng lên >10.000 kết nối đồng thời và bảo mật đường truyền chuẩn thực tế. |
