/*
 * attcard_gui.c - Giao diện PC (Win32, thuần C) cho đồ án câu 1: đo nhiệt độ, độ ẩm (DHT11) và giờ (TinyRTC DS1307).
 *
 * - Nói chuyện với firmware qua UART bằng giao thức khung att_proto (dùng chung file att_proto.c/.h với MCU).
 * - Cấu hình: chu kỳ lấy mẫu, bộ lọc trung bình trượt, thông tin gửi đi, chu kỳ quảng bá BLE, chế độ tự gửi báo cáo.
 * - Bộ lọc dữ liệu phía PC trước khi lưu: lưu mọi mẫu, bỏ mẫu lỗi (giá trị cũ), hoặc chỉ lưu khi giá trị đổi.
 * - Đặt giờ TinyRTC theo giờ PC, đọc ngay một mẫu, kiểm tra kết nối.
 * - Mỗi mẫu board tự gửi được lưu vào SQLite (sensor.db) và hiện trong danh sách.
 * - Thống kê từ cơ sở dữ liệu: đồ thị nhiệt độ, độ ẩm theo thời gian và trung bình theo giờ trong ngày.
 *
 * Biên dịch: xem build.bat.
 */
#define UNICODE
#define _UNICODE
#define _WIN32_IE 0x0600
#include <windows.h>
#include <commctrl.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <time.h>
#include "att_proto.h"
#include "sqlite/sqlite3.h"

#define DB_FILE        "sensor.db"
#define LIST_MAX_ROWS  500
#define REPLY_TIMEOUT  1500      /* ms chờ phản hồi một lệnh */
#define LINE_N         120       /* số mẫu gần nhất trên đồ thị đường */
#define NCOL           7

/* ---- ID điều khiển ---- */
enum {
  IDC_COM = 100, IDC_REFRESH, IDC_CONNECT, IDC_LINK,
  IDC_PERIOD, IDC_ADV, IDC_BFILTER, IDC_FILTER, IDC_CK_TEMP, IDC_CK_HUM, IDC_CK_TIME, IDC_CK_STREAM,
  IDC_GET, IDC_SET, IDC_SETTIME, IDC_READNOW, IDC_PING,
  IDC_V_TEMP, IDC_V_HUM, IDC_V_TIME, IDC_V_NOTE,
  IDC_LIST, IDC_MODE, IDC_CHART_REFRESH, IDC_CHART, IDC_SUMMARY, IDC_STATUS,
  IDT_POLL = 1
};

/* ---- trạng thái ---- */
static HINSTANCE g_inst;
static HWND g_wnd, g_com, g_link, g_list, g_mode, g_chart, g_summary, g_status, g_filter, g_bfilter;
static HWND g_v_temp, g_v_hum, g_v_time, g_v_note;
static HFONT g_font, g_font_small, g_font_big;
static HANDLE g_port = INVALID_HANDLE_VALUE;
static att_parser_t g_parser;
static att_cfg_t g_cfg;
static uint8_t g_seq;
static uint8_t g_pending_cmd;
static uint8_t g_pending_seq;
static DWORD g_pending_until;
static sqlite3 *g_db;

static int g_last_t = -32768, g_last_h = -1;                /* mẫu đã lưu gần nhất, cho bộ lọc kiểu 2 */
static unsigned g_dropped;                                   /* số mẫu bị bộ lọc bỏ qua */

typedef struct { double v[LINE_N]; int n; int bars; int hour[24]; int unit_temp; } series_t;
static series_t g_ser;

/* ---- tiện ích ---- */
static void set_status(const wchar_t *fmt, ...)
{
  wchar_t buf[256];
  va_list ap;
  va_start(ap, fmt);
  _vsnwprintf(buf, 255, fmt, ap);
  va_end(ap);
  buf[255] = 0;
  SetWindowTextW(g_status, buf);
}

static void utf8_to_w(const char *s, wchar_t *out, int cap)
{
  if (!s) s = "";
  if (MultiByteToWideChar(CP_UTF8, 0, s, -1, out, cap) == 0) out[0] = 0;
}

static int dht_ok(const att_report_t *r)
{
  return (r->status & ATT_ST_DHT_OK) && !(r->status & ATT_ST_STALE);
}

static void fmt_temp(const att_report_t *r, char *out)    /* out >= 12 */
{
  int v = r->temp_x10, neg = v < 0;
  if (!(r->status & ATT_ST_DHT_OK)) { strcpy(out, "--"); return; }
  if (neg) v = -v;
  sprintf(out, "%s%d.%d", neg ? "-" : "", v / 10, v % 10);
}

static void fmt_hum(const att_report_t *r, char *out)
{
  if (!(r->status & ATT_ST_DHT_OK)) { strcpy(out, "--"); return; }
  sprintf(out, "%u.%u", r->hum_x10 / 10, r->hum_x10 % 10);
}

static void rtc_text(const att_report_t *r, char *t, char *d)
{
  if (r->status & ATT_ST_RTC_OK) {
    sprintf(t, "%02u:%02u:%02u", r->hour, r->minute, r->second);
    sprintf(d, "%02u/%02u/20%02u", r->day, r->month, r->year);
  } else {
    strcpy(t, "--");
    strcpy(d, "--");
  }
}

/* ---- cơ sở dữ liệu ---- */
static void db_open(void)
{
  if (sqlite3_open(DB_FILE, &g_db) != SQLITE_OK) { g_db = NULL; return; }
  sqlite3_exec(g_db,
    "CREATE TABLE IF NOT EXISTS readings("
    " id INTEGER PRIMARY KEY AUTOINCREMENT, pc_ts TEXT NOT NULL,"
    " rtc_time TEXT, rtc_date TEXT, temp_x10 INTEGER, hum_x10 INTEGER, seq INTEGER, status INTEGER);"
    "CREATE INDEX IF NOT EXISTS idx_readings_ts ON readings(pc_ts);", NULL, NULL, NULL);
}

