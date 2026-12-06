/***************************************************************************//**
 * @file att_proto.c
 * @brief Cài đặt giao thức UART (dùng chung firmware và PC, không phụ thuộc phần cứng).
 ******************************************************************************/
#include <string.h>
#include "att_proto.h"

// Trạng thái bộ phân tích
enum {
  ST_SOF = 0,
  ST_LEN,
  ST_CMD,
  ST_SEQ,
  ST_PAYLOAD,
  ST_CRC_HI,
  ST_CRC_LO
};

uint16_t att_crc16(const uint8_t *data, size_t len)
{
  uint16_t crc = 0xFFFF;
  for (size_t i = 0; i < len; i++) {
    crc ^= (uint16_t)data[i] << 8;
    for (int b = 0; b < 8; b++) {
      crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
    }
  }
  return crc;
}

size_t att_encode(uint8_t *out, size_t cap, uint8_t cmd, uint8_t seq,
                  const uint8_t *payload, uint8_t len)
{
  if (len > ATT_MAX_PAYLOAD || cap < (size_t)len + ATT_FRAME_OVERHEAD) {
    return 0;
  }
  if (len > 0 && payload == NULL) {
    return 0;
  }
  out[0] = ATT_SOF;
  out[1] = len;
  out[2] = cmd;
  out[3] = seq;
  if (len > 0) {
    memcpy(&out[4], payload, len);
  }
  uint16_t crc = att_crc16(&out[1], (size_t)len + 3);   // LEN, CMD, SEQ, PAYLOAD
  out[4 + len] = (uint8_t)(crc >> 8);
  out[5 + len] = (uint8_t)(crc & 0xFF);
  return (size_t)len + ATT_FRAME_OVERHEAD;
}

void att_parser_init(att_parser_t *p)
{
  memset(p, 0, sizeof(*p));
  p->state = ST_SOF;
}

void att_parser_reset(att_parser_t *p)
{
  p->state = ST_SOF;
  p->idx = 0;
}

bool att_parser_busy(const att_parser_t *p)
{
  return p->state != ST_SOF;
}

int att_parser_feed(att_parser_t *p, uint8_t b)
{
  switch (p->state) {
    case ST_SOF:
      if (b == ATT_SOF) {
        p->state = ST_LEN;
      }
      return ATT_PARSE_NONE;

    case ST_LEN:
      if (b > ATT_MAX_PAYLOAD) {
        p->len_errors++;
        // Byte này có thể là đầu của một khung mới
        p->state = (b == ATT_SOF) ? ST_LEN : ST_SOF;
        return ATT_PARSE_LEN;
      }
      p->frame.len = b;
      p->state = ST_CMD;
      return ATT_PARSE_NONE;

    case ST_CMD:
      p->frame.cmd = b;
      p->state = ST_SEQ;
      return ATT_PARSE_NONE;

    case ST_SEQ:
      p->frame.seq = b;
      p->idx = 0;
      p->state = (p->frame.len > 0) ? ST_PAYLOAD : ST_CRC_HI;
      return ATT_PARSE_NONE;

    case ST_PAYLOAD:
      p->frame.payload[p->idx++] = b;
      if (p->idx >= p->frame.len) {
        p->state = ST_CRC_HI;
      }
      return ATT_PARSE_NONE;

    case ST_CRC_HI:
      p->crc_hi = b;
      p->state = ST_CRC_LO;
      return ATT_PARSE_NONE;

    case ST_CRC_LO:
    default: {
      uint8_t buf[3 + ATT_MAX_PAYLOAD];
      buf[0] = p->frame.len;
      buf[1] = p->frame.cmd;
      buf[2] = p->frame.seq;
      if (p->frame.len > 0) {
        memcpy(&buf[3], p->frame.payload, p->frame.len);
      }
      uint16_t calc = att_crc16(buf, (size_t)p->frame.len + 3);
      uint16_t got = (uint16_t)((p->crc_hi << 8) | b);
      p->state = ST_SOF;
      if (calc == got) {
        return ATT_PARSE_FRAME;
      }
      p->crc_errors++;
      return ATT_PARSE_CRC;
    }
  }
}

bool att_cfg_validate(const att_cfg_t *c)
{
  if (c->period_s < ATT_PERIOD_MIN_S || c->period_s > ATT_PERIOD_MAX_S) {
    return false;
  }
  if (c->filter > ATT_FILTER_MA5) {
    return false;
  }
  if (c->info_mask == 0 || (c->info_mask & ~ATT_INFO_ALL) != 0) {
    return false;
  }
  if (c->adv_ms < ATT_ADV_MIN_MS || c->adv_ms > ATT_ADV_MAX_MS) {
    return false;
  }
  if (c->stream > 1) {
    return false;
  }
  return true;
}

void att_cfg_pack(const att_cfg_t *c, uint8_t out[ATT_CFG_PAYLOAD_LEN])
{
  out[0] = (uint8_t)(c->period_s >> 8);
  out[1] = (uint8_t)(c->period_s & 0xFF);
  out[2] = c->filter;
  out[3] = c->info_mask;
  out[4] = (uint8_t)(c->adv_ms >> 8);
  out[5] = (uint8_t)(c->adv_ms & 0xFF);
  out[6] = c->stream;
}

void att_cfg_unpack(const uint8_t in[ATT_CFG_PAYLOAD_LEN], att_cfg_t *c)
{
  c->period_s  = (uint16_t)((in[0] << 8) | in[1]);
  c->filter    = in[2];
  c->info_mask = in[3];
  c->adv_ms    = (uint16_t)((in[4] << 8) | in[5]);
  c->stream    = in[6];
}

void att_report_pack(const att_report_t *r, uint8_t out[ATT_REPORT_PAYLOAD_LEN])
{
  out[0] = r->year;
  out[1] = r->month;
  out[2] = r->day;
  out[3] = r->hour;
  out[4] = r->minute;
  out[5] = r->second;
  out[6] = (uint8_t)((uint16_t)r->temp_x10 >> 8);
  out[7] = (uint8_t)((uint16_t)r->temp_x10 & 0xFF);
  out[8] = (uint8_t)(r->hum_x10 >> 8);
  out[9] = (uint8_t)(r->hum_x10 & 0xFF);
  out[10] = r->status;
  out[11] = (uint8_t)(r->seq >> 8);
  out[12] = (uint8_t)(r->seq & 0xFF);
}

void att_report_unpack(const uint8_t in[ATT_REPORT_PAYLOAD_LEN], att_report_t *r)
{
  r->year = in[0];
  r->month = in[1];
  r->day = in[2];
  r->hour = in[3];
  r->minute = in[4];
  r->second = in[5];
  r->temp_x10 = (int16_t)(uint16_t)((in[6] << 8) | in[7]);
  r->hum_x10 = (uint16_t)((in[8] << 8) | in[9]);
  r->status = in[10];
  r->seq = (uint16_t)((in[11] << 8) | in[12]);
}
