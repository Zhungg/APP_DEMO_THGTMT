# Ứng dụng PC: cấu hình, thu thập, lưu cơ sở dữ liệu, bắt gói quảng bá BLE (đồ án câu 1)

Chỉ gồm phần mềm trên PC. Firmware EFR32xG21 nằm ở repo riêng của nhóm.

Ba chương trình dùng chung một file cơ sở dữ liệu SQLite `attendance.db`:

| Chương trình | Ngôn ngữ | Việc làm | Mục trong đề (Final.md, câu 1) |
|---|---|---|---|
| `attcard_gui.exe` | C, Win32 | Cấu hình board qua UART, nhận báo cáo quẹt thẻ, lưu CSDL, thống kê và biểu đồ | Mô tả chi tiết ý 1, điểm cộng 1 |
| `attcard_ble.exe` | C, Win32 + WinRT | Bắt gói quảng bá BLE, giải mã, đồ thị RSSI, lưu CSDL | Điểm cộng 2 |
| `ble/ble_scan.py` | Python (bleak) | Như trên nhưng giao diện web, có thêm phân tích từ CSDL | Điểm cộng 2 (bản web) |

Board dùng hai cảm biến ở hai chuẩn giao tiếp khác nhau: RFID RC522 (SPI) và TinyRTC DS1307 (I2C).

## Biên dịch

Cần MinGW gcc (đã thử với MinGW 6.3). Từ thư mục gốc của repo:

```
.\build.bat
```

Lệnh sinh `attcard_gui.exe` và `attcard_ble.exe`. Lần đầu sẽ biên dịch `sqlite/sqlite3.c` thành `sqlite3.o`, mất một lúc.
`att_proto.c` và `att_proto.h` là bản sao giao thức khung UART của firmware (`AttendanceCard/att_proto.c`), đồng bộ lại khi firmware đổi giao thức.

## attcard_gui.exe: cấu hình và thu thập qua UART

Chọn cổng COM của board (VCOM của kit, 115200 8N1), bấm Kết nối. Giao diện tự đọc cấu hình hiện tại.

- Cấu hình gửi xuống board: chu kỳ chống đọc lặp (2 đến 3600 s), thông tin lấy và quảng bá (UID, giờ RTC), chu kỳ quảng bá BLE (100 đến 10000 ms), board có tự gửi báo cáo mỗi lần quẹt thẻ hay không.
- Bộ lọc dữ liệu phía PC trước khi lưu: lưu mọi lượt quẹt, bỏ lượt lặp cùng thẻ trong N giây, hoặc chỉ lưu lượt đầu tiên của mỗi thẻ trong ngày.
- Lệnh: Đọc cấu hình, Áp dụng cấu hình, Đặt giờ RTC theo PC, Đọc thẻ ngay, Kiểm tra kết nối.
- Mỗi lượt quẹt qua bộ lọc được ghi vào bảng `scans` và hiện trong danh sách lịch sử.
- Thống kê từ CSDL: biểu đồ cột số lượt quẹt theo thẻ hoặc theo giờ trong ngày, kèm số liệu tổng.

Khung truyền: `[0xAA][LEN][CMD][SEQ][PAYLOAD][CRC_H][CRC_L]`, CRC-16/CCITT-FALSE trên LEN, CMD, SEQ, PAYLOAD.
Lệnh PC gửi dùng SEQ từ 1 đến 255. Báo cáo board tự gửi khi quẹt thẻ có SEQ 0, nhờ đó PC phân biệt được với trả lời lệnh.

## attcard_ble.exe: bắt gói quảng bá bằng C

Quét BLE bằng WinRT `BluetoothLEAdvertisementWatcher` (gọi qua COM vtable, không cần SDK Windows).
Bật Bluetooth của Windows, chạy `attcard_ble.exe`, bấm Bắt đầu quét.

- Chỉ hiện thiết bị có tên bắt đầu bằng `ATT`. Để trống ô tên thì thấy mọi thiết bị BLE xung quanh.
- Gói của board: company ID `0x02FF` rồi 16 byte `uid_len, uid[7], giờ, phút, giây, ngày, tháng, năm (BCD), status, seq`. Byte `0xFF` nghĩa là trường không hợp lệ.
- Bảng bên phải giải mã từng trường của thiết bị đang chọn, kèm byte hex gốc.
- Đồ thị RSSI 60 giây gần nhất, có đường ngưỡng yếu −85 dBm.
- Gói có nội dung mới được ghi vào bảng `adv`. Tắt ô "Lưu gói mới" nếu chỉ muốn xem.
- `--demo` giả lập 2 board để xem giao diện khi chưa có phần cứng (ghi vào `attcard_demo.db`, không đụng `attendance.db`).
- `--selftest 10` quét 10 giây không giao diện rồi ghi danh sách thiết bị vào `selftest.txt`.

## ble/ble_scan.py: bản web

```
pip install bleak
python ble\ble_scan.py
```

Mở `http://127.0.0.1:8765/`. Danh sách board, sóng RSSI và độ lệch RTC theo thời gian, hex dump và giải mã gói, nhật ký gói nhận.
Mục "Phân tích dữ liệu đã lưu" đọc bảng `adv` qua `/api/history`: biểu đồ cột số gói theo thẻ hoặc theo giờ, RSSI trung bình, nhỏ nhất, lớn nhất của từng board.

Tham số: `--db <file>`, `--port <cổng>`, `--no-browser`, `--no-ui`, `--seconds <s>`, `--demo` (dữ liệu mẫu, không cần board).

## Cơ sở dữ liệu

```
scans(id, pc_ts, uid, rtc_time, rtc_date, seq, status)              -- attcard_gui, từ UART
adv(id, pc_ts, address, rssi, uid, rtc_time, rtc_date, seq, status) -- attcard_ble và ble_scan.py, từ BLE
```

Mở bằng `sqlite3 attendance.db` hoặc DB Browser for SQLite để xem trực tiếp.