static void db_insert(const char *ts, const att_report_t *r, const char *rt, const char *rd)
{
  sqlite3_stmt *st;
  if (!g_db) return;
  if (sqlite3_prepare_v2(g_db,
        "INSERT INTO readings(pc_ts,rtc_time,rtc_date,temp_x10,hum_x10,seq,status) VALUES(?,?,?,?,?,?,?)", -1, &st, NULL) != SQLITE_OK)
    return;
  sqlite3_bind_text(st, 1, ts, -1, SQLITE_STATIC);
  sqlite3_bind_text(st, 2, rt, -1, SQLITE_STATIC);
  sqlite3_bind_text(st, 3, rd, -1, SQLITE_STATIC);
  if (r->status & ATT_ST_DHT_OK) {
    sqlite3_bind_int(st, 4, r->temp_x10);
    sqlite3_bind_int(st, 5, r->hum_x10);
  } else {
    sqlite3_bind_null(st, 4);
    sqlite3_bind_null(st, 5);
  }
  sqlite3_bind_int(st, 6, r->seq);
  sqlite3_bind_int(st, 7, r->status);
  sqlite3_step(st);
  sqlite3_finalize(st);
}

/* ---- bộ lọc dữ liệu phía PC ---- */
static BOOL filter_allows(const att_report_t *r)
{
  int mode = (int)SendMessageW(g_filter, CB_GETCURSEL, 0, 0);
  if (mode == 1) return dht_ok(r);                           /* bỏ mẫu lỗi hoặc giá trị cũ */
  if (mode == 2) {                                           /* chỉ lưu khi giá trị đổi */
    if (!dht_ok(r)) return FALSE;
    if (r->temp_x10 == g_last_t && (int)r->hum_x10 == g_last_h) return FALSE;
  }
  return TRUE;
}

/* ---- danh sách lịch sử ---- */
static void list_insert(int idx, const char *c[NCOL])
{
  wchar_t w[NCOL][40];
  LVITEMW it;
  int row;
  for (int k = 0; k < NCOL; k++) utf8_to_w(c[k], w[k], 40);
  memset(&it, 0, sizeof(it));
  it.mask = LVIF_TEXT;
  it.iItem = idx;
  it.pszText = w[0];
  row = (int)SendMessageW(g_list, LVM_INSERTITEMW, 0, (LPARAM)&it);
  for (int k = 1; k < NCOL; k++) {
    LVITEMW s;
    memset(&s, 0, sizeof(s));
    s.iSubItem = k;
    s.pszText = w[k];
    SendMessageW(g_list, LVM_SETITEMTEXTW, (WPARAM)row, (LPARAM)&s);
  }
}

static void x10_text(sqlite3_stmt *st, int col, char *out)
{
  int v, neg;
  if (sqlite3_column_type(st, col) == SQLITE_NULL) { strcpy(out, "--"); return; }
  v = sqlite3_column_int(st, col);
  neg = v < 0;
  if (neg) v = -v;
  sprintf(out, "%s%d.%d", neg ? "-" : "", v / 10, v % 10);
}

static void list_load_recent(void)
{
  sqlite3_stmt *st;
  if (!g_db) return;
  if (sqlite3_prepare_v2(g_db,
        "SELECT id,pc_ts,rtc_time,rtc_date,temp_x10,hum_x10,seq FROM readings ORDER BY id DESC LIMIT 200", -1, &st, NULL) != SQLITE_OK)
    return;
  while (sqlite3_step(st) == SQLITE_ROW) {
    char id[16], tp[16], hm[16], seq[16];
    const char *c[NCOL];
    sprintf(id, "%d", sqlite3_column_int(st, 0));
    sprintf(seq, "%d", sqlite3_column_int(st, 6));
    x10_text(st, 4, tp);
    x10_text(st, 5, hm);
    c[0] = id;
    c[1] = (const char *)sqlite3_column_text(st, 1);
    c[2] = (const char *)sqlite3_column_text(st, 2);
    c[3] = (const char *)sqlite3_column_text(st, 3);
    c[4] = tp; c[5] = hm; c[6] = seq;
    for (int k = 1; k < 4; k++) if (!c[k]) c[k] = "";
    list_insert((int)SendMessageW(g_list, LVM_GETITEMCOUNT, 0, 0), c);
  }
  sqlite3_finalize(st);
}

