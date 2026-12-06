/***************************************************************************//**
 * @file att_proto.h
 * @brief Giao thức UART giữa PC và EFR32xG21 (dùng chung cho firmware và ứng dụng PC).
 *
 * Khung bản tin:
 *   [0xAA][LEN][CMD][SEQ][PAYLOAD (LEN byte)][CRC_H][CRC_L]
 *   - LEN  : số byte của PAYLOAD (0..ATT_MAX_PAYLOAD)
 *   - CRC  : CRC-16/CCITT-FALSE (poly 0x1021, init 0xFFFF) tính trên LEN,CMD,SEQ,PAYLOAD
 *   - Số nhiều byte đều ghi big-endian.
 *
 * Lệnh PC -> MCU: PING, GET_CONFIG, SET_CONFIG, SET_TIME, READ_NOW
 * Phản hồi MCU -> PC: ACK, CONFIG, REPORT, NAK
 ******************************************************************************/
#ifndef ATT_PROTO_H
#define ATT_PROTO_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ATT_SOF            0xAA
#define ATT_MAX_PAYLOAD    24
#define ATT_FRAME_OVERHEAD 6                         // SOF + LEN + CMD + SEQ + CRC(2)
#define ATT_MAX_FRAME      (ATT_MAX_PAYLOAD + ATT_FRAME_OVERHEAD)

// ---- mã lệnh ----
#define ATT_CMD_PING        0x01
#define ATT_CMD_GET_CONFIG  0x02
#define ATT_CMD_SET_CONFIG  0x03
#define ATT_CMD_SET_TIME    0x04
#define ATT_CMD_READ_NOW    0x05

#define ATT_RSP_ACK         0x81   // [cmd, status]
#define ATT_RSP_CONFIG      0x82   // cấu hình hiện tại
#define ATT_RSP_REPORT      0x83   // kết quả đo
#define ATT_RSP_NAK         0x8F   // [cmd, error]

// ---- mã lỗi trong NAK ----
#define ATT_ERR_BAD_LENGTH  1
#define ATT_ERR_BAD_PARAM   2
#define ATT_ERR_UNKNOWN_CMD 3
#define ATT_ERR_RTC         4

// ---- cờ trạng thái trong REPORT ----
#define ATT_ST_DHT_OK       (1 << 0)   // DHT11 đọc được
#define ATT_ST_RTC_OK       (1 << 1)   // TinyRTC đọc được
#define ATT_ST_FILTERED     (1 << 2)   // giá trị đã qua bộ lọc trung bình trượt
#define ATT_ST_STALE        (1 << 3)   // DHT11 lỗi, đang dùng giá trị cũ

// ---- bộ lọc trung bình trượt trên board ----
#define ATT_FILTER_NONE     0
#define ATT_FILTER_MA3      1          // trung bình trượt 3 mẫu
#define ATT_FILTER_MA5      2          // trung bình trượt 5 mẫu

// ---- thông tin cần lấy (info_mask) ----
#define ATT_INFO_TEMP       (1 << 0)
#define ATT_INFO_HUM        (1 << 1)
#define ATT_INFO_TIME       (1 << 2)
#define ATT_INFO_ALL        0x07

// ---- giới hạn cấu hình ----
#define ATT_PERIOD_MIN_S    2          // chu kỳ lấy mẫu tối thiểu (s)
#define ATT_PERIOD_MAX_S    3600
#define ATT_ADV_MIN_MS      100
#define ATT_ADV_MAX_MS      10000

typedef struct {
  uint8_t  cmd;
  uint8_t  seq;
  uint8_t  len;
  uint8_t  payload[ATT_MAX_PAYLOAD];
} att_frame_t;

typedef struct {
  uint16_t period_s;      // chu kỳ lấy mẫu (s)
  uint8_t  filter;        // ATT_FILTER_*
  uint8_t  info_mask;     // ATT_INFO_*
  uint16_t adv_ms;        // chu kỳ quảng bá BLE (ms)
  uint8_t  stream;        // 1: MCU tự gửi REPORT sau mỗi lần lấy mẫu
} att_cfg_t;

typedef struct {
  uint8_t  year, month, day;        // năm 2 chữ số, nhị phân
  uint8_t  hour, minute, second;
  int16_t  temp_x10;                // nhiệt độ x10 (°C), có dấu
  uint16_t hum_x10;                 // độ ẩm x10 (%)
  uint8_t  status;                  // ATT_ST_*
  uint16_t seq;                     // số thứ tự bản tin
} att_report_t;

#define ATT_CFG_PAYLOAD_LEN     7
#define ATT_TIME_PAYLOAD_LEN    6
#define ATT_REPORT_PAYLOAD_LEN  13

// ---- CRC và mã hoá ----
uint16_t att_crc16(const uint8_t *data, size_t len);

// Mã hoá một khung vào out. Trả về số byte, hoặc 0 nếu lỗi (payload quá dài, out quá nhỏ).
size_t att_encode(uint8_t *out, size_t cap, uint8_t cmd, uint8_t seq,
                  const uint8_t *payload, uint8_t len);

// ---- bộ phân tích khung (nhận từng byte) ----
typedef struct {
  uint8_t  state;
  uint8_t  idx;
  uint8_t  crc_hi;
  att_frame_t frame;
  uint32_t crc_errors;    // số khung sai CRC
  uint32_t len_errors;    // số khung có LEN không hợp lệ
} att_parser_t;

#define ATT_PARSE_NONE   0   // chưa đủ khung
#define ATT_PARSE_FRAME  1   // có khung hợp lệ trong parser->frame
#define ATT_PARSE_CRC   (-1) // khung sai CRC, đã bỏ và tự đồng bộ lại
#define ATT_PARSE_LEN   (-2) // LEN không hợp lệ, đã bỏ

void att_parser_init(att_parser_t *p);
void att_parser_reset(att_parser_t *p);      // bỏ khung đang nhận dở (dùng khi quá thời gian giữa 2 byte)
bool att_parser_busy(const att_parser_t *p); // đang nhận dở một khung
int  att_parser_feed(att_parser_t *p, uint8_t byte);

// ---- đóng gói payload ----
bool att_cfg_validate(const att_cfg_t *c);   // kiểm tra giới hạn
void att_cfg_pack(const att_cfg_t *c, uint8_t out[ATT_CFG_PAYLOAD_LEN]);
void att_cfg_unpack(const uint8_t in[ATT_CFG_PAYLOAD_LEN], att_cfg_t *c);

void att_report_pack(const att_report_t *r, uint8_t out[ATT_REPORT_PAYLOAD_LEN]);
void att_report_unpack(const uint8_t in[ATT_REPORT_PAYLOAD_LEN], att_report_t *r);

#ifdef __cplusplus
}
#endif

#endif // ATT_PROTO_H
