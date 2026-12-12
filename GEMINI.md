# Quy ước dự án ET4230 - Đề 12: Ứng dụng Chat đa người dùng qua Socket (Đã đồng bộ kiến trúc thực tế)

## 1. Môi trường & Công nghệ bắt buộc
- **Hệ điều hành:** Windows (KHÔNG bắt buộc máy ảo, KHÔNG phụ thuộc thư viện chỉ chạy trên Linux; vẫn giữ nhánh tương thích POSIX trong `net_compat.hpp`).
- **Ngôn ngữ lõi:** C++17, sử dụng Winsock2 (`winsock2.h`, `ws2tcpip.h`), đa luồng bằng `std::thread`, `std::mutex`, `std::condition_variable`, đo thời gian đơn điệu bằng `std::chrono::steady_clock`.
- **Lệnh biên dịch chuẩn (MinGW-W64 GCC):**
  - Test Framing (Mốc 1): `g++ -std=c++17 -O2 src/test_framing.cpp -o build/test_framing.exe -lws2_32`
  - Test Hệ thống toàn diện: `g++ -std=c++17 -O2 src/test_system.cpp -o build/test_system.exe -lws2_32`
  - Chat Server: `g++ -std=c++17 -O2 src/server.cpp -o build/server.exe -lws2_32`
  - Chat Client (CLI/Demo): `g++ -std=c++17 -O2 src/client.cpp -o build/client.exe -lws2_32`
  - TCP Fault Proxy: `g++ -std=c++17 -O2 src/fault_proxy.cpp -o build/fault_proxy.exe -lws2_32`
  - Benchmark 4 kịch bản: `g++ -std=c++17 -O2 src/benchmark.cpp -o build/benchmark.exe -lws2_32`
- **Thư viện JSON:** dùng `src/json.hpp` (`nlohmann/json`, header-only).
- **Python (`.venv` hoặc Python hệ thống):** CHỈ dùng cho script tổng hợp thống kê và vẽ biểu đồ (`plots/plot.py`).

## 2. Yêu cầu Giao thức & Cơ chế Hệ thống thực tế (Đề 12)
- **Framing TCP bắt buộc (tương thích 100% Mốc 1):** Length-Prefixed Framing = `[4 byte độ dài payload uint32_t theo Big-Endian (htonl/ntohl), giới hạn 1B..1MiB]` + `[Payload JSON Envelope UTF-8]`. Luôn dùng `send_all` và `recv_all` để chống dính/cắt gói, kèm kiểm tra toàn vẹn `CRC32` trong `meta.crc32`.
- **Kiến trúc Server thực tế:**
  1. **Tách luồng Read / Write + Bounded Outbound Queue (`max = 1024` gói/client):** Chống hiện tượng 1 client mạng chậm (Slow Consumer) làm nghẽn broadcast của cả phòng (áp dụng Backpressure ngắt kết nối nghẽn để client tự khôi phục).
  2. **Bảo mật & Đăng ký / Đăng nhập:** Mật khẩu băm `Salted Iterated SHA-256` (10.000 vòng + salt ngẫu nhiên 16 byte), cấp `session_token` 128-bit, lưu bền vững vào kho dữ liệu cục bộ (`data/`).
  3. **Chat nhóm, Nhắn riêng (DM) & Danh sách thành viên:** Quản lý nhiều phòng (`public`/`private`), nhắn riêng 1-1, cập nhật trạng thái thành viên thời gian thực (`ONLINE`, `RECONNECTING`, `OFFLINE`).
  4. **Phân quyền căn bản (RBAC):** Cấp phòng (`OWNER`, `ADMIN`, `MEMBER`) và toàn cục (`SYS_ADMIN`, `USER`) hỗ trợ `KICK`, `MUTE`/`UNMUTE`, `INVITE`, `SET_ADMIN`, `REVOKE_ADMIN`.
  5. **Độ tin cậy & Xử lý mất kết nối:**
     - Application Heartbeat (`PING`/`PONG`) + Watchdog phát hiện Half-Open TCP, giữ phiên trong `Grace Period` (mặc định 60s).
     - `SERVER_ACK` + chống trùng lặp bản tin bằng `msg_id` (Idempotency).
     - Client tự động kết nối lại với `Exponential Backoff + Jitter`, gửi `SESSION_RESUME` kèm `last_seq` để nhận bù tin nhắn nhỡ qua `SYNC_BATCH` và gửi lại các tin trong hàng đợi chưa nhận ACK.