/* ---- thống kê và đồ thị ---- */
static void chart_reload(void)
{
  sqlite3_stmt *st;
  int mode = (int)SendMessageW(g_mode, CB_GETCURSEL, 0, 0);
  const char *col;
  char sql[256];

  if (mode < 0) mode = 0;
  col = (mode == 0 || mode == 2) ? "temp_x10" : "hum_x10";
  memset(&g_ser, 0, sizeof(g_ser));
  g_ser.bars = mode >= 2;
  g_ser.unit_temp = (mode == 0 || mode == 2);
  if (g_db) {
    if (!g_ser.bars) {
      double tmp[LINE_N];
      int n = 0;
      sprintf(sql, "SELECT %s FROM readings WHERE %s IS NOT NULL ORDER BY id DESC LIMIT %d", col, col, LINE_N);
      if (sqlite3_prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW && n < LINE_N) tmp[n++] = sqlite3_column_int(st, 0) / 10.0;
        sqlite3_finalize(st);
      }
      for (int i = 0; i < n; i++) g_ser.v[i] = tmp[n - 1 - i];     /* cũ -> mới */
      g_ser.n = n;
    } else {
      sprintf(sql, "SELECT CAST(strftime('%%H', pc_ts) AS INTEGER), AVG(%s) FROM readings WHERE %s IS NOT NULL GROUP BY 1", col, col);
      if (sqlite3_prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW) {
          int h = sqlite3_column_int(st, 0);
          if (h >= 0 && h < 24) { g_ser.v[h] = sqlite3_column_double(st, 1) / 10.0; g_ser.hour[h] = 1; g_ser.n++; }
        }
        sqlite3_finalize(st);
      }
    }
    if (sqlite3_prepare_v2(g_db,
          "SELECT COUNT(*), MIN(temp_x10), AVG(temp_x10), MAX(temp_x10), MIN(hum_x10), AVG(hum_x10), MAX(hum_x10) FROM readings",
          -1, &st, NULL) == SQLITE_OK) {
      if (sqlite3_step(st) == SQLITE_ROW) {
        wchar_t sum[240];
        if (sqlite3_column_type(st, 1) == SQLITE_NULL)
          _snwprintf(sum, 239, L"Tổng %d mẫu. Chưa có mẫu hợp lệ.", sqlite3_column_int(st, 0));
        else
          _snwprintf(sum, 239, L"Tổng %d mẫu\r\nNhiệt độ nhỏ nhất %.1f, trung bình %.1f, lớn nhất %.1f °C\r\nĐộ ẩm nhỏ nhất %.1f, trung bình %.1f, lớn nhất %.1f %%",
                     sqlite3_column_int(st, 0),
                     sqlite3_column_int(st, 1) / 10.0, sqlite3_column_double(st, 2) / 10.0, sqlite3_column_int(st, 3) / 10.0,
                     sqlite3_column_int(st, 4) / 10.0, sqlite3_column_double(st, 5) / 10.0, sqlite3_column_int(st, 6) / 10.0);
        SetWindowTextW(g_summary, sum);
      }
      sqlite3_finalize(st);
    }
  }
  InvalidateRect(g_chart, NULL, TRUE);
}

