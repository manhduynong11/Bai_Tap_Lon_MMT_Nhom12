# Nhận Xét Kết Quả Thực Nghiệm, Đánh Giá Hệ Thống & Giới Hạn Mô Hình (ET4230 – Đề 12)

Tài liệu này tổng hợp phân tích khoa học trực tiếp từ bộ số liệu đo mới nhất trên socket thật (`results/kb1..kb4_*.csv`, 05 seeds `101..105`, tổng `175` lượt chạy độc lập; **KB1/KB2/KB4** và bản cập nhật **KB3** sau khi sửa triệt để race condition gửi lặp trong `client_core.hpp`) cùng 04 biểu đồ trong `plots/`.

---

## 1. Nhận Xét Kết Quả Thực Nghiệm (Phân biệt Quan sát vs Giải thích Lý thuyết vs Giới hạn)

### 1.1. Kịch bản 1 (`kb1_scalability.csv` & `plots/kb1_scalability.png`): Mở rộng tải & Khuếch đại Broadcast
- **Kết quả quan sát:**
  - Tỷ lệ giao tin thành công đạt **`100.00 ± 0.00%`** trên toàn bộ `7` cấu hình từ `N = 10` đến `N = 200` client đồng thời (`duration_sec = 0.251–0.339 s`).
  - Với quy mô phòng `M = 10`, thông lượng phát chiều ra tăng từ `2,326.87 ± 79.81 msg/s` (`N = 10`, `581.72 KB/s`) lên `38,531.20 ± 1,174.23 msg/s` (`N = 200`, `9,632.80 KB/s`), độ trễ trung bình `0.29–0.66 ms` (`P95 = 0.40–1.43 ms`).
  - Với quy mô phòng `M = 25`, tại `N = 200` thông lượng chiều ra đạt **`93,793.48 ± 4,493.06 msg/s`** (`23,448.37 ± 1,123.27 KB/s` application goodput), độ trễ trung bình `1.28 ± 0.09 ms` (`P95 = 3.76 ± 0.60 ms`).
- **Giải thích lý thuyết & Giới hạn phương pháp:**
  - Mỗi tin nhắn vào phòng `M` thành viên tạo ra `M` bản sao chiều xuống ($R_{\text{out}} = M \cdot R_{\text{in}}$). Nhờ tách luồng Đọc/Ghi + Bounded Outbound Queue + Micro-Batching, hệ thống không rớt gói nào trong dải tải khảo sát.
  - **Lưu ý trung thực:** Trong KB1, mỗi client nghỉ `15–45 ms` giữa các lần gửi nên tốc độ phát đầu vào mỗi client giữ ổn định khoảng `17.69–23.94 msg/s`. Vì vậy đường cong gần tuyến tính phản ánh hệ số nhân tải `N × M` **chưa chạm ngưỡng bão hòa CPU/mạng tối đa của Server**; cần đánh giá riêng kịch bản flood không nghỉ nếu muốn xác định trần công suất.

### 1.2. Kịch bản 2 (`kb2_payload_nagle.csv` & `plots/kb2_payload_nagle.png`): Cỡ thông điệp, Hiệu suất Đóng khung & Thuật toán Nagle
- **Kết quả quan sát:**
  - Hiệu suất đóng khung (`framing_efficiency_pct`, tính chính xác từ kích thước frame thực tế trên dây) tăng từ **`22.07%`** (`64 B`) lên **`69.38%`** (`512 B`), **`90.06%`** (`2 KiB`), **`97.31%`** (`8 KiB`) và **`98.64%`** (`16 KiB`).
  - Thông lượng khung (`outbound_throughput_mps`) giữ gần như không đổi quanh **`3,658.62–4,922.68 msg/s`** ở mọi cỡ payload (do bị chi phối bởi nhịp gửi `15–35 ms`), nên Goodput ứng dụng tăng tỷ lệ thuận theo cỡ gói từ `2.40–2.49 Mbps` (`64 B`) lên **`507.12–537.38 Mbps`** (`16 KiB`).
  - Độ trễ trung bình nằm quanh **`30.83–38.08 ms`** (P95 `31.80–54.09 ms`) ở cả hai chế độ `TCP_NODELAY = 0` và `TCP_NODELAY = 1`.
