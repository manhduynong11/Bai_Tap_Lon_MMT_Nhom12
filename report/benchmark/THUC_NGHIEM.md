# ETChat | Nhóm 12 | Thiết kế và kết quả thực nghiệm

## Phạm vi và cách đo

Nhóm chạy máy chủ và các client trên cùng máy Windows qua loopback. Mỗi phòng gồm 10 client. Mỗi client gửi chủ động phát 10 tin/giây. Mỗi tin tạo 10 lượt giao dự kiến, kể cả lượt trả về người gửi. Một lượt đo kéo dài 30 giây, sau đó chờ thêm 10 giây để nhận các tin còn lại. Nhóm khảo sát 23 cấu hình, mỗi cấu hình lặp 5 lần với seed 101–105, tổng cộng 115 lượt.

| Kịch bản | Tham số thay đổi | Điều kiện giữ cố định |
|---|---|---|
| 1 | 10, 20, 50, 100, 200 client | 256 byte, mọi client gửi, tăng số phòng chứ không tăng kích thước phòng |
| 2 | 64, 256, 512, 1.024, 4.096, 16.384 byte | 20 client cùng gửi |
| 3 | Trễ một chiều D = 0, 25, 50, 100, 150, 250 ms | 20 client cùng gửi, 256 byte |
| 4 | Ngắt 0, 1, 3, 5, 10, 20 giây | 20 client, 17 bên gửi, 256 byte. Ba client chỉ nhận ở cùng phòng, ngắt đồng thời khi thời gian ngắt lớn hơn 0 |

Chỉ KB3 thêm trễ mạng, chỉ KB4 chủ động gây gián đoạn. Mốc 0 giây là đối chứng. Các điểm biểu diễn trung bình của 5 lượt, thanh sai số là ±1 độ lệch chuẩn mẫu giữa các lượt. Các mức chạy theo thứ tự tăng dần nên chưa loại trừ ảnh hưởng của thứ tự chạy.

## Bốn chỉ tiêu của đề bài

1. **Thông lượng tin nhắn** = số lượt giao duy nhất trong 30 giây / 30, đơn vị lượt giao/s. Ví dụ một tin gửi đến phòng 10 thành viên tạo tối đa 10 lượt giao. Không quy đổi thành số tin gốc phát mỗi giây.
2. **Độ trễ đầu cuối** = thời điểm nhận lần đầu trừ thời điểm gửi, đơn vị ms. Chỉ tính các lượt đã nhận có dấu thời gian hợp lệ, kể cả tin đồng bộ lại. P95 là mẫu thứ ceil(0,95 × n) khi sắp tăng từ vị trí 1. Tính P95 riêng từng lượt chạy rồi lấy trung bình 5 giá trị. Không thể tính lại P95 từ CSV tổng hợp nếu thiếu dấu thời gian từng tin.
3. **Tỷ lệ gửi thành công (ACK)** = 100 × số tin được máy chủ xác nhận trước hạn / số tin thực tế thử gửi. **MDR** mô tả kết quả ở phía nhận = 100 × số lượt giao duy nhất đến hết thời hạn / (số tin thực tế thử gửi × 10). ACK đạt 100% vẫn có thể đi cùng MDR thấp hơn 100%.
4. **Khả năng khôi phục** = số ca nối lại phiên, nhận đủ tin bị lỡ và nhận được tin mới trong hạn / số ca bị ngắt. Thời gian khôi phục tính từ lúc hết ngắt đến khi hoàn thành điều kiện cuối cùng, chỉ lấy các ca thành công. Mỗi mức ngắt khác 0 có 3 client × 5 lượt = 15 ca, không phải 15 lần chạy độc lập.

## Kết quả và nhận xét để trình bày

### KB1 | Hệ thống đáp ứng được mức tải nào?

![Đồ thị kịch bản 1](plots_final/kb1_clients.png)

Từ 10 đến 200 client, thông lượng tăng từ 999,73 lên 19.994,15 lượt giao/s, gần mức đặt vào N × 10 × 10. Tại 200 client, độ trễ trung bình là 0,237 ms, P95 trung bình là 0,491 ms. Hai lượt giao chưa đến trước hạn ở toàn KB1, một tại 100 client và một tại 200 client. Làm tròn MDR đến hai chữ số thập phân che khuất hai trường hợp này.

**Kết luận** — Hệ thống theo kịp tải đặt vào đến 200 client trong điều kiện đo. Chưa xác định được ngưỡng bão hòa. Độ trễ giảm ở một số mức không chứng minh tăng số client giúp hệ thống nhanh hơn. Nếu cần kiểm tra nguyên nhân, đảo ngẫu nhiên thứ tự cấu hình và đo sau khi máy đã ổn định.

### KB2 | Kích thước tin ảnh hưởng ra sao?

![Đồ thị kịch bản 2](plots_final/kb2_payload.png)

Ở 64–1.024 byte, độ trễ trung bình dao động 0,471–0,526 ms. Tại 4.096 và 16.384 byte, độ trễ tăng lên 0,617 và 1,196 ms. P95 tại mức lớn nhất đạt 1,911 ms. Thông lượng vẫn gần 2.000 lượt giao/s do giữ tốc độ phát cố định. ACK và MDR đều đạt 100%.

