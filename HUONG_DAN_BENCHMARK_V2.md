# ETChat/1.0 — Hướng dẫn thực nghiệm v2 (Nhóm 12)

## 1. Thiết kế thực nghiệm

Giữ nguyên Server/Client, giao thức, xác thực, định tuyến, Heartbeat, Session Resume, Retry và Delta Sync. Chỉ sửa công cụ thực nghiệm.

| Kịch bản | Biến thay đổi | Các giá trị | Chỉ tiêu chính |
|---|---|---|---|
| KB1 | Số client N | 10, 20, 50, 100, 200 | Thông lượng, E2E, MDR |
| KB2 | Payload L (byte) | 64, 256, 512, 1024, 4096, 16384 | Thông lượng, E2E, MDR |
| KB3 | Độ trễ một chiều D (ms) | 0, 25, 50, 100, 150, 250 | Thông lượng, E2E, MDR |
| KB4 | Thời gian ngắt kết nối (s) | 0, 1, 3, 5, 10, 20 | MDR, khả năng khôi phục; thông lượng và E2E bổ trợ |

Điều kiện chung: 20 client, phòng luôn đủ 10 thành viên (tính cả nguồn), payload 256 B, mỗi client phát 10 tin/s, cửa sổ phát 30 s, chờ nhận bù 10 s. Chạy 5 seed 101–105 trên mỗi cấu hình; tổng (5+6+6+6) × 5 = 115 lượt. Seed xác định pha phát và nội dung thử, không đảm bảo lập lịch hệ điều hành và backoff tái lập tuyệt đối.

- KB1: chỉ thay N. N chia hết cho 10 để fan-out luôn cố định.
- KB2: chỉ thay dung lượng nội dung hữu ích; TCP_NODELAY giữ nguyên bật.
- KB3: luôn đi qua TCP proxy, kể cả D=0; D thêm vào mỗi chiều trên liên kết Client–Server; jitter và xác suất ngắt kết nối bằng 0. E2E dự kiến có thành phần 2D, cộng thời gian xử lý/chờ.
- KB4: 3 client đầu cùng phòng 10 thành viên là client khảo sát, chỉ nhận. 17 client khác phát liên tục (7 người cùng phòng 3 client khảo sát). Đối chứng 0 s cũng giữ 17 client phát. Tại giây thứ 5 ngắt kết nối 3 client bằng hook simulate_abrupt_disconnect, chặn reconnect trong thời lượng cấu hình rồi cho client tự khôi phục. Dạng lỗi cố định là đứt TCP chủ động tại client, KHÔNG phải mất gói IP hoặc Half-Open. Chọn dạng lỗi này thay cho Half-Open để bảo đảm kiểm tra quá trình tạo lại socket, Session Resume và Delta Sync cả khi ngắt ngắn. Heartbeat giữ mặc định Server 5/15 s, Client 4/12 s; Grace Period 60 s.

Tất cả chạy trên TCP loopback cùng máy; server lưu lịch sử trong bộ nhớ, không ghi WAL xuống đĩa. Các cấu hình server/client khác dùng mặc định. Không suy rộng kết quả thành năng lực tối đa hoặc hiệu năng LAN/Internet. KB1 chỉ đo theo tốc độ tải đã chọn.

## 2. Chuẩn bị và kiểm thử nhanh (Windows PowerShell)

Giải nén gói v2 vào thư mục riêng. Mở PowerShell tại thư mục gốc chứa src, configs, scripts, plots. Kiểm tra trình biên dịch:

    g++ --version

Biên dịch benchmark:

    New-Item -ItemType Directory -Force build | Out-Null
    g++ -std=c++17 -O2 -Wall -Wextra src/benchmark.cpp -o build/benchmark.exe -lws2_32

Hoặc biên dịch toàn bộ bằng script gốc:

    powershell -ExecutionPolicy Bypass -File .\scripts\build_all.ps1
    .\build\test_framing.exe
    .\build\test_system.exe