## 3. Yêu cầu Thí nghiệm & Dữ liệu (`src/benchmark.cpp` & `src/fault_proxy.cpp`)
- Xây dựng `src/benchmark.cpp` chạy tự động trên socket thật với **04 kịch bản thử nghiệm** (mỗi kịch bản khảo sát **02 tham số**, lặp **05 lần với 05 seeds khác nhau `101..105`**):
  - **KB1 (`results/kb1_scalability.csv`):** Số client đồng thời ($10, 50, 100, 200$) $\times$ Quy mô phòng nhận ($10, 25$).
  - **KB2 (`results/kb2_payload_nagle.csv`):** Kích thước thông điệp ($64\text{ B}, 512\text{ B}, 2\text{ KB}, 8\text{ KB}, 16\text{ KB}$) $\times$ `TCP_NODELAY` (Bật / Tắt Nagle).
  - **KB3 (`results/kb3_network_impairment.csv`):** Độ trễ mạng giả lập qua TCP Proxy ($0, 25, 75, 150\text{ ms}$) $\times$ Tỷ lệ đứt kết nối đột ngột ($0\%, 5\%, 15\%$).
  - **KB4 (`results/kb4_heartbeat_recovery.csv`):** Chu kỳ Heartbeat $(T_{\text{hb}}, T_{\text{to}})$ $\times$ Chế độ đứt mạng (`Abrupt RST` so với `Half-Open Blackhole`).
- **Chỉ tiêu đo bắt buộc:** Thông lượng tin nhắn (`msg/s`) & Goodput (`KB/s`), Độ trễ trung bình / SD / P50 / P95 / P99 (`ms`), Tỷ lệ gửi thành công trước & sau khôi phục (`%`) + Tỷ lệ trùng tin (`%`), Thời gian phát hiện lỗi $T_{\text{detect}}$ (`ms`) & Thời gian khôi phục đồng bộ $T_{\text{recover}}$ (`ms`).
- **Nguyên tắc liêm chính học thuật:** TUYỆT ĐỐI KHÔNG tự bịa dữ liệu hoặc tạo kết quả giả; mọi con số trong `results/*.csv` phải do tiến trình C++ đo trực tiếp trên gói tin socket.

## 4. Cấu trúc thư mục & Phân công 05 thành viên
- `src/net_compat.hpp`, `src/protocol.hpp`, `src/test_framing.cpp`: **(TV1)** Tầng tương thích mạng, Framing 4-byte Big-Endian, Envelope JSON, CRC32 & bắt gói Wireshark.
- `src/server_engine.hpp`, `src/server.cpp`: **(TV2)** Lõi Server đa luồng bất đồng bộ hàng đợi gửi, Backpressure, Heartbeat FSM & Grace Reconnect.
- `src/crypto_utils.hpp`, `src/auth_rbac.hpp`, `src/chat_router.hpp`, `src/storage.hpp`: **(TV3)** Xác thực SHA-256, RBAC, định tuyến nhóm/DM, khử trùng `msg_id`, cấp `seq` & lưu trữ WAL.
- `src/client_core.hpp`, `src/console_ui.hpp`, `src/client.cpp`, `src/test_system.cpp`: **(TV4)** Lõi Client tự phục hồi, giao diện CLI gợi ý lệnh `/` + `Tab` autocomplete cho Demo 2 máy & kiểm thử tích hợp.
- `src/fault_proxy.cpp`, `src/benchmark.cpp`, `plots/plot.py`: **(TV5)** Bộ giả lập suy hao mạng TCP, chạy thực nghiệm 4 kịch bản $\times$ 5 seeds & vẽ đồ thị.
- `configs/`: Cấu hình Server và tham số thực nghiệm JSON.
- `results/`: Dữ liệu `.csv` đo thực tế từ `benchmark.exe`.
- `plots/`: Script `plot.py` và biểu đồ `.png` có tiêu đề, chú giải, đơn vị, error bars ($\pm 1\text{ SD}$).
- `demo/`: Kịch bản chạy thực tế trên $\ge 2$ máy LAN, log và file bắt gói Wireshark (`.pcapng`).
- `report/`: Báo cáo PDF (15–25 trang) và slide bảo vệ.
