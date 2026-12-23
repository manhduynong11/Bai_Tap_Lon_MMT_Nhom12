# Hướng Dẫn Demo Thực Tế Giữa 2 Máy Vật Lý & Bắt Gói Tin Wireshark (Đề 12)

Tài liệu này hướng dẫn nhóm thực hiện đúng quy định bắt buộc tại **Mục II** đề cương ET4230:
> *"Đối với đề lập trình socket, phải chạy thực tế với ít nhất hai tiến trình/máy ảo hoặc host khác nhau trên các máy khác nhau, có log hoặc gói tin chứng minh hoạt động."*

---

## 1. Chuẩn bị Mạng LAN giữa 2 (hoặc 3) Laptop Windows

1. Kết nối **Máy A (Server)** và **Máy B, Máy C (Clients)** vào cùng một mạng Wi-Fi hoặc Switch LAN (hoặc phát Hotspot từ điện thoại/laptop, đặt Network Profile trên Windows thành **Private Network**).
2. Trên **Máy A**, xem địa chỉ IPv4 LAN bằng lệnh:
   ```powershell
   ipconfig
   ```
   Giả sử IPv4 của Máy A là `192.168.1.10`.
3. Mở cổng TCP `9000` trên Windows Firewall của Máy A (chạy PowerShell quyền Administrator 1 lần):
   ```powershell
   New-NetFirewallRule -DisplayName "ET4230_ChatServer_9000" -Direction Inbound -Protocol TCP -LocalPort 9000 -Action Allow
   ```

---

## 2. Cấu hình Bắt Gói Tin trên Wireshark

1. Mở **Wireshark** trên **Máy A** (hoặc Máy B), chọn card mạng **Wi-Fi / Ethernet** đang kết nối LAN.
2. Nhập bộ lọc hiển thị (Display Filter):
   ```text
   tcp.port == 9000
   ```
3. Để lọc riêng các gói TCP có mang dữ liệu khung ứng dụng `ETChat/1.0` (bỏ qua gói TCP ACK rỗng):
   ```text
   tcp.port == 9000 && tcp.len > 0
   ```

### Cách đọc cấu trúc Framing trực tiếp trên bảng Hex Dump của Wireshark
Trong phần **TCP Payload** của bất kỳ bản tin chat nào, 4 byte đầu tiên luôn là độ dài `PayloadLength` theo chuẩn **Big-Endian (`htonl`)**:
- Ví dụ: Nếu JSON Envelope dài `182 bytes` (`0xB6`), 4 byte đầu tiên trong TCP Payload trên Wireshark sẽ hiển thị chính xác là:
  ```text
  00 00 00 b6 7b 22 6d 65 74 61 22 3a ...
  |_________| |________________________...
   4B Length    JSON UTF-8 bắt đầu bằng '{"meta":...'
  ```
- Khi gửi một tin nhắn lớn (ví dụ `16 KiB` trong bài kiểm thử), Wireshark sẽ ghi nhận ~12 gói TCP Segments liên tiếp có `Len = 1460` (kích thước `MSS` chuẩn của Ethernet `MTU = 1500`), chứng minh trực quan cách `protocol::recv_all()` ghép lại đúng `16,384 bytes` từ dòng byte phân mảnh.

---

## 3. Kịch bản Quay Video Trình Diễn (3–5 Phút) & Bảo Vệ Trực Tiếp

1. **Phút 0:00 – 0:45 (Khởi động & Xác thực trên 2 máy thật):**
   - Máy A chạy `.\build\server.exe --host 0.0.0.0 --port 9000` + bật Wireshark bắt gói.
   - Máy B mở 2 terminal đăng nhập `alice` và `bob`; Máy C đăng nhập `charlie`. Server trên Máy A in rõ địa chỉ IP:Port từ xa của Máy B và Máy C.
2. **Phút 0:45 – 2:00 (Chat nhóm, Nhắn riêng & Phân quyền RBAC):**
   - `alice`, `bob`, `charlie` chat nhóm trong `general` và kiểm tra `/users general`.
   - `bob` tạo phòng kín `/create secret private`. `charlie` thử `/join secret` $\rightarrow$ bị chặn lỗi `403`.
   - `bob` mời `/invite secret charlie` $\rightarrow$ `charlie` vào được phòng. `bob` thử `/mute secret charlie 20` (chặn `charlie` gửi tin) rồi `/unmute` và `/kick`.
   - `alice` gửi tin nhắn riêng `/dm bob Tin nhan bi mat 1-1` (trên Máy C `charlie` không nhận được).
3. **Phút 2:00 – 3:30 (Xử lý Mất kết nối đột ngột & Tự động Khôi phục đồng bộ bù):**
   - Trên Máy B (`bob`), gõ `/disconnect_sim 8` (hoặc tắt nhanh Wi-Fi của Máy B trong 8 giây).
   - Trên Máy A/C, gõ `/users` thấy trạng thái của `bob` chuyển sang `RECONNECTING`. Trong lúc đó `alice` gửi liên tiếp 4 tin nhắn vào `general` và 1 tin `/dm bob`; đồng thời `bob` vẫn gõ 1 tin nhắn trên cửa sổ đang đứt mạng (vào hàng đợi `[OUTBOX]`).
   - Sau 8 giây (hoặc khi bật lại Wi-Fi), `bob` tự động gửi `SESSION_RESUME`, in dòng `[RECOVERY] Session resumed automatically!`, nhận đủ cả 5 tin nhắn bị nhỡ gắn nhãn `[SYNCED]` đúng thứ tự không trùng lặp, và tin trong `[OUTBOX]` của `bob` tự động phát tới `alice`.
4. **Lưu minh chứng:** Dừng bắt gói trên Wireshark và chọn *File $\rightarrow$ Save As* lưu vào `demo/lan_2hosts_demo.pcapng`.

---

## 4. (Tùy chọn) Chạy Benchmark Đối Chứng Thực Tế Giữa 2 Máy LAN

Khi Máy A đang chạy `.\build\server.exe --host 0.0.0.0 --port 9000 --in-memory --quiet`, trên Máy B có thể chạy trực tiếp bộ đo KB1 hoặc KB2 qua mạng Wi-Fi / LAN thật để đối chiếu với số liệu loopback (và quan sát rõ phân mảnh TCP `MSS = 1460 B` trên Wireshark với gói `8–16 KiB`):

```powershell
# Chạy KB2 với 3 seeds hướng tới Server trên Máy A (192.168.1.10:9000)
.\build\benchmark.exe --config configs/benchmark.json --kb 2 --seeds 3 --remote-host 192.168.1.10 --remote-port 9000 --results-dir results_lan
```