Kiểm tra nhanh (1 seed, 8 lượt, thời lượng ngắn):

    .\build\benchmark.exe --config configs/benchmark_smoke.json --kb ALL --results-dir results_smoke_local

Không cần khởi động server.exe hoặc client.exe vì benchmark tự tạo server và các client thật. Dữ liệu smoke test chỉ dùng để xác nhận chương trình chạy, không dùng cho báo cáo chính thức.

## 3. Chạy lần lượt 4 kịch bản chính thức

Trước khi đo, tắt tác vụ tải cao, cắm nguồn, ghi lại CPU, RAM, OS, phiên bản g++. Chạy tuần tự, không chạy nhiều benchmark đồng thời. Với 200 client, chương trình có thể cần hàng trăm luồng.

    .\build\benchmark.exe --config configs/benchmark.json --kb 1 --results-dir results_v2
    .\build\benchmark.exe --config configs/benchmark.json --kb 2 --results-dir results_v2
    .\build\benchmark.exe --config configs/benchmark.json --kb 3 --results-dir results_v2
    .\build\benchmark.exe --config configs/benchmark.json --kb 4 --results-dir results_v2

Có thể chạy một lệnh với --kb ALL. 115 lượt × (30+10) s ≈ 77 phút chưa gồm khởi động, xác thực, ổn định và giải phóng tài nguyên. Dự trù hơn 80 phút. Mỗi kịch bản ghi đè CSV của riêng nó. Nếu gián đoạn, lưu CSV dang dở riêng rồi chạy lại kịch bản đó. Không trộn CSV khác cấu hình.

## 4. Phương pháp đo thống nhất

Mỗi lượt tạo server và client mới, yêu cầu đăng ký/đăng nhập/gia nhập phòng thành công. Chờ ổn định 1 s. Sử dụng chung đồng hồ đơn điệu trên cùng máy. Từng client có pha gửi ngẫu nhiên trong 100 ms đầu; sau đó phát theo lịch cố định, không đợi ACK từng tin. Ngừng phát sau 30 s, cho phép nhận bù đến hạn 40 s. Nếu quá tải làm lỡ lịch phát, ghi rõ missed_schedule và schedule_lag_p95_ms.

Một lượt giao tin là một cặp (msg_id gốc, client đích). Mỗi tin nhóm có 10 lượt giao kỳ vọng, kể cả gửi trả về client nguồn. Chỉ tính ID benchmark thực sự gửi đến đúng đối tượng kỳ vọng, mỗi cặp một lần.

- Thông lượng (lượt giao tin/s) = unique_in_window / window_sec. Chỉ tính lượt nhận duy nhất trong 30 s. Goodput (Mbps) = 8 × payload_bytes × unique_in_window / (10^6 × window_sec); đây là dữ liệu hữu ích tầng ứng dụng, không phải tốc độ đường truyền TCP/IP.
- Độ trễ E2E (ms) = (timestamp nhận tại callback ứng dụng − client_send_us trong envelope)/1000. Mean/P95 (nearest rank) tính trên các lượt nhận duy nhất đến hết hạn 40 s, không tính lượt mất; vì thế phải đọc cùng MDR.
- MDR (%) = 100 × unique_final / expected_deliveries. expected_deliveries = attempted_msgs × 10. attempted_msgs là số yêu cầu gửi thực tế (kể cả queued), khác planned_msgs.
- ACK success (%) = 100 × acked_msgs / attempted_msgs. Đây là xác nhận server xử lý chứ không bảo đảm client đích đã nhận.
- MDR Raw (%) = 100 × raw_unique_final / expected_deliveries. Raw là phân loại lượt nhận không gắn cờ synced/retry trong cùng phép đo; không phải phiên bản tắt Recovery.
- duplicate_deliveries đếm callback trùng msg_id ở từng client; client_filtered_dups và server_dedup_hits là số đếm chẩn đoán cơ chế.

### Riêng KB4

