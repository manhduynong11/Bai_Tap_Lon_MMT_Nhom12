# Đặc tả Giao thức Tầng Ứng dụng `ETChat/1.0` — Đề 12 (ET4230)

## 1. Tầng giao vận và cơ chế Framing (Length-Prefixed Stream Framing)
- **Giao thức nền:** TCP (`SOCK_STREAM` trên IPv4, Winsock2 / POSIX sockets).
- **Bài toán giải quyết:** TCP là giao thức hướng dòng byte (byte-stream), không bảo toàn ranh giới bản tin ứng dụng (có thể xảy ra hiện tượng **dính gói / TCP coalescing** do thuật toán Nagle hoặc **phân mảnh / TCP fragmentation** khi thông điệp vượt quá `MSS ≈ 1460 bytes`).
- **Cấu trúc khung truyền (Frame Format):**
  ```text
  +--------------------------------------+-------------------------------------------+
  | PayloadLength: 4 bytes (uint32_t BE) | Payload: N bytes (UTF-8 JSON Envelope)    |
  +--------------------------------------+-------------------------------------------+
  ```
  - **Header (4 byte):** Số nguyên không dấu 32-bit (`uint32_t`) biểu diễn độ dài $N$ (byte) của phần JSON Payload, mã hóa theo chuẩn **Network Byte Order (Big-Endian)** bằng `htonl()` khi gửi và `ntohl()` khi nhận.
  - **Giới hạn an toàn:** $1 \le N \le 1{,}048{,}576$ byte (`1 MiB`). Nếu nhận được $N = 0$ hoặc $N > 1\text{ MiB}$, bên nhận từ chối cấp phát bộ nhớ và đóng kết nối ngay để chống tấn công tràn bộ nhớ (OOM).
  - **Đảm bảo đọc/ghi đủ khung:** Mọi thao tác gửi/nhận bắt buộc đi qua vòng lặp `protocol::send_all()` và `protocol::recv_all()`.

---

## 2. Cấu trúc JSON Envelope chuẩn & Toàn vẹn dữ liệu

Mọi bản tin ứng dụng trao đổi giữa Client và Server đều dùng chung cấu trúc bao (envelope) UTF-8 JSON:

```json
{
  "v": 1,
  "type": "GROUP_MSG",
  "msg_id": "duy-000042",
  "seq": 152,
  "timestamp_ms": 1764213600125,
  "sender": "duy",
  "target": "general",
  "payload": "Xin chao ca nhom",
  "meta": {
    "crc32": "3cf8a91b",
    "client_send_us": 88412055,
    "retry": false
  }
}
```

### Ý nghĩa các trường chuẩn
| Trường | Kiểu | Mô tả |
| :--- | :--- | :--- |
| `v` | `int` | Phiên bản giao thức ứng dụng (mặc định `1`). |
| `type` | `string` | Mã loại thông điệp (xem Mục 3). |
| `msg_id` | `string` | Định danh duy nhất của bản tin do bên gửi tạo; dùng để đối chiếu `SERVER_ACK` và **khử trùng lặp (idempotency)** khi Client gửi lại. |
| `seq` | `uint64` | Số thứ tự tăng đơn điệu (`1, 2, 3, ...`) do Server cấp cho từng kênh hội thoại (`room:<id>` hoặc `dm:<u1>:<u2>`). Dùng cho `Delta Sync` khi khôi phục kết nối. |
| `timestamp_ms` | `int64` | Thời điểm tạo gói tin theo Unix epoch milliseconds (phục vụ hiển thị & kiểm toán log). |
| `sender` | `string` | Tên đăng nhập người gửi (hoặc `"SERVER"` đối với thông báo hệ thống). |
| `target` | `string` | Đích nhận: tên phòng (với `GROUP_MSG`, `ROOM_*`) hoặc `username` người nhận (với `DM_MSG`). |
| `payload` | `string` | Nội dung thông điệp chính. |
| `meta` | `object` | Trường mở rộng chứa tham số điều khiển (`crc32`, `client_send_us`, `session_token`, `role`, `action`, `code`, `items`, ...). |

- **Kiểm tra toàn vẹn tầng ứng dụng (`meta.crc32`):** Khi trường `meta.crc32` xuất hiện, bên nhận tính lại mã `CRC-32 (IEEE 802.3)` của chuỗi `payload`; nếu lệch sẽ trả lỗi `400_BAD_CHECKSUM` và loại bỏ gói hỏng.

---

## 3. Danh mục Loại Thông điệp (Message Types)

### 3.1. Nhóm Xác thực & Quản lý Phiên
- `REGISTER` (Client $\rightarrow$ Server): `sender = username`, `payload = password`. Server kiểm tra hợp lệ, sinh `salt` 16 byte, băm `SHA-256` lặp 10.000 vòng, trả `AUTH_OK` hoặc `ERROR (409)`.
- `LOGIN` (Client $\rightarrow$ Server): `sender = username`, `payload = password`. Thành công trả `AUTH_OK` kèm `meta.session_token`, `meta.global_role`, danh sách phòng đã tham gia và `meta.latest_seq`.
- `SESSION_RESUME` (Client $\rightarrow$ Server): `sender = username`, `meta.session_token`, `meta.last_seq = {"room:general": 120, ...}`. Thành công trả `RESUME_OK` rồi đẩy ngay `SYNC_BATCH` chứa các tin bị nhỡ.
- `LOGOUT` (Client $\rightarrow$ Server): Kết thúc phiên chủ động, xóa `session_token`, phát `PRESENCE_EVENT (status="OFFLINE")`.