- **Giải thích bất thường & Giới hạn mô hình:**
  - **Không kết luận có lợi thế thống kê của Nagle trong phép đo loopback này:** Tại `64 B`, `TCP_NODELAY = 1` cho trung bình `30.83 ± 0.17 ms` so với `TCP_NODELAY = 0` là `33.58 ± 3.77 ms` (do 2 seed ngoại lai ~`37.5–37.9 ms`), nhưng ở các cỡ `512 B–16 KiB`, chiều chênh lệch đảo ngược và độ lệch chuẩn lớn (`±6–8 ms`).
  - **Nguyên nhân kỹ thuật:** (1) `protocol::send_frame` đã gộp header 4B + payload vào **1 buffer liên tục** nên tránh bẫy write-write-read kích hoạt Nagle; (2) dù đã bật `ScopedHighResTimer(1)` (`timeBeginPeriod(1)` qua `winmm.dll`), `std::condition_variable::wait_for` của MinGW-W64 `winpthreads` trên Windows vẫn có nền lượng tử hóa ~`15.6 ms` mỗi chiều proxy (2 chặng $\approx 31\text{ ms}$, ngoại lai tại bội số `46 ms`, `62 ms`); (3) **Windows Loopback có MTU ~64 KB** nên gói `16 KiB` chỉ thực sự bị phân mảnh theo `MSS = 1460 B` khi chạy qua mạng LAN/Wi-Fi thật (xem cờ `--remote-host` trong `demo/DEMO_2_MAY_VA_WIRESHARK.md`).

### 1.3. Kịch bản 3 (`kb3_network_impairment.csv` & `plots/kb3_network_impairment.png`): Suy hao mạng, Khôi phục & Bằng chứng Khử trùng
- **Kết quả quan sát:**
  - Khi **`drop_rate = 0%`**: `MDR_raw = MDR_final = 100.00 ± 0.00%`, **`server_dedup_hits = 0.00 ± 0.00`** trên toàn bộ `20/20` lượt chạy (chứng minh không phát sinh gửi lặp giả sau khi sửa race condition giữa `enqueue_or_transmit_reliable` và `supervisor_loop`). Độ trễ `P95` tăng tuyến tính theo độ trễ 1 chiều: `0.55 ms` (`0 ms`) → `75.90 ms` (`25 ms`) → `189.16 ms` (`75 ms`) → `360.00 ms` (`150 ms`).
  - Khi tiêm sự cố đứt kết nối đột ngột (`5%` và `15%` theo xác suất TCP RST trên khối dữ liệu chiều C→S trong giai đoạn tải):
    - Tỷ lệ giao tin ngay lần đầu (`MDR_raw`) sụt xuống **`67.09–85.27%`** (`drop 5%`) và **`40.00–62.99%`** (`drop 15%`).
    - Sau khi tự động kết nối lại (`SESSION_RESUME` + `SYNC_BATCH` + `Outbox Retry`), tỷ lệ giao tin cuối cùng (`MDR_final`) phục hồi lên **`99.90–100.00%`** trên trung bình mọi cấu hình (giá trị thấp nhất trong cả `60` lượt chạy là **`99.609%`**, với `13/60` lượt hụt rất nhỏ `< 0.4%` do chạm biên cửa sổ chờ `5.0 s`).
  - **Bằng chứng định lượng khử trùng thực tế:** Trong `40` lượt chạy có lỗi (`drop > 0`), **Server đã chủ động chặn và khử trùng tổng cộng `451` bản tin gửi lại** (`server_dedup_hits` tăng đều từ `2.80 ± 1.48` lên `15.00 ± 4.06` ở `drop 5%`, và từ `5.40 ± 2.07` lên `20.40 ± 2.41` ở `drop 15%`). Trong khi đó, tỷ lệ trùng tin mà ứng dụng đích nhìn thấy (`duplicate_rate_pct`, kiểm tra trực tiếp theo từng `(bot, scope, seq)`) là **`0.00 ± 0.00%`** (`client_filtered_dups = 0.00 ± 0.00`).
- **Giới hạn mô hình:** `TcpFaultProxy` hoạt động ở tầng Transport (TCP RST theo khối dữ liệu chiều C→S), chưa mô phỏng mất gói IP đơn lẻ (Layer 3), và pha khôi phục cuối diễn ra sau khi tắt xác suất đứt (`drop_prob = 0`).