static LRESULT CALLBACK chart_proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
  if (m == WM_PAINT) {
    PAINTSTRUCT ps;
    RECT rc;
    HDC dc = BeginPaint(h, &ps);
    int L = 40, T = 14, B = 26, R = 12, W, H, i;
    COLORREF cl = g_ser.unit_temp ? RGB(196, 82, 32) : RGB(28, 104, 176);
    HBRUSH bar = CreateSolidBrush(cl);
    HPEN grid = CreatePen(PS_SOLID, 1, RGB(214, 218, 224));
    HPEN axis = CreatePen(PS_SOLID, 1, RGB(120, 126, 136));
    HPEN line = CreatePen(PS_SOLID, 2, cl);

    GetClientRect(h, &rc);
    FillRect(dc, &rc, (HBRUSH)GetStockObject(WHITE_BRUSH));
    W = rc.right - L - R;
    H = rc.bottom - T - B;
    SetBkMode(dc, TRANSPARENT);
    SelectObject(dc, g_font_small);

    if (g_ser.n == 0) {
      RECT r2 = rc;
      SetTextColor(dc, RGB(79, 87, 102));
      DrawTextW(dc, L"Chưa có dữ liệu. Kết nối board để thấy đồ thị.", -1, &r2, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    } else {
      double lo = 1e9, hi = -1e9, span;
      int cnt = g_ser.bars ? 24 : g_ser.n;
      for (i = 0; i < cnt; i++) {
        if (g_ser.bars && !g_ser.hour[i]) continue;
        if (g_ser.v[i] < lo) lo = g_ser.v[i];
        if (g_ser.v[i] > hi) hi = g_ser.v[i];
      }
      if (g_ser.bars) {
        lo = 0;
      } else {
        double pad = (hi - lo) * 0.15 + 0.5;
        lo -= pad;
        hi += pad;
      }
      span = hi - lo;
      if (span < 1.0) span = 1.0;

      SetTextColor(dc, RGB(79, 87, 102));
      for (i = 0; i <= 4; i++) {
        int y = T + H - H * i / 4;
        wchar_t t[16];
        RECT tr;
        SelectObject(dc, grid);
        MoveToEx(dc, L, y, NULL);
        LineTo(dc, L + W, y);
        _snwprintf(t, 15, L"%.1f", lo + span * i / 4);
        tr.left = 0; tr.right = L - 5; tr.top = y - 8; tr.bottom = y + 8;
        DrawTextW(dc, t, -1, &tr, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
      }
      SelectObject(dc, axis);
      MoveToEx(dc, L, T, NULL);
      LineTo(dc, L, T + H);
      LineTo(dc, L + W, T + H);

      if (g_ser.bars) {
        int slot = W / 24;
        RECT tr2;
        for (i = 0; i < 24; i++) {
          RECT br, tr;
          wchar_t t[8];
          if (g_ser.hour[i]) {
            br.left = L + i * slot + slot / 5; br.right = L + (i + 1) * slot - slot / 5;
            br.top = T + H - (int)(H * (g_ser.v[i] - lo) / span); br.bottom = T + H;
            FillRect(dc, &br, bar);
          }
          if (i % 3 == 0) {
            _snwprintf(t, 7, L"%d", i);
            tr.left = L + i * slot - 6; tr.right = L + (i + 1) * slot + 6; tr.top = T + H + 4; tr.bottom = rc.bottom;
            DrawTextW(dc, t, -1, &tr, DT_CENTER | DT_SINGLELINE);
          }
        }
        tr2.left = L; tr2.top = T + H + 4; tr2.right = rc.right - 2; tr2.bottom = rc.bottom;
        DrawTextW(dc, L"giờ", -1, &tr2, DT_RIGHT | DT_SINGLELINE);
      } else {
        RECT tr;
        SelectObject(dc, line);
        for (i = 0; i < g_ser.n; i++) {
          int x = L + (g_ser.n > 1 ? W * i / (g_ser.n - 1) : W / 2);
          int y = T + H - (int)(H * (g_ser.v[i] - lo) / span);
          if (i == 0) MoveToEx(dc, x, y, NULL); else LineTo(dc, x, y);
        }
        tr.left = L; tr.top = T + H + 4; tr.right = rc.right - R; tr.bottom = rc.bottom;
        DrawTextW(dc, L"cũ", -1, &tr, DT_LEFT | DT_SINGLELINE);
        DrawTextW(dc, L"mới", -1, &tr, DT_RIGHT | DT_SINGLELINE);
      }
    }
    DeleteObject(bar);
    DeleteObject(grid);
    DeleteObject(axis);
    DeleteObject(line);
    EndPaint(h, &ps);
    return 0;
  }
  return DefWindowProcW(h, m, w, l);
}

/* ---- cấu hình <-> giao diện ---- */
static void cfg_to_ui(void)
{
  SetDlgItemInt(g_wnd, IDC_PERIOD, g_cfg.period_s, FALSE);
  SetDlgItemInt(g_wnd, IDC_ADV, g_cfg.adv_ms, FALSE);
  SendMessageW(g_bfilter, CB_SETCURSEL, g_cfg.filter <= ATT_FILTER_MA5 ? g_cfg.filter : 0, 0);
  CheckDlgButton(g_wnd, IDC_CK_TEMP, (g_cfg.info_mask & ATT_INFO_TEMP) ? BST_CHECKED : BST_UNCHECKED);
  CheckDlgButton(g_wnd, IDC_CK_HUM, (g_cfg.info_mask & ATT_INFO_HUM) ? BST_CHECKED : BST_UNCHECKED);
  CheckDlgButton(g_wnd, IDC_CK_TIME, (g_cfg.info_mask & ATT_INFO_TIME) ? BST_CHECKED : BST_UNCHECKED);
  CheckDlgButton(g_wnd, IDC_CK_STREAM, g_cfg.stream ? BST_CHECKED : BST_UNCHECKED);
}

static BOOL cfg_from_ui(att_cfg_t *c)
{
  BOOL ok1, ok2;
  UINT p = GetDlgItemInt(g_wnd, IDC_PERIOD, &ok1, FALSE);
  UINT a = GetDlgItemInt(g_wnd, IDC_ADV, &ok2, FALSE);
  if (!ok1 || !ok2 || p > 0xFFFF || a > 0xFFFF) return FALSE;
  c->period_s = (uint16_t)p;
  c->adv_ms = (uint16_t)a;
  c->filter = (uint8_t)SendMessageW(g_bfilter, CB_GETCURSEL, 0, 0);
  c->info_mask = 0;
  if (IsDlgButtonChecked(g_wnd, IDC_CK_TEMP)) c->info_mask |= ATT_INFO_TEMP;
  if (IsDlgButtonChecked(g_wnd, IDC_CK_HUM)) c->info_mask |= ATT_INFO_HUM;
  if (IsDlgButtonChecked(g_wnd, IDC_CK_TIME)) c->info_mask |= ATT_INFO_TIME;
  c->stream = IsDlgButtonChecked(g_wnd, IDC_CK_STREAM) ? 1 : 0;
  return att_cfg_validate(c);
}

/* ---- cổng nối tiếp ---- */
static void ui_connected(BOOL on)
{
  static const int ids[] = { IDC_GET, IDC_SET, IDC_SETTIME, IDC_READNOW, IDC_PING };
  for (int i = 0; i < 5; i++) EnableWindow(GetDlgItem(g_wnd, ids[i]), on);
  EnableWindow(g_com, !on);
  EnableWindow(GetDlgItem(g_wnd, IDC_REFRESH), !on);
  SetDlgItemTextW(g_wnd, IDC_CONNECT, on ? L"Ngắt kết nối" : L"Kết nối");
  SetWindowTextW(g_link, on ? L"Đã kết nối" : L"Chưa kết nối");
}

static void ports_refresh(void)
{
  wchar_t name[16], path[24];
  SendMessageW(g_com, CB_RESETCONTENT, 0, 0);
  for (int n = 1; n <= 32; n++) {
    HANDLE h;
    _snwprintf(name, 15, L"COM%d", n);
    _snwprintf(path, 23, L"\\\\.\\COM%d", n);
    h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    if (h != INVALID_HANDLE_VALUE || GetLastError() == ERROR_ACCESS_DENIED)
      SendMessageW(g_com, CB_ADDSTRING, 0, (LPARAM)name);
  }
  if (SendMessageW(g_com, CB_GETCOUNT, 0, 0) > 0) SendMessageW(g_com, CB_SETCURSEL, 0, 0);
  else set_status(L"Không thấy cổng COM nào. Cắm board rồi bấm Làm mới.");
}

static void port_close(void)
{
  if (g_port != INVALID_HANDLE_VALUE) { CloseHandle(g_port); g_port = INVALID_HANDLE_VALUE; }
  g_pending_cmd = 0;
  ui_connected(FALSE);
}

static BOOL send_cmd(uint8_t cmd, const uint8_t *payload, uint8_t len)
{
  uint8_t buf[ATT_MAX_FRAME];
  DWORD wr = 0;
  size_t n;
  if (g_port == INVALID_HANDLE_VALUE) { set_status(L"Chưa kết nối board."); return FALSE; }
  g_seq = (uint8_t)(g_seq % 255 + 1);                 /* 1..255, seq 0 dành cho báo cáo tự gửi */
  n = att_encode(buf, sizeof(buf), cmd, g_seq, payload, len);
  if (n == 0 || !WriteFile(g_port, buf, (DWORD)n, &wr, NULL) || wr != n) {
    set_status(L"Gửi lệnh thất bại, cổng COM có thể đã bị rút.");
    port_close();
    return FALSE;
  }
  g_pending_cmd = cmd;
  g_pending_seq = g_seq;
  g_pending_until = GetTickCount() + REPLY_TIMEOUT;
  return TRUE;
}

static void port_open(void)
{
  wchar_t name[16], path[24];
  DCB dcb;
  COMMTIMEOUTS to;
  int sel = (int)SendMessageW(g_com, CB_GETCURSEL, 0, 0);
  if (sel < 0) { set_status(L"Chọn cổng COM trước."); return; }
  SendMessageW(g_com, CB_GETLBTEXT, (WPARAM)sel, (LPARAM)name);
  _snwprintf(path, 23, L"\\\\.\\%ls", name);
  g_port = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
  if (g_port == INVALID_HANDLE_VALUE) { set_status(L"Không mở được %ls (đang bị chương trình khác dùng?).", name); return; }
  memset(&dcb, 0, sizeof(dcb));
  dcb.DCBlength = sizeof(dcb);
  GetCommState(g_port, &dcb);
  dcb.BaudRate = CBR_115200;
  dcb.ByteSize = 8;
  dcb.Parity = NOPARITY;
  dcb.StopBits = ONESTOPBIT;
  dcb.fBinary = TRUE;
  dcb.fOutxCtsFlow = FALSE;                            /* firmware đã tắt điều khiển luồng VCOM */
  dcb.fRtsControl = RTS_CONTROL_DISABLE;
  dcb.fDtrControl = DTR_CONTROL_ENABLE;
  dcb.fOutX = dcb.fInX = FALSE;
  SetCommState(g_port, &dcb);
  memset(&to, 0, sizeof(to));
  to.ReadIntervalTimeout = MAXDWORD;                   /* ReadFile trả về ngay, không chặn giao diện */
  to.WriteTotalTimeoutConstant = 500;
  SetCommTimeouts(g_port, &to);
  PurgeComm(g_port, PURGE_RXCLEAR | PURGE_TXCLEAR);
  att_parser_init(&g_parser);
  ui_connected(TRUE);
  set_status(L"Đã mở %ls, 115200 8N1. Đang đọc cấu hình...", name);
  send_cmd(ATT_CMD_GET_CONFIG, NULL, 0);
}

/* ---- xử lý khung nhận từ MCU ---- */
static void show_board(const att_report_t *r)
{
  char tp[16], hm[16], t[16], d[16];
  wchar_t w[48], note[300];
  fmt_temp(r, tp);
  fmt_hum(r, hm);
  rtc_text(r, t, d);
  utf8_to_w(tp, w, 48); _snwprintf(note, 299, L"%ls °C", w); SetWindowTextW(g_v_temp, note);
  utf8_to_w(hm, w, 48); _snwprintf(note, 299, L"%ls %%", w); SetWindowTextW(g_v_hum, note);
  utf8_to_w(t, w, 48); SetWindowTextW(g_v_time, w);
  utf8_to_w(d, w, 48);
  _snwprintf(note, 299, L"Ngày RTC %ls    DHT11: %ls%ls    RTC: %ls    Bộ lọc board: %ls    Khung lỗi CRC: %lu",
             w, (r->status & ATT_ST_DHT_OK) ? L"OK" : L"LỖI", (r->status & ATT_ST_STALE) ? L" (giá trị cũ)" : L"",
             (r->status & ATT_ST_RTC_OK) ? L"OK" : L"LỖI", (r->status & ATT_ST_FILTERED) ? L"đang lọc" : L"không",
             (unsigned long)g_parser.crc_errors);
  SetWindowTextW(g_v_note, note);
}

static void save_reading(const att_report_t *r)
{
  char tp[16], hm[16], t[16], d[16], ts[24], id[16], seq[16];
  const char *c[NCOL];
  time_t now = time(NULL);
  int total;
  strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", localtime(&now));
  fmt_temp(r, tp);
  fmt_hum(r, hm);
  rtc_text(r, t, d);
  db_insert(ts, r, t, d);
  if (r->status & ATT_ST_DHT_OK) { g_last_t = r->temp_x10; g_last_h = r->hum_x10; }
  sprintf(id, "%d", g_db ? (int)sqlite3_last_insert_rowid(g_db) : 0);
  sprintf(seq, "%u", r->seq);
  c[0] = id; c[1] = ts; c[2] = t; c[3] = d; c[4] = tp; c[5] = hm; c[6] = seq;
  list_insert(0, c);
  total = (int)SendMessageW(g_list, LVM_GETITEMCOUNT, 0, 0);
  if (total > LIST_MAX_ROWS) SendMessageW(g_list, LVM_DELETEITEM, (WPARAM)(total - 1), 0);
  chart_reload();
}

static void on_frame(const att_frame_t *f)
{
  int mine = g_pending_cmd && f->seq == g_pending_seq;

  switch (f->cmd) {
    case ATT_RSP_ACK:
      if (mine) { set_status(L"Board đã nhận lệnh (ACK)."); g_pending_cmd = 0; }
      break;

    case ATT_RSP_NAK: {
      static const wchar_t *why[] = { L"lỗi không rõ", L"sai độ dài", L"tham số ngoài giới hạn",
                                      L"lệnh không hỗ trợ", L"lỗi TinyRTC" };
      uint8_t e = f->len >= 2 ? f->payload[1] : 0;
      set_status(L"Board từ chối lệnh: %ls.", why[e < 5 ? e : 0]);
      g_pending_cmd = 0;
      break;
    }

    case ATT_RSP_CONFIG:
      if (f->len == ATT_CFG_PAYLOAD_LEN) {
        att_cfg_unpack(f->payload, &g_cfg);
        cfg_to_ui();
        if (mine && g_pending_cmd == ATT_CMD_SET_CONFIG) set_status(L"Đã áp dụng cấu hình, board xác nhận.");
        else set_status(L"Đã đọc cấu hình từ board.");
        g_pending_cmd = 0;
      }
      break;

    case ATT_RSP_REPORT:
      if (f->len == ATT_REPORT_PAYLOAD_LEN) {
        att_report_t r;
        char tp[16], hm[16];
        wchar_t wt[24], wh[24];
        att_report_unpack(f->payload, &r);
        show_board(&r);
        fmt_temp(&r, tp);
        fmt_hum(&r, hm);
        utf8_to_w(tp, wt, 24);
        utf8_to_w(hm, wh, 24);
        if (f->seq == 0) {                               /* báo cáo tự gửi sau mỗi lần lấy mẫu */
          if (filter_allows(&r)) {
            save_reading(&r);
            set_status(L"Mẫu mới %ls °C, %ls %%, đã lưu vào cơ sở dữ liệu.", wt, wh);
          } else {
            g_dropped++;
            set_status(L"Mẫu %ls °C, %ls %% bị bộ lọc bỏ qua, không lưu (đã bỏ %u mẫu).", wt, wh, g_dropped);
          }
        } else if (mine) {                               /* trả lời lệnh Đọc ngay */
          set_status(L"Đọc ngay: %ls °C, %ls %% (không lưu, chỉ mẫu board tự gửi mới lưu).", wt, wh);
          g_pending_cmd = 0;
        }
      }
      break;
  }
}

static void serial_poll(void)
{
  uint8_t buf[128];
  DWORD n = 0;

  if (g_port != INVALID_HANDLE_VALUE) {
    while (ReadFile(g_port, buf, sizeof(buf), &n, NULL) && n > 0) {
      for (DWORD i = 0; i < n; i++) {
        if (att_parser_feed(&g_parser, buf[i]) == ATT_PARSE_FRAME) on_frame(&g_parser.frame);
      }
    }
    if (g_pending_cmd && (LONG)(GetTickCount() - g_pending_until) > 0) {
      set_status(L"Board không trả lời. Kiểm tra cổng COM, tốc độ 115200 và firmware.");
      g_pending_cmd = 0;
    }
  }
}

/* ---- lệnh từ giao diện ---- */
static void do_set_config(void)
{
  att_cfg_t c;
  uint8_t p[ATT_CFG_PAYLOAD_LEN];
  if (!cfg_from_ui(&c)) {
    set_status(L"Giá trị không hợp lệ: chu kỳ mẫu 2–3600 s, quảng bá 100–10000 ms, chọn ít nhất một thông tin.");
    return;
  }
  att_cfg_pack(&c, p);
  if (send_cmd(ATT_CMD_SET_CONFIG, p, ATT_CFG_PAYLOAD_LEN)) set_status(L"Đang gửi cấu hình...");
}

static void do_set_time(void)
{
  SYSTEMTIME st;
  uint8_t p[ATT_TIME_PAYLOAD_LEN];
  GetLocalTime(&st);
  p[0] = (uint8_t)(st.wYear % 100); p[1] = (uint8_t)st.wMonth; p[2] = (uint8_t)st.wDay;
  p[3] = (uint8_t)st.wHour; p[4] = (uint8_t)st.wMinute; p[5] = (uint8_t)st.wSecond;
  if (send_cmd(ATT_CMD_SET_TIME, p, ATT_TIME_PAYLOAD_LEN))
    set_status(L"Đang đặt giờ TinyRTC = %02d:%02d:%02d %02d/%02d/%d ...",
               st.wHour, st.wMinute, st.wSecond, st.wDay, st.wMonth, st.wYear);
}

static LRESULT CALLBACK wnd_proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
  switch (m) {
    case WM_COMMAND:
      switch (LOWORD(w)) {
        case IDC_REFRESH: ports_refresh(); break;
        case IDC_CONNECT: if (g_port == INVALID_HANDLE_VALUE) port_open(); else { port_close(); set_status(L"Đã ngắt kết nối."); } break;
        case IDC_GET: if (send_cmd(ATT_CMD_GET_CONFIG, NULL, 0)) set_status(L"Đang đọc cấu hình..."); break;
        case IDC_SET: do_set_config(); break;
        case IDC_SETTIME: do_set_time(); break;
        case IDC_READNOW: if (send_cmd(ATT_CMD_READ_NOW, NULL, 0)) set_status(L"Đang đọc một mẫu..."); break;
        case IDC_PING: if (send_cmd(ATT_CMD_PING, NULL, 0)) set_status(L"Đang kiểm tra kết nối..."); break;
        case IDC_MODE: if (HIWORD(w) == CBN_SELCHANGE) chart_reload(); break;
        case IDC_CHART_REFRESH: chart_reload(); break;
      }
      return 0;
    case WM_TIMER:
      if (w == IDT_POLL) serial_poll();
      return 0;
    case WM_CTLCOLORSTATIC: {
      HDC dc = (HDC)w;
      SetBkMode(dc, TRANSPARENT);
      return (LRESULT)GetSysColorBrush(COLOR_BTNFACE);
    }
    case WM_DESTROY:
      KillTimer(h, IDT_POLL);
      port_close();
      if (g_db) sqlite3_close(g_db);
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProcW(h, m, w, l);
}

/* ---- dựng giao diện ---- */
static HWND mk(const wchar_t *cls, const wchar_t *text, DWORD style, int x, int y, int w, int h, int id)
{
  HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, x, y, w, h, g_wnd, (HMENU)(INT_PTR)id, g_inst, NULL);
  SendMessageW(c, WM_SETFONT, (WPARAM)g_font, TRUE);
  return c;
}