**Kết luận** — Với tải đã thử, thay đổi rõ nhất nằm ở độ trễ khi tin lớn. Chưa đo riêng thời gian sao chép, đóng gói hoặc truyền để phân chia nguyên nhân.

### KB3 | Độ trễ đo được có phù hợp với mô hình?

![Đồ thị kịch bản 3](plots_final/kb3_delay.png)

Tin đi từ client gửi đến máy chủ rồi tới client nhận. Mỗi chặng chịu D nên phần trễ thêm do cấu hình là 2D. Với D = 250 ms, trung bình đo được 514,47 ms, cao hơn 500 ms khoảng 14,47 ms. Phần dư bao gồm các chi phí chưa được đo tách riêng.

Thông lượng trong 30 giây giảm từ 1.999,80 xuống 1.965,50 lượt giao/s, trong khi MDR cuối vẫn đạt 100%. Một số tin đến sau cửa sổ đo nhưng trong 10 giây chờ thêm. Không suy ra mất tin hoặc suy giảm công suất cực đại từ mức giảm này.

### KB4 | Nối lại phiên có bảo đảm nhận đủ tin?

![Đồ thị kịch bản 4](plots_final/kb4_outage.png)

| Ngắt (s) | Ca khôi phục đủ | Thời gian trung bình sau khi hết ngắt | MDR tin bị lỡ |
|---|---|---|---|
| 0 | Không áp dụng | — | — |
| 1 | 15/15 | 196,48 ms | 100% |
| 3 | 15/15 | 182,09 ms | 100% |
| 5 | 15/15 | 205,92 ms | 100% |
| 10 | 15/15 | 223,04 ms | 100% |
| 20 | 0/15 | Không có ca đạt | 71,42% |

Ở 20 giây, cả 15 ca đều nối lại phiên, trung bình sau 200,89 ms. Các client nhận lại 14.997/20.997 lượt giao bị lỡ, thiếu 6.000. MDR chung đạt 97,57% vì còn tính các tin ngoài khoảng ngắt và các client không bị ảnh hưởng. Không ghi thời gian khôi phục đầy đủ bằng 0 ms.

Phòng bị ngắt có 7 bên gửi × 10 tin/s = 70 tin/s. Hàm build_sync_batches trong src/chat_router.hpp truy vấn tối đa 1.000 tin mỗi phạm vi. Trong 20 giây, mỗi client cần nhận lại khoảng 1.400 tin. Kết quả phù hợp với giới hạn truy vấn này. Mốc 1.000/70 ≈ 14,29 giây chỉ là ước tính theo tải. Nhóm mới quan sát được thành công ở 10 giây và thất bại ở 20 giây. Có thể cải tiến bằng cách đồng bộ từng trang theo số thứ tự tin và kiểm thử thêm quanh 14–15 giây.

P95 tăng từ 2,20 ms ở 10 giây lên 8.369,84 ms ở 20 giây. Tỷ trọng lượt nhận lại tin bị lỡ tăng từ khoảng 4,1% lên 6,0% trong số lượt nhận. Khi nhóm tin trễ chiếm trên 5%, P95 có thể rơi vào nhóm này. Đây là cách giải thích phù hợp với số liệu tổng hợp, chưa có phân bố từng mẫu để kiểm chứng trực tiếp.

## Sai lệch và giới hạn

96/115 lượt có ít nhất một tin không gửi kịp lịch. Tổng cộng 252/1.083.000 tin dự kiến (0,0233%). Còn 1.082.748 tin thực tế thử gửi, tất cả được máy chủ xác nhận. Không tính các tin chưa thử gửi vào mẫu số ACK. Các phép kiểm tra trong script không thay thế đo lại từng dấu thời gian. Kết quả phản ánh một máy chạy loopback và điều kiện giả lập, không đại diện cho Internet thực tế.

## Tạo lại đồ thị từ dữ liệu đã lưu

Bản đo sử dụng [mã nguồn 1d9cce7](https://github.com/manhduynong11/Bai_Tap_Lon_MMT_Nhom12/tree/1d9cce7), C++17, g++ -O2 và Winsock. Xem [cấu hình](../../configs/benchmark.json) và [hướng dẫn chạy lại](../../HUONG_DAN_BENCHMARK_V2.md).

Chạy từ thư mục gốc dự án với Python 3.10 trở lên.

```powershell
python -m pip install numpy pandas matplotlib
python report/benchmark/plots/plot_final.py --plots-dir plots_repro
```

Script đọc [5 CSV gốc](results_v2/), kiểm tra các bộ đếm và xuất 4 PNG cùng VALIDATION.txt. [Cảnh báo lỡ lịch gửi](plots_final/VALIDATION.txt) được giữ lại. Script này dành riêng cho bộ số liệu báo cáo, bao gồm kiểm tra kết quả khôi phục ở mức 20 giây. Khi đo cấu hình khác, dùng công cụ [plot.py](../../plots/plot.py) của dự án.
