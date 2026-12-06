# Ứng dụng PC: cấu hình, thu thập, lưu cơ sở dữ liệu, bắt gói quảng bá BLE (đồ án câu 1)

Chỉ gồm phần mềm trên PC. Firmware EFR32xG21 nằm ở repo riêng của nhóm.

Hệ thống: board EFR32xG21 (BRD4180B + BRD4001A) đọc DHT11 (nhiệt độ, độ ẩm, một dây) và TinyRTC DS1307 (giờ, I2C), hiển thị LCD,
quảng bá BLE (tên `ATT-01`) và gửi dữ liệu lên PC qua UART (VCOM, 115200).

Các chương trình dùng chung một file cơ sở dữ liệu SQLite `sensor.db`:

| Chương trình | Ngôn ngữ | Việc làm | Mục trong đề (Final.md, câu 1) |
|---|---|---|---|
| `attcard_gui.exe` | C, Win32 | Cấu hình board qua UART, nhận báo cáo, lưu CSDL, đồ thị và thống kê | Mô tả chi tiết ý 1, điểm cộng 1 |
| `att_cli.exe` | C, console | Cùng việc trên bằng dòng lệnh, xem và thống kê CSDL | Mô tả chi tiết ý 1 |
| `attcard_ble.exe` | C, Win32 + WinRT | Bắt gói quảng bá BLE, giải mã, đồ thị RSSI, lưu CSDL | Điểm cộng 2 |
| `ble/ble_scan.py` | Python (bleak) | Như trên nhưng giao diện web, có đồ thị nhiệt độ, độ ẩm và phân tích CSDL | Điểm cộng 2 (bản web) |

## Biên dịch

Cần MinGW gcc (đã thử với MinGW 6.3). Từ thư mục gốc của repo:

```
.\build.bat
```

Lệnh sinh `attcard_gui.exe`, `attcard_ble.exe`, `att_cli.exe`. Lần đầu sẽ biên dịch `sqlite/sqlite3.c` thành `sqlite3.o`, mất một lúc.
`att_proto.c` và `att_proto.h` là bản sao giao thức UART của firmware, nên khung truyền và CRC khớp với board.

## Khung UART

`[0xAA][LEN][CMD][SEQ][PAYLOAD][CRC_H][CRC_L]`, CRC-16/CCITT-FALSE (poly 0x1021, init 0xFFFF) trên LEN, CMD, SEQ, PAYLOAD. Số nhiều byte ghi big-endian.

| PC gửi | Mã | Payload |
|---|---|---|
| PING | 0x01 | không |
| GET_CONFIG | 0x02 | không |
| SET_CONFIG | 0x03 | 7 byte: chu kỳ mẫu (2), bộ lọc, info_mask, chu kỳ quảng bá (2), tự gửi |
| SET_TIME | 0x04 | 6 byte: năm, tháng, ngày, giờ, phút, giây |
| READ_NOW | 0x05 | không |

Board trả: `0x81` ACK, `0x82` CONFIG (7 byte như SET_CONFIG), `0x83` REPORT, `0x8F` NAK.
REPORT 13 byte: năm, tháng, ngày, giờ, phút, giây, nhiệt độ x10 (có dấu, 2 byte), độ ẩm x10 (2 byte), status, seq (2 byte).
Giới hạn: chu kỳ mẫu 2 đến 3600 s, quảng bá 100 đến 10000 ms, bộ lọc 0 (tắt), 1 (trung bình 3 mẫu), 2 (trung bình 5 mẫu), info_mask 1 đến 7 (bit0 nhiệt độ, bit1 độ ẩm, bit2 giờ).
Status: bit0 DHT11 đọc được, bit1 RTC đọc được, bit2 đã lọc, bit3 DHT11 lỗi nên dùng giá trị cũ.
Lệnh PC gửi dùng SEQ từ 1 đến 255. Báo cáo board tự gửi sau mỗi lần lấy mẫu có SEQ 0, nhờ đó PC phân biệt được với trả lời lệnh.

## attcard_gui.exe

Chọn cổng COM của board (VCOM của kit, 115200 8N1), bấm Kết nối. Giao diện tự đọc cấu hình hiện tại.

- Cấu hình gửi xuống board: chu kỳ lấy mẫu, bộ lọc trung bình trượt, thông tin lấy và quảng bá (nhiệt độ, độ ẩm, giờ), chu kỳ quảng bá BLE, board có tự gửi báo cáo hay không.
- Bộ lọc dữ liệu phía PC trước khi lưu: lưu mọi mẫu, bỏ mẫu lỗi (giá trị cũ), hoặc chỉ lưu khi giá trị đổi.
- Lệnh: Đọc cấu hình, Áp dụng cấu hình, Đặt giờ RTC theo PC, Đọc ngay một mẫu, Kiểm tra kết nối.
- Khung "Dữ liệu mới nhất từ board" hiện nhiệt độ, độ ẩm, giờ RTC, trạng thái DHT11 và RTC.
- Mỗi mẫu board tự gửi (sau bộ lọc) ghi vào bảng `readings` và hiện trong danh sách lịch sử.
- Thống kê từ CSDL: đồ thị đường nhiệt độ hoặc độ ẩm theo thời gian, cột trung bình theo giờ trong ngày, kèm nhỏ nhất, trung bình, lớn nhất.

## att_cli.exe