static HWND mkbig(const wchar_t *text, int x, int y, int w, int id)
{
  HWND c = mk(L"STATIC", text, 0, x, y, w, 36, id);
  SendMessageW(c, WM_SETFONT, (WPARAM)g_font_big, TRUE);
  return c;
}

static void build_ui(void)
{
  LVCOLUMNW col;
  static const wchar_t *names[NCOL] = { L"#", L"Giờ PC", L"Giờ RTC", L"Ngày RTC", L"Nhiệt độ °C", L"Độ ẩm %", L"Seq" };
  static const int widths[NCOL] = { 40, 150, 68, 92, 92, 74, 40 };

  mk(L"STATIC", L"Cổng COM:", 0, 12, 14, 84, 22, 0);
  g_com = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 100, 10, 110, 200, IDC_COM);
  mk(L"BUTTON", L"Làm mới", WS_TABSTOP, 218, 9, 74, 26, IDC_REFRESH);
  mk(L"BUTTON", L"Kết nối", WS_TABSTOP, 300, 9, 120, 26, IDC_CONNECT);
  g_link = mk(L"STATIC", L"Chưa kết nối", 0, 436, 14, 300, 22, IDC_LINK);

  mk(L"BUTTON", L"Cấu hình thiết bị (gửi xuống board qua UART)", BS_GROUPBOX, 10, 46, 600, 190, 0);
  mk(L"STATIC", L"Chu kỳ lấy mẫu, giây (2–3600):", 0, 26, 74, 262, 22, 0);
  mk(L"EDIT", L"2", WS_BORDER | ES_NUMBER | WS_TABSTOP, 290, 71, 60, 24, IDC_PERIOD);
  mk(L"STATIC", L"Lọc trên board:", 0, 362, 74, 94, 22, 0);
  g_bfilter = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 458, 71, 146, 120, IDC_BFILTER);
  SendMessageW(g_bfilter, CB_ADDSTRING, 0, (LPARAM)L"Tắt");
  SendMessageW(g_bfilter, CB_ADDSTRING, 0, (LPARAM)L"Trung bình 3 mẫu");
  SendMessageW(g_bfilter, CB_ADDSTRING, 0, (LPARAM)L"Trung bình 5 mẫu");
  SendMessageW(g_bfilter, CB_SETCURSEL, 1, 0);
  mk(L"STATIC", L"Chu kỳ quảng bá BLE, ms (100–10000):", 0, 26, 108, 262, 22, 0);
  mk(L"EDIT", L"1000", WS_BORDER | ES_NUMBER | WS_TABSTOP, 290, 105, 60, 24, IDC_ADV);
  mk(L"STATIC", L"Thông tin lấy và quảng bá:", 0, 26, 140, 220, 22, 0);
  mk(L"BUTTON", L"Nhiệt độ", WS_TABSTOP | BS_AUTOCHECKBOX, 290, 138, 84, 24, IDC_CK_TEMP);
  mk(L"BUTTON", L"Độ ẩm", WS_TABSTOP | BS_AUTOCHECKBOX, 380, 138, 70, 24, IDC_CK_HUM);
  mk(L"BUTTON", L"Giờ, ngày RTC", WS_TABSTOP | BS_AUTOCHECKBOX, 456, 138, 140, 24, IDC_CK_TIME);
  mk(L"STATIC", L"Lọc dữ liệu trước khi lưu (PC):", 0, 26, 174, 262, 22, 0);
  g_filter = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 290, 171, 230, 120, IDC_FILTER);
  SendMessageW(g_filter, CB_ADDSTRING, 0, (LPARAM)L"Lưu mọi mẫu");
  SendMessageW(g_filter, CB_ADDSTRING, 0, (LPARAM)L"Bỏ mẫu lỗi (giá trị cũ)");
  SendMessageW(g_filter, CB_ADDSTRING, 0, (LPARAM)L"Chỉ lưu khi giá trị đổi");
  SendMessageW(g_filter, CB_SETCURSEL, 0, 0);
  CheckDlgButton(g_wnd, IDC_CK_TEMP, BST_CHECKED);               /* mặc định của firmware: mask 7, tự gửi bật */
  CheckDlgButton(g_wnd, IDC_CK_HUM, BST_CHECKED);
  CheckDlgButton(g_wnd, IDC_CK_TIME, BST_CHECKED);
  mk(L"BUTTON", L"Board tự gửi báo cáo sau mỗi lần lấy mẫu", BS_AUTOCHECKBOX | WS_TABSTOP, 26, 202, 360, 24, IDC_CK_STREAM);
  CheckDlgButton(g_wnd, IDC_CK_STREAM, BST_CHECKED);

  mk(L"BUTTON", L"Lệnh", BS_GROUPBOX, 620, 46, 370, 190, 0);
  mk(L"BUTTON", L"Đọc cấu hình", WS_TABSTOP, 634, 78, 164, 34, IDC_GET);
  mk(L"BUTTON", L"Áp dụng cấu hình", WS_TABSTOP, 810, 78, 164, 34, IDC_SET);
  mk(L"BUTTON", L"Đặt giờ RTC theo PC", WS_TABSTOP, 634, 124, 164, 34, IDC_SETTIME);
  mk(L"BUTTON", L"Đọc ngay một mẫu", WS_TABSTOP, 810, 124, 164, 34, IDC_READNOW);
  mk(L"BUTTON", L"Kiểm tra kết nối", WS_TABSTOP, 634, 170, 164, 34, IDC_PING);

  mk(L"BUTTON", L"Dữ liệu mới nhất từ board", BS_GROUPBOX, 10, 244, 980, 92, 0);
  mk(L"STATIC", L"Nhiệt độ", 0, 26, 262, 120, 18, 0);
  mk(L"STATIC", L"Độ ẩm", 0, 226, 262, 120, 18, 0);
  mk(L"STATIC", L"Giờ RTC", 0, 426, 262, 120, 18, 0);
  g_v_temp = mkbig(L"--", 26, 278, 190, IDC_V_TEMP);
  g_v_hum = mkbig(L"--", 226, 278, 190, IDC_V_HUM);
  g_v_time = mkbig(L"--", 426, 278, 220, IDC_V_TIME);
  g_v_note = mk(L"STATIC", L"Chưa có dữ liệu từ board.", 0, 26, 314, 950, 18, IDC_V_NOTE);

  mk(L"STATIC", L"Lịch sử đo (đọc từ cơ sở dữ liệu sensor.db)", 0, 12, 346, 560, 20, 0);
  g_list = CreateWindowExW(WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
                           10, 368, 600, 252, g_wnd, (HMENU)(INT_PTR)IDC_LIST, g_inst, NULL);
  SendMessageW(g_list, WM_SETFONT, (WPARAM)g_font, TRUE);
  SendMessageW(g_list, LVM_SETEXTENDEDLISTVIEWSTYLE, 0, LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES);
  for (int i = 0; i < NCOL; i++) {
    memset(&col, 0, sizeof(col));
    col.mask = LVCF_TEXT | LVCF_WIDTH;
    col.pszText = (LPWSTR)names[i];
    col.cx = widths[i];
    SendMessageW(g_list, LVM_INSERTCOLUMNW, (WPARAM)i, (LPARAM)&col);
  }

  mk(L"STATIC", L"Thống kê:", 0, 620, 346, 66, 20, 0);
  g_mode = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 690, 342, 200, 120, IDC_MODE);
  SendMessageW(g_mode, CB_ADDSTRING, 0, (LPARAM)L"Nhiệt độ theo thời gian");
  SendMessageW(g_mode, CB_ADDSTRING, 0, (LPARAM)L"Độ ẩm theo thời gian");
  SendMessageW(g_mode, CB_ADDSTRING, 0, (LPARAM)L"Nhiệt độ TB theo giờ");
  SendMessageW(g_mode, CB_ADDSTRING, 0, (LPARAM)L"Độ ẩm TB theo giờ");
  SendMessageW(g_mode, CB_SETCURSEL, 0, 0);
  mk(L"BUTTON", L"Cập nhật", WS_TABSTOP, 900, 341, 90, 26, IDC_CHART_REFRESH);
  g_chart = CreateWindowExW(WS_EX_CLIENTEDGE, L"AttChart", L"", WS_CHILD | WS_VISIBLE, 620, 370, 370, 184, g_wnd, (HMENU)(INT_PTR)IDC_CHART, g_inst, NULL);
  g_summary = mk(L"STATIC", L"", 0, 620, 560, 370, 60, IDC_SUMMARY);

  g_status = mk(L"STATIC", L"Chọn cổng COM của board rồi bấm Kết nối.", SS_SUNKEN, 10, 628, 980, 24, IDC_STATUS);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show)
{
  WNDCLASSW wc;
  INITCOMMONCONTROLSEX icc;
  RECT rc = { 0, 0, 1000, 662 };
  MSG msg;
  (void)prev; (void)cmd;
  g_inst = inst;

  icc.dwSize = sizeof(icc);
  icc.dwICC = ICC_LISTVIEW_CLASSES;
  InitCommonControlsEx(&icc);

  memset(&wc, 0, sizeof(wc));
  wc.lpfnWndProc = wnd_proc;
  wc.hInstance = inst;
  wc.hCursor = LoadCursor(NULL, IDC_ARROW);
  wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
  wc.lpszClassName = L"AttCardMain";
  RegisterClassW(&wc);
  memset(&wc, 0, sizeof(wc));
  wc.lpfnWndProc = chart_proc;
  wc.hInstance = inst;
  wc.hCursor = LoadCursor(NULL, IDC_ARROW);
  wc.lpszClassName = L"AttChart";
  RegisterClassW(&wc);

  g_font = CreateFontW(-14, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
  g_font_big = CreateFontW(-26, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
  g_font_small = CreateFontW(-12, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");

  AdjustWindowRect(&rc, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE);
  g_wnd = CreateWindowExW(0, L"AttCardMain", L"Nhiệt độ, độ ẩm, giờ RTC: cấu hình và thu thập dữ liệu",
                          WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                          CW_USEDEFAULT, CW_USEDEFAULT, rc.right - rc.left, rc.bottom - rc.top,
                          NULL, NULL, inst, NULL);
  build_ui();
  ui_connected(FALSE);
  db_open();
  list_load_recent();
  chart_reload();
  ports_refresh();
  if (!g_db) set_status(L"Không mở được cơ sở dữ liệu sensor.db, dữ liệu sẽ không được lưu.");
  SetTimer(g_wnd, IDT_POLL, 20, NULL);
  ShowWindow(g_wnd, show);
  UpdateWindow(g_wnd);

  while (GetMessageW(&msg, NULL, 0, 0) > 0) {
    if (!IsDialogMessageW(g_wnd, &msg)) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
  }
  return (int)msg.wParam;
}
