/*
 * att_cli.c - Bản dòng lệnh (Windows, thuần C) của app PC: cấu hình board qua UART, thu thập và xem dữ liệu.
 * Dùng chung att_proto.c với firmware và chung cơ sở dữ liệu sensor.db với attcard_gui.exe.
 *
 *   att_cli COMn ping
 *   att_cli COMn get
 *   att_cli COMn set <chu_ky_s 2-3600> <loc 0|1|2> <mask 1-7> <quang_ba_ms 100-10000> <tu_gui 0|1>
 *   att_cli COMn time                 đặt giờ TinyRTC theo giờ PC
 *   att_cli COMn read                 đọc ngay một mẫu (không lưu)
 *   att_cli COMn monitor [giay]       nhận báo cáo tự gửi, in ra và lưu vào sensor.db (mặc định chạy đến khi Ctrl+C)
 *   att_cli list [n]                  n bản ghi mới nhất trong sensor.db
 *   att_cli stats                     thống kê nhiệt độ, độ ẩm từ sensor.db
 *
 * Biên dịch: xem build.bat.
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "att_proto.h"
#include "sqlite/sqlite3.h"

#define DB_FILE       "sensor.db"
#define REPLY_TIMEOUT 1500

static HANDLE g_port = INVALID_HANDLE_VALUE;
static att_parser_t g_parser;
static uint8_t g_seq;
static sqlite3 *g_db;
static volatile int g_stop;

static BOOL WINAPI on_ctrl(DWORD t) { (void)t; g_stop = 1; return TRUE; }

static int port_open(const char *name)
{
  char path[32];
  DCB dcb;
  COMMTIMEOUTS to;
  snprintf(path, sizeof(path), "\\\\.\\%s", name);
  g_port = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
  if (g_port == INVALID_HANDLE_VALUE) { fprintf(stderr, "Khong mo duoc %s\n", name); return 0; }
  memset(&dcb, 0, sizeof(dcb));
  dcb.DCBlength = sizeof(dcb);
  GetCommState(g_port, &dcb);
  dcb.BaudRate = CBR_115200;
  dcb.ByteSize = 8;
  dcb.Parity = NOPARITY;
  dcb.StopBits = ONESTOPBIT;
  dcb.fBinary = TRUE;
  dcb.fRtsControl = RTS_CONTROL_DISABLE;
  dcb.fDtrControl = DTR_CONTROL_ENABLE;
  SetCommState(g_port, &dcb);
  memset(&to, 0, sizeof(to));
  to.ReadIntervalTimeout = MAXDWORD;
  to.WriteTotalTimeoutConstant = 500;
  SetCommTimeouts(g_port, &to);
  PurgeComm(g_port, PURGE_RXCLEAR | PURGE_TXCLEAR);
  att_parser_init(&g_parser);
  return 1;
}

static int send_cmd(uint8_t cmd, const uint8_t *payload, uint8_t len)
{
  uint8_t buf[ATT_MAX_FRAME];
  DWORD wr = 0;
  size_t n;
  g_seq = (uint8_t)(g_seq % 255 + 1);
  n = att_encode(buf, sizeof(buf), cmd, g_seq, payload, len);
  return n && WriteFile(g_port, buf, (DWORD)n, &wr, NULL) && wr == n;
}

/* Đọc một khung từ cổng; trả về 1 nếu có khung trong g_parser.frame. */
static int read_frame(DWORD wait_ms)
{
  DWORD end = GetTickCount() + wait_ms;
  uint8_t b[64];
  DWORD n;
  do {
    if (ReadFile(g_port, b, sizeof(b), &n, NULL) && n > 0) {
      for (DWORD i = 0; i < n; i++)
        if (att_parser_feed(&g_parser, b[i]) == ATT_PARSE_FRAME) return 1;     /* byte còn lại ở lần gọi sau mất, chấp nhận với CLI */
    } else {
      Sleep(10);
    }
  } while ((LONG)(GetTickCount() - end) < 0 && !g_stop);
  return 0;
}

static void fmt_x10(int v, int ok, char *out)
{
  if (!ok) { strcpy(out, "--"); return; }
  sprintf(out, "%s%d.%d", v < 0 ? "-" : "", abs(v) / 10, abs(v) % 10);
}