```
att_cli COM5 ping | get | time | read
att_cli COM5 set 2 1 7 1000 1        chu kỳ mẫu 2 s, lọc 3 mẫu, mask 7, quảng bá 1000 ms, tự gửi bật
att_cli COM5 monitor 60              nhận báo cáo tự gửi 60 s (bỏ số giây: chạy đến Ctrl+C), lưu vào sensor.db
att_cli list 20                      20 bản ghi mới nhất
att_cli stats                        thống kê nhiệt độ, độ ẩm, trung bình theo giờ
```

## attcard_ble.exe: bắt gói quảng bá bằng C

Quét BLE bằng WinRT `BluetoothLEAdvertisementWatcher` (gọi qua COM vtable, không cần SDK Windows).
Bật Bluetooth của Windows, chạy `attcard_ble.exe`, bấm Bắt đầu quét.

- Chỉ hiện thiết bị có tên bắt đầu bằng `ATT`. Để trống ô tên thì thấy mọi thiết bị BLE xung quanh.
- Gói của board: company ID `0x02FF` rồi 12 byte BCD: nhiệt độ x10 (2), độ ẩm x10 (2), giờ, phút, giây, ngày, tháng, năm, status, seq.
  Ví dụ 27,3 °C là `02 73`, 60,5 % là `06 05`. Byte `0xFF` nghĩa là trường không hợp lệ.
- Bảng bên phải giải mã từng trường của thiết bị đang chọn, kèm byte hex gốc.
- Đồ thị RSSI 60 giây gần nhất, có đường ngưỡng yếu −85 dBm.
- Gói có nội dung mới được ghi vào bảng `adv`. Tắt ô "Lưu gói mới" nếu chỉ muốn xem.
- `--demo` giả lập 2 board để xem giao diện khi chưa có phần cứng (ghi vào `attcard_demo.db`, không đụng `sensor.db`).
- `--selftest 10` quét 10 giây không giao diện rồi ghi danh sách thiết bị vào `selftest.txt`.

## ble/ble_scan.py: bản web

```
pip install bleak
python ble\ble_scan.py
```

Mở `http://127.0.0.1:8765/`. Danh sách board với nhiệt độ, độ ẩm, giờ RTC; sóng nhiệt độ, độ ẩm, RSSI và độ lệch RTC theo thời gian; hex dump và giải mã gói; nhật ký gói nhận.
Mục "Phân tích dữ liệu đã lưu" đọc bảng `adv` qua `/api/history`: đồ thị nhiệt độ, độ ẩm theo thời gian, trung bình theo giờ trong ngày, nhỏ nhất, trung bình, lớn nhất, RSSI từng board.

Tham số: `--db <file>`, `--port <cổng>`, `--no-browser`, `--no-ui`, `--seconds <s>`, `--demo` (dữ liệu mẫu, không cần board).

## Gửi dữ liệu BLE lên Supabase (tùy chọn)

`ble/ble_scan.py` có thể gửi mỗi gói mới của board lên một bảng Supabase (qua REST, không cần cài thêm gói nào).

1. Tạo project trên supabase.com, vào **SQL Editor**, dán và chạy `ble/supabase_schema.sql` (tạo bảng `sensor_readings`).
2. Lấy **Project URL** và **anon public key** ở Project Settings, API. Chỉ dùng khóa `anon`, không dùng `service_role`.
3. Đặt biến môi trường rồi chạy như bình thường:

```
export SUPABASE_URL="https://xxxx.supabase.co"
export SUPABASE_KEY="<anon key>"
.venv/bin/python ble/ble_scan.py
```

Không đặt hai biến này thì không gửi gì. `--no-upload` tắt gửi dù đã đặt biến. `--demo` không bao giờ gửi (dữ liệu mẫu).
Không ghi khóa vào file trong repo (repo công khai). Mỗi gói mới thành một dòng: `device, measured_at, rtc_time, rtc_date,
temp_c, hum_pct, rssi, seq, status`; nhiệt độ hoặc độ ẩm lỗi (byte 0xFF) được gửi là NULL, không phải 0.
Gửi chạy nền, theo lô tối đa 50 dòng mỗi 2 giây; mất mạng thì giữ tối đa 1000 dòng và thử lại, dòng bị server từ chối (lỗi 4xx) thì bỏ.
Kiểm thử bằng server giả, không cần mạng hay khóa thật: `python3 ble/test_supabase_uploader.py`.

## Cơ sở dữ liệu

```
readings(id, pc_ts, rtc_time, rtc_date, temp_x10, hum_x10, seq, status)           -- attcard_gui, att_cli, từ UART
adv(id, pc_ts, address, rssi, temp_x10, hum_x10, rtc_time, rtc_date, seq, status)  -- attcard_ble, ble_scan.py, từ BLE
```

`temp_x10` và `hum_x10` là giá trị nhân 10 (273 = 27,3), NULL khi DHT11 lỗi.
Mở bằng `sqlite3 sensor.db` hoặc DB Browser for SQLite để xem trực tiếp.

## Chưa kiểm chứng trên board

Giao thức UART và gói BLE được viết theo mô tả khung truyền của firmware (ví dụ PING seq 1 = `AA 00 01 01 EF 8C` khớp).
Chưa chạy với board thật: mới thử giải mã và giao diện bằng dữ liệu mẫu (`--demo`, CSDL mẫu) và kiểm tra đóng gói bằng chương trình thử.