### 1.4. Kịch bản 4 (`kb4_heartbeat_recovery.csv` & `plots/kb4_heartbeat_recovery.png`): Phát hiện Half-Open TCP & Đánh đổi Heartbeat
- **Kết quả quan sát:**
  - Với **`abrupt_rst`** (hệ điều hành báo lỗi socket ngay), đo ở độ phân giải micro giây cho `T_detect = 0.66–0.74 ms` (dải thực đo `0.57–0.89 ms`, **không còn** bị chặn dưới `1.00 ms` như bản cũ).
  - Với **`half_open_blackhole`** (chặn cả 2 chiều mà không gửi `FIN`/`RST`, pha tiêm lỗi ngẫu nhiên theo seed trong `[0, T_hb]`):
    - `T_hb / T_to = 300 / 900 ms`: `T_detect = 880.04 ± 120.59 ms`, `pings_per_conn_sec = 2.66 ± 0.09`.
    - `T_hb / T_to = 600 / 1800 ms`: `T_detect = 1,615.44 ± 233.87 ms`, `pings_per_conn_sec = 1.27 ± 0.08`.
    - `T_hb / T_to = 1200 / 3600 ms`: `T_detect = 2,746.07 ± 277.91 ms`, `pings_per_conn_sec = 0.71 ± 0.00`.
    - `MDR_final = 100.00 ± 0.00%`, `duplicate_rate_pct = 0.00 ± 0.00%` và `T_recover ≈ 94–111 ms` (phụ thuộc vào backoff phía client, **không** phụ thuộc `T_hb`).
- **Đối chiếu lý thuyết:**
  - Dải lý thuyết chính xác cho thời gian phát hiện kết nối nửa mở phía Server là **`[T_to - T_hb, T_to + 100 ms]`** (vì `last_recv_steady_ms` được cập nhật mỗi lần nhận `PONG` với pha $\phi \in [0, T_{\text{hb}})$ và Watchdog kiểm tra mỗi `100 ms`). Toàn bộ **3/3 điểm thực đo đều nằm gọn trong dải lý thuyết** (`plots/kb4_heartbeat_recovery.png`, KB4-A).
  - Biểu đồ KB4-B thể hiện đúng sự đánh đổi kỹ thuật: tăng chu kỳ `T_hb` từ `300 ms` lên `1200 ms` giúp **giảm ~3.75× chi phí `PING` chuẩn hóa** (`2.66 → 0.71 gói/kết nối/s`), đổi lại **tăng ~3.12× thời gian phát hiện kết nối chết** (`880 → 2,746 ms`).
  - *Cải tiến đã hoàn tất ở mã nguồn:* Client hiện cũng đã có **Client-Side Heartbeat Watchdog** (`client_heartbeat_timeout_ms`, kiểm chứng tự động ở Test 4b trong `src/test_system.cpp`) giúp cả 2 đầu đều tự thoát khỏi trạng thái Half-Open TCP.

---

## 2. Đánh Giá Tổng Thể & Các Hạng Mục Đã Khắc Phục Kỹ Thuật

1. **Đã đồng bộ & kiểm chứng toàn bộ 6 tệp thực thi** với `g++ -std=c++17 -O2 -Wall -Wextra -lws2_32` (**0 cảnh báo**) và vượt qua 100% bài test (`test_framing.exe` + 4 nhóm tích hợp trong `test_system.exe`).
2. **Đã khắc phục các lỗi kỹ thuật cốt lõi:**
   - Gộp 1 buffer gửi (`send_frame`) và thêm chịu trễ giữa khung `5000 ms` trong `recv_all`.
   - Sửa race condition đóng socket ở cả Server và Client; bổ sung thu hồi thread worker (`reap_finished_workers`) và đảm bảo thứ tự nghiêm ngặt `RESUME_OK → SYNC_BATCH → live`.
   - Loại bỏ luồng detached trong `simulate_abrupt_disconnect`, sửa FIFO eviction cho `acked_ids_`, hỗ trợ `send_and_wait_reply` đa luồng, sửa luồng `logout() → login()` tức thì và bổ sung Watchdog phía Client.
   - Đồng bộ SHA-256 lên `10.000` vòng ở cả code, `configs/server.json` và tài liệu.
   - Cho `benchmark.exe` đọc trực tiếp `configs/benchmark.json` và thêm chế độ `--remote-host` phục vụ đo đối chứng trên 2 máy LAN.
   - Sửa race condition gửi lặp sớm giữa `enqueue_or_transmit_reliable` và `supervisor_loop` (`server_dedup_hits = 0` khi mạng sạch, `451` bản trùng được chặn khi mạng lỗi).
   - Loại bỏ 5 file `.vs/` bị theo dõi nhầm trong Git index.
3. **Hạn chế kiến trúc còn lại (cần ghi trung thực trong Báo cáo):**
   - Mô hình `2 thread / client` phù hợp hàng trăm kết nối đồng thời; hệ thống production lớn cần chuyển sang `IOCP` / `WSAPoll`.
   - Dữ liệu truyền bản rõ JSON phục vụ phân tích Wireshark; triển khai thực tế cần bọc `TLS 1.3`.
   - Cần chạy thêm **minh chứng LAN thật trên $\ge 2$ máy vật lý** kèm file `.pcapng`, báo cáo PDF và slide bảo vệ do nhóm thực hiện.