static void print_report(const att_report_t *r, const char *prefix)
{
  char tp[16], hm[16], t[16] = "--", d[16] = "--";
  int ok = (r->status & ATT_ST_DHT_OK) != 0;
  fmt_x10(r->temp_x10, ok, tp);
  fmt_x10((int)r->hum_x10, ok, hm);
  if (r->status & ATT_ST_RTC_OK) {
    sprintf(t, "%02u:%02u:%02u", r->hour, r->minute, r->second);
    sprintf(d, "%02u/%02u/20%02u", r->day, r->month, r->year);
  }
  printf("%s%s %s | %s C | %s %% | seq %u%s%s\n", prefix, d, t, tp, hm, r->seq,
         (r->status & ATT_ST_STALE) ? " | gia tri cu" : "", (r->status & ATT_ST_DHT_OK) ? "" : " | DHT11 loi");
}

/* Gửi lệnh rồi đợi khung trả lời có đúng seq. Trả về khung hoặc NULL. */
static const att_frame_t *transact(uint8_t cmd, const uint8_t *payload, uint8_t len)
{
  DWORD end;
  if (!send_cmd(cmd, payload, len)) { fprintf(stderr, "Gui lenh that bai\n"); return NULL; }
  end = GetTickCount() + REPLY_TIMEOUT;
  while ((LONG)(GetTickCount() - end) < 0) {
    if (read_frame(100) && g_parser.frame.seq == g_seq) return &g_parser.frame;
  }
  fprintf(stderr, "Board khong tra loi\n");
  return NULL;
}

static void print_cfg(const att_cfg_t *c)
{
  static const char *flt[] = { "tat", "trung binh 3 mau", "trung binh 5 mau" };
  printf("Chu ky lay mau : %u s\nBo loc board   : %s\nThong tin      : %s%s%s\nChu ky quang ba: %u ms\nTu gui bao cao : %s\n",
         c->period_s, c->filter <= 2 ? flt[c->filter] : "?",
         (c->info_mask & ATT_INFO_TEMP) ? "nhiet do " : "", (c->info_mask & ATT_INFO_HUM) ? "do am " : "",
         (c->info_mask & ATT_INFO_TIME) ? "gio" : "", c->adv_ms, c->stream ? "bat" : "tat");
}

static int expect_ok(const att_frame_t *f)
{
  if (!f) return 1;
  if (f->cmd == ATT_RSP_NAK) { fprintf(stderr, "Board tu choi lenh (ma loi %u)\n", f->len >= 2 ? f->payload[1] : 0); return 1; }
  return 0;
}

/* ---- cơ sở dữ liệu ---- */
static int db_open(void)
{
  if (sqlite3_open(DB_FILE, &g_db) != SQLITE_OK) { fprintf(stderr, "Khong mo duoc %s\n", DB_FILE); return 0; }
  sqlite3_exec(g_db,
    "CREATE TABLE IF NOT EXISTS readings("
    " id INTEGER PRIMARY KEY AUTOINCREMENT, pc_ts TEXT NOT NULL,"
    " rtc_time TEXT, rtc_date TEXT, temp_x10 INTEGER, hum_x10 INTEGER, seq INTEGER, status INTEGER);"
    "CREATE INDEX IF NOT EXISTS idx_readings_ts ON readings(pc_ts);", NULL, NULL, NULL);
  return 1;
}

static void db_save(const att_report_t *r)
{
  sqlite3_stmt *st;
  char ts[24], t[16] = "--", d[16] = "--";
  time_t now = time(NULL);
  strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", localtime(&now));
  if (r->status & ATT_ST_RTC_OK) {
    sprintf(t, "%02u:%02u:%02u", r->hour, r->minute, r->second);
    sprintf(d, "%02u/%02u/20%02u", r->day, r->month, r->year);
  }
  if (sqlite3_prepare_v2(g_db,
        "INSERT INTO readings(pc_ts,rtc_time,rtc_date,temp_x10,hum_x10,seq,status) VALUES(?,?,?,?,?,?,?)", -1, &st, NULL) != SQLITE_OK)
    return;
  sqlite3_bind_text(st, 1, ts, -1, SQLITE_STATIC);
  sqlite3_bind_text(st, 2, t, -1, SQLITE_STATIC);
  sqlite3_bind_text(st, 3, d, -1, SQLITE_STATIC);
  if (r->status & ATT_ST_DHT_OK) { sqlite3_bind_int(st, 4, r->temp_x10); sqlite3_bind_int(st, 5, r->hum_x10); }
  else { sqlite3_bind_null(st, 4); sqlite3_bind_null(st, 5); }
  sqlite3_bind_int(st, 6, r->seq);
  sqlite3_bind_int(st, 7, r->status);
  sqlite3_step(st);
  sqlite3_finalize(st);
}