t0: lúc gọi hook gây ngắt từng client. t1 = t0 + thời lượng ngắt cấu hình, là mốc cho phép reconnect trở lại; bị giới hạn bởi timer và supervisor. t2 là mốc muộn nhất của 3 điều kiện: nhận RESUME_OK, nhận đủ lượt giao của các tin cùng phòng được phát trong [t0,t1), nhận ít nhất một tin mới phát sau t1.

- Recovery Time = t2 − t1.
- Total Interruption = t2 − t0.
- Nếu đến hạn kết thúc chưa thỏa tất cả điều kiện, client được đánh dấu chưa khôi phục; trường thời gian để trống, không gán 0 ms.
- Outage MDR = 100 × outage_delivered / outage_expected, chỉ xét tin phát trong khoảng ngắt và client chịu lỗi.
- Recovery success = 100 × số client khôi phục / số client chịu lỗi.
- KB4 đối chứng 0 s không có mẫu recovery, để trống. Thời gian khôi phục chỉ tính các ca thành công, nên đọc cùng Recovery success.
- kb4_victims.csv lưu chi tiết 3 client, số tin kỳ vọng, số tin nhận, mốc RESUME_OK và thời gian khôi phục/gián đoạn. Không khảo sát riêng thời gian phát hiện Half-Open.

## 5. Vẽ biểu đồ và kiểm tra

    python -m pip install numpy pandas matplotlib
    python .\plots\plot.py --results-dir results_v2 --plots-dir plots_v2

CSV: kb1_clients.csv, kb2_payload.csv, kb3_delay.csv, kb4_outage.csv, kb4_victims.csv. Script xuất 4 hình PNG và 4 summary CSV gồm Mean, SD mẫu, số lượt có dữ liệu. Error bar là ±1 SD qua các lần chạy, không phải khoảng tin cậy 95%. P95 trong biểu đồ là trung bình P95 từng lượt, không phải P95 từ dữ liệu gộp.

Mở plots_v2/VALIDATION.txt và đối chiếu:
1. Đủ 5 seed/cấu hình, 115 lượt tổng cộng.
2. missed_schedule và schedule_lag_p95_ms: nếu không giữ được tốc độ phát, ghi rõ; không loại điểm tùy tiện.
3. expected_deliveries, unique_in_window, unique_final, ACK success và MDR nhất quán.
4. unexpected_deliveries nên bằng 0, e2e_samples bằng unique_final; script chỉ kiểm tra nhất quán dữ liệu, không thay thế kiểm thử độc lập.
5. Đọc tỷ lệ recovery thành công cùng thời gian recovery. Không kết luận cả hệ thống khôi phục nếu chỉ lấy trung bình các ca thành công.

## 6. Trình bày slide

Một slide mở đầu: biến khảo sát → ETChat → chỉ tiêu. Mỗi kịch bản 1–2 slide: mục tiêu, biến độc lập/cố định, biểu đồ, nhận xét theo số liệu. KB2 có thể bổ sung Goodput. KB3 đối chiếu E2E với 2D. KB4 ưu tiên Outage MDR, Recovery Success và Recovery Time. Không khẳng định trước xu hướng hoặc MDR 100% khi chưa đo.


### Phát hiện quan trọng khi kiểm tra v2

Một lượt KB4 với cấu hình đầy đủ và thời gian ngắt 20 s trên Linux cho thấy cả 3 client nhận RESUME_OK nhưng chỉ mỗi client nhận bù 1000/1400 tin kỳ vọng trong khoảng ngắt. Điều này tương ứng Outage MDR = 71,43%, Recovery Success = 0/3, dù ACK từ server đạt 100%. Mã chat_router.hpp đang giới hạn 1000 tin/scope/lần đồng bộ. Cần đánh giá độc lập trên Windows; không nên che giấu hạn chế. Nhóm có thể giữ nguyên để báo cáo hiện trạng, hoặc sửa Delta Sync sau khi xác nhận và chạy lại mọi phép đo để so sánh.