### 3.2. Nhóm Duy trì Kết nối (Heartbeat)
- `PING` (Client $\leftrightarrow$ Server): Mang `meta.client_send_us` (hoặc `server_send_us`).
- `PONG` (Server $\leftrightarrow$ Client): Phản xạ nguyên vẹn `meta` và `msg_id` của gói `PING` tương ứng.

### 3.3. Nhóm Phòng Chat, Danh sách Thành viên & Phân quyền (RBAC)
- `ROOM_CREATE`: Tạo phòng mới `target = room_id`, `meta.is_private = bool`. Người tạo nhận quyền `OWNER`.
- `ROOM_JOIN` / `ROOM_LEAVE`: Tham gia hoặc rời phòng `target = room_id`.
- `ROOM_LIST`: Yêu cầu và trả danh sách phòng (trong `meta.rooms`) kèm số thành viên và chế độ `public`/`private`.
- `USER_LIST`: Nếu `target` rỗng $\rightarrow$ trả toàn bộ người dùng kèm trạng thái `ONLINE` / `RECONNECTING` / `OFFLINE`; nếu `target = room_id` $\rightarrow$ trả danh sách thành viên phòng kèm `role` (`OWNER`/`ADMIN`/`MEMBER`) và trạng thái `muted`.
- `ROOM_ADMIN`: Thực thi lệnh phân quyền trên `target = room_id` với `meta.action` và `meta.member`:
  - `INVITE`: Mời thành viên vào phòng kín (`ADMIN` / `OWNER`).
  - `KICK`: Đưa thành viên ra khỏi phòng (`ADMIN` kick được `MEMBER`; `OWNER` kick được cả `ADMIN`).
  - `MUTE` / `UNMUTE`: Khóa/mở quyền gửi tin trong phòng trong `meta.duration_sec` giây (`ADMIN` / `OWNER`).
  - `SET_ADMIN` / `REVOKE_ADMIN`: Thăng/hạ quyền quản trị phòng (chỉ `OWNER`).
- `PRESENCE_EVENT`: Server thông báo thay đổi trạng thái kết nối của thành viên hoặc thông báo sự kiện phòng.

### 3.4. Nhóm Truyền Tin nhắn, Xác nhận & Đồng bộ bù
- `GROUP_MSG`: Tin nhắn gửi vào phòng `target = room_id`.
- `DM_MSG`: Tin nhắn riêng gửi tới `target = recipient_username`.
- `SERVER_ACK`: Server xác nhận đã xử lý `GROUP_MSG` hoặc `DM_MSG`:
  - `meta.ack_msg_id`: `msg_id` gốc của Client.
  - `seq`: Số thứ tự chính thức được cấp.
  - `meta.scope`: `"room:<room_id>"` hoặc `"dm:<u1>:<u2>"`.
  - `meta.duplicate`: `true` nếu gói tin là bản gửi lại đã được khử trùng.
  - `meta.client_send_us`: Phản hồi dấu thời gian đơn điệu để Client đo `ACK RTT`.
- `SYNC_BATCH`: Server đẩy mảng `meta.messages` (các `Envelope` có `seq > last_seq`) theo đúng thứ tự tăng dần ngay sau khi Client khôi phục kết nối.
- `ERROR`: Báo lỗi chuẩn hóa với `meta.code` $\in \{400, 401, 403, 404, 409, 429, 500\}$ và mô tả trong `payload`.

---

## 4. Máy trạng thái Kết nối & Cơ chế Chịu lỗi
1. **`CONNECTED_UNAUTH`**: Kết nối TCP vừa thiết lập. Nếu sau `auth_timeout_ms` (mặc định `15000 ms`) chưa `LOGIN` hoặc `SESSION_RESUME` thành công, Server chủ động đóng socket.
2. **`AUTHENTICATED_ONLINE`**: Nhận/gửi tin qua hàng đợi `Outbound Queue` riêng (`max = 1024` gói). Server gửi `PING` mỗi `heartbeat_interval_ms` (`5000 ms`).
3. **`RECONNECTING_GRACE`**: Khi socket đóng bất thường hoặc quá `heartbeat_timeout_ms` (`15000 ms`) không có phản hồi (Half-Open TCP) hoặc tràn hàng đợi (Slow Consumer), Server đóng socket cũ nhưng giữ phiên và `session_token` trong `reconnect_grace_ms` (`60000 ms`), phát `PRESENCE_EVENT (RECONNECTING)`.
4. **Khôi phục hoàn chỉnh**: Client phát hiện mất kết nối sẽ thử kết nối lại theo `Exponential Backoff + Jitter`, gửi `SESSION_RESUME` để nhận `SYNC_BATCH` (không mất tin chiều nhận) và phát lại hàng đợi `pending_acks` kèm `msg_id` cũ (không mất và không trùng tin chiều gửi).