static int cmd_list(int n)
{
  sqlite3_stmt *st;
  char sql[160];
  if (!db_open()) return 1;
  sprintf(sql, "SELECT id,pc_ts,rtc_time,rtc_date,temp_x10,hum_x10,seq FROM readings ORDER BY id DESC LIMIT %d", n);
  if (sqlite3_prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK) return 1;
  printf("%-6s %-19s %-9s %-11s %7s %6s %5s\n", "id", "gio PC", "gio RTC", "ngay RTC", "C", "%RH", "seq");
  while (sqlite3_step(st) == SQLITE_ROW) {
    char tp[16], hm[16];
    int has = sqlite3_column_type(st, 4) != SQLITE_NULL;
    fmt_x10(sqlite3_column_int(st, 4), has, tp);
    fmt_x10(sqlite3_column_int(st, 5), has, hm);
    printf("%-6d %-19s %-9s %-11s %7s %6s %5d\n", sqlite3_column_int(st, 0), sqlite3_column_text(st, 1),
           sqlite3_column_text(st, 2), sqlite3_column_text(st, 3), tp, hm, sqlite3_column_int(st, 6));
  }
  sqlite3_finalize(st);
  sqlite3_close(g_db);
  return 0;
}

static int cmd_stats(void)
{
  sqlite3_stmt *st;
  if (!db_open()) return 1;
  if (sqlite3_prepare_v2(g_db,
        "SELECT COUNT(*), COUNT(temp_x10), MIN(temp_x10), AVG(temp_x10), MAX(temp_x10), MIN(hum_x10), AVG(hum_x10), MAX(hum_x10),"
        " IFNULL(MIN(pc_ts),''), IFNULL(MAX(pc_ts),'') FROM readings", -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) {
    printf("So mau          : %d (hop le %d)\nKhoang thoi gian: %s -> %s\n", sqlite3_column_int(st, 0), sqlite3_column_int(st, 1),
           sqlite3_column_text(st, 8), sqlite3_column_text(st, 9));
    if (sqlite3_column_int(st, 1) > 0) {
      printf("Nhiet do (C)    : nho nhat %.1f, trung binh %.1f, lon nhat %.1f\n", sqlite3_column_int(st, 2) / 10.0,
             sqlite3_column_double(st, 3) / 10.0, sqlite3_column_int(st, 4) / 10.0);
      printf("Do am (%%)       : nho nhat %.1f, trung binh %.1f, lon nhat %.1f\n", sqlite3_column_int(st, 5) / 10.0,
             sqlite3_column_double(st, 6) / 10.0, sqlite3_column_int(st, 7) / 10.0);
    }
  }
  sqlite3_finalize(st);
  if (sqlite3_prepare_v2(g_db,
        "SELECT CAST(strftime('%H', pc_ts) AS INTEGER) h, COUNT(*), AVG(temp_x10), AVG(hum_x10) FROM readings"
        " WHERE temp_x10 IS NOT NULL GROUP BY h ORDER BY h", -1, &st, NULL) == SQLITE_OK) {
    printf("\n%-5s %6s %8s %8s\n", "gio", "mau", "C TB", "%RH TB");
    while (sqlite3_step(st) == SQLITE_ROW)
      printf("%-5d %6d %8.1f %8.1f\n", sqlite3_column_int(st, 0), sqlite3_column_int(st, 1),
             sqlite3_column_double(st, 2) / 10.0, sqlite3_column_double(st, 3) / 10.0);
    sqlite3_finalize(st);
  }
  sqlite3_close(g_db);
  return 0;
}

static void usage(void)
{
  fprintf(stderr,
    "Cach dung:\n"
    "  att_cli COMn ping | get | time | read\n"
    "  att_cli COMn set <chu_ky_s 2-3600> <loc 0|1|2> <mask 1-7> <quang_ba_ms 100-10000> <tu_gui 0|1>\n"
    "  att_cli COMn monitor [giay]     nhan bao cao tu gui, luu vao %s\n"
    "  att_cli list [n]                n ban ghi moi nhat\n"
    "  att_cli stats                   thong ke tu %s\n", DB_FILE, DB_FILE);
}

int main(int argc, char **argv)
{
  const att_frame_t *f;
  const char *cmd;
  if (argc >= 2 && !strcmp(argv[1], "stats")) return cmd_stats();
  if (argc >= 2 && !strcmp(argv[1], "list")) return cmd_list(argc >= 3 ? atoi(argv[2]) : 20);
  if (argc < 3) { usage(); return 2; }
  cmd = argv[2];
  SetConsoleCtrlHandler(on_ctrl, TRUE);
  if (!port_open(argv[1])) return 1;

  if (!strcmp(cmd, "ping")) {
    f = transact(ATT_CMD_PING, NULL, 0);
    if (expect_ok(f) || !f) return 1;
    puts("Board tra loi (ACK)");
  } else if (!strcmp(cmd, "get")) {
    att_cfg_t c;
    f = transact(ATT_CMD_GET_CONFIG, NULL, 0);
    if (expect_ok(f) || !f || f->cmd != ATT_RSP_CONFIG || f->len != ATT_CFG_PAYLOAD_LEN) return 1;
    att_cfg_unpack(f->payload, &c);
    print_cfg(&c);
  } else if (!strcmp(cmd, "set")) {
    att_cfg_t c;
    uint8_t p[ATT_CFG_PAYLOAD_LEN];
    if (argc != 8) { usage(); return 2; }
    c.period_s = (uint16_t)atoi(argv[3]);
    c.filter = (uint8_t)atoi(argv[4]);
    c.info_mask = (uint8_t)atoi(argv[5]);
    c.adv_ms = (uint16_t)atoi(argv[6]);
    c.stream = (uint8_t)atoi(argv[7]);
    if (!att_cfg_validate(&c)) { fprintf(stderr, "Tham so ngoai gioi han\n"); return 2; }
    att_cfg_pack(&c, p);
    f = transact(ATT_CMD_SET_CONFIG, p, ATT_CFG_PAYLOAD_LEN);
    if (expect_ok(f) || !f) return 1;
    if (f->cmd == ATT_RSP_CONFIG && f->len == ATT_CFG_PAYLOAD_LEN) {
      att_cfg_t got;
      att_cfg_unpack(f->payload, &got);
      puts("Board xac nhan cau hinh:");
      print_cfg(&got);
    } else {
      puts("Board da nhan (ACK)");
    }
  } else if (!strcmp(cmd, "time")) {
    SYSTEMTIME st;
    uint8_t p[ATT_TIME_PAYLOAD_LEN];
    GetLocalTime(&st);
    p[0] = (uint8_t)(st.wYear % 100); p[1] = (uint8_t)st.wMonth; p[2] = (uint8_t)st.wDay;
    p[3] = (uint8_t)st.wHour; p[4] = (uint8_t)st.wMinute; p[5] = (uint8_t)st.wSecond;
    f = transact(ATT_CMD_SET_TIME, p, ATT_TIME_PAYLOAD_LEN);
    if (expect_ok(f) || !f) return 1;
    printf("Da dat gio TinyRTC = %02d:%02d:%02d %02d/%02d/%d\n", st.wHour, st.wMinute, st.wSecond, st.wDay, st.wMonth, st.wYear);
  } else if (!strcmp(cmd, "read")) {
    att_report_t r;
    f = transact(ATT_CMD_READ_NOW, NULL, 0);
    if (expect_ok(f) || !f || f->cmd != ATT_RSP_REPORT || f->len != ATT_REPORT_PAYLOAD_LEN) return 1;
    att_report_unpack(f->payload, &r);
    print_report(&r, "");
  } else if (!strcmp(cmd, "monitor")) {
    DWORD end = argc >= 4 ? GetTickCount() + (DWORD)atoi(argv[3]) * 1000 : 0;
    int saved = 0;
    if (!db_open()) return 1;
    printf("Nhan bao cao tu gui, luu vao %s. Ctrl+C de dung.\n", DB_FILE);
    while (!g_stop && (!end || (LONG)(GetTickCount() - end) < 0)) {
      if (read_frame(200) && g_parser.frame.cmd == ATT_RSP_REPORT && g_parser.frame.len == ATT_REPORT_PAYLOAD_LEN &&
          g_parser.frame.seq == 0) {
        att_report_t r;
        att_report_unpack(g_parser.frame.payload, &r);
        print_report(&r, "");
        db_save(&r);
        saved++;
      }
    }
    printf("Da luu %d mau\n", saved);
    sqlite3_close(g_db);
  } else {
    usage();
    return 2;
  }
  CloseHandle(g_port);
  return 0;
}
