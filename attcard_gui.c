/*
 * attcard_gui.c - Giao diện PC (Win32, thuần C) cho đồ án câu 1: hệ thống điểm danh RFID + TinyRTC.
 *
 * - Nói chuyện với firmware qua UART bằng giao thức khung att_proto (dùng chung file att_proto.c/.h với MCU).
 * - Cấu hình: chống đọc lặp (bộ lọc), thông tin gửi đi, chu kỳ quảng bá BLE, chế độ tự gửi báo cáo.
 * - Bộ lọc dữ liệu phía PC trước khi lưu: lưu mọi lượt quẹt, bỏ lượt lặp cùng thẻ trong N giây, hoặc chỉ lượt đầu mỗi ngày.
 * - Đặt giờ TinyRTC theo giờ PC, đọc thẻ ngay, kiểm tra kết nối.
 * - Mỗi lần quẹt thẻ được lưu vào SQLite (attendance.db) và hiện trong danh sách.
 * - Thống kê từ cơ sở dữ liệu: biểu đồ cột số lượt quẹt theo thẻ hoặc theo giờ trong ngày.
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

#define DB_FILE        "attendance.db"
#define LIST_MAX_ROWS  500
#define REPLY_TIMEOUT  1500      /* ms chờ phản hồi một lệnh */

/* ---- ID điều khiển ---- */
enum {
  IDC_COM = 100, IDC_REFRESH, IDC_CONNECT, IDC_LINK,
  IDC_PERIOD, IDC_ADV, IDC_FILTER, IDC_FWIN, IDC_CK_UID, IDC_CK_TIME, IDC_CK_STREAM,
  IDC_GET, IDC_SET, IDC_SETTIME, IDC_READNOW, IDC_PING,
  IDC_BOARD, IDC_LIST, IDC_MODE, IDC_CHART_REFRESH, IDC_CHART, IDC_SUMMARY, IDC_STATUS,
  IDT_POLL = 1
};

/* ---- trạng thái ---- */
static HINSTANCE g_inst;
static HWND g_wnd, g_com, g_link, g_list, g_mode, g_chart, g_summary, g_status, g_board, g_filter;
static HFONT g_font, g_font_small;
static HANDLE g_port = INVALID_HANDLE_VALUE;
static att_parser_t g_parser;
static att_cfg_t g_cfg;
static uint8_t g_seq;
static uint8_t g_pending_cmd;
static uint8_t g_pending_seq;
static DWORD g_pending_until;
static sqlite3 *g_db;

typedef struct { char uid[16]; time_t t; } seen_t;       /* lần lưu gần nhất của mỗi thẻ, cho bộ lọc kiểu 1 */
static seen_t g_seen[64];
static int g_nseen;
static unsigned g_dropped;                                 /* số lượt quẹt bị bộ lọc bỏ qua */

typedef struct { wchar_t label[20]; int count; } bar_t;
static bar_t g_bars[24];
static int g_nbars;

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

static void uid_hex(const att_report_t *r, char *out)      /* out >= 15 byte */
{
  out[0] = 0;
  for (int i = 0; i < r->uid_len && i < 7; i++) sprintf(out + i * 2, "%02X", r->uid[i]);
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
    "CREATE TABLE IF NOT EXISTS scans("
    " id INTEGER PRIMARY KEY AUTOINCREMENT, pc_ts TEXT NOT NULL, uid TEXT NOT NULL,"
    " rtc_time TEXT, rtc_date TEXT, seq INTEGER, status INTEGER);"
    "CREATE INDEX IF NOT EXISTS idx_scans_uid ON scans(uid);", NULL, NULL, NULL);
}

static void db_insert(const char *ts, const char *uid, const char *rt, const char *rd, int seq, int status)
{
  sqlite3_stmt *st;
  if (!g_db) return;
  if (sqlite3_prepare_v2(g_db,
        "INSERT INTO scans(pc_ts,uid,rtc_time,rtc_date,seq,status) VALUES(?,?,?,?,?,?)", -1, &st, NULL) != SQLITE_OK)
    return;
  sqlite3_bind_text(st, 1, ts, -1, SQLITE_STATIC);
  sqlite3_bind_text(st, 2, uid, -1, SQLITE_STATIC);
  sqlite3_bind_text(st, 3, rt, -1, SQLITE_STATIC);
  sqlite3_bind_text(st, 4, rd, -1, SQLITE_STATIC);
  sqlite3_bind_int(st, 5, seq);
  sqlite3_bind_int(st, 6, status);
  sqlite3_step(st);
  sqlite3_finalize(st);
}

/* ---- bộ lọc dữ liệu phía PC ---- */
static BOOL filter_allows(const char *uid, time_t now)
{
  int mode = (int)SendMessageW(g_filter, CB_GETCURSEL, 0, 0);
  if (mode == 1) {
    UINT win = GetDlgItemInt(g_wnd, IDC_FWIN, NULL, FALSE);
    int i;
    for (i = 0; i < g_nseen; i++) if (!strcmp(g_seen[i].uid, uid)) break;
    if (i < g_nseen && difftime(now, g_seen[i].t) < (double)win) return FALSE;
    if (i == g_nseen) {
      if (g_nseen == 64) i = 0; else i = g_nseen++;       /* đầy thì ghi đè mục đầu */
      strncpy(g_seen[i].uid, uid, 15);
      g_seen[i].uid[15] = 0;
    }
    g_seen[i].t = now;
  } else if (mode == 2 && g_db) {
    sqlite3_stmt *st;
    BOOL seen = FALSE;
    if (sqlite3_prepare_v2(g_db,
          "SELECT 1 FROM scans WHERE uid=? AND date(pc_ts)=date('now','localtime') LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
      sqlite3_bind_text(st, 1, uid, -1, SQLITE_STATIC);
      seen = sqlite3_step(st) == SQLITE_ROW;
      sqlite3_finalize(st);
    }
    return !seen;
  }
  return TRUE;
}

/* ---- danh sách lịch sử ---- */
static void list_insert(int idx, const char *c[6])
{
  wchar_t w[6][40];
  LVITEMW it;
  int row;
  for (int k = 0; k < 6; k++) utf8_to_w(c[k], w[k], 40);
  memset(&it, 0, sizeof(it));
  it.mask = LVIF_TEXT;
  it.iItem = idx;
  it.pszText = w[0];
  row = (int)SendMessageW(g_list, LVM_INSERTITEMW, 0, (LPARAM)&it);
  for (int k = 1; k < 6; k++) {
    LVITEMW s;
    memset(&s, 0, sizeof(s));
    s.iSubItem = k;
    s.pszText = w[k];
    SendMessageW(g_list, LVM_SETITEMTEXTW, (WPARAM)row, (LPARAM)&s);
  }
}

static void list_load_recent(void)
{
  sqlite3_stmt *st;
  if (!g_db) return;
  if (sqlite3_prepare_v2(g_db,
        "SELECT id,pc_ts,uid,rtc_time,rtc_date,seq FROM scans ORDER BY id DESC LIMIT 200", -1, &st, NULL) != SQLITE_OK)
    return;
  while (sqlite3_step(st) == SQLITE_ROW) {
    char id[16], seq[16];
    const char *c[6];
    sprintf(id, "%d", sqlite3_column_int(st, 0));
    sprintf(seq, "%d", sqlite3_column_int(st, 5));
    c[0] = id;
    c[1] = (const char *)sqlite3_column_text(st, 1);
    c[2] = (const char *)sqlite3_column_text(st, 2);
    c[3] = (const char *)sqlite3_column_text(st, 3);
    c[4] = (const char *)sqlite3_column_text(st, 4);
    c[5] = seq;
    for (int k = 1; k < 5; k++) if (!c[k]) c[k] = "";
    list_insert((int)SendMessageW(g_list, LVM_GETITEMCOUNT, 0, 0), c);
  }
  sqlite3_finalize(st);
}

/* ---- thống kê và biểu đồ ---- */
static void chart_reload(void)
{
  sqlite3_stmt *st;
  int mode = (int)SendMessageW(g_mode, CB_GETCURSEL, 0, 0);
  wchar_t sum[160];

  g_nbars = 0;
  memset(g_bars, 0, sizeof(g_bars));
  if (g_db) {
    if (mode == 0) {
      if (sqlite3_prepare_v2(g_db,
            "SELECT uid, COUNT(*) FROM scans GROUP BY uid ORDER BY COUNT(*) DESC, uid LIMIT 8", -1, &st, NULL) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW && g_nbars < 8) {
          utf8_to_w((const char *)sqlite3_column_text(st, 0), g_bars[g_nbars].label, 20);
          g_bars[g_nbars].count = sqlite3_column_int(st, 1);
          g_nbars++;
        }
        sqlite3_finalize(st);
      }
    } else {
      for (int h = 0; h < 24; h++) { _snwprintf(g_bars[h].label, 19, L"%d", h); g_bars[h].count = 0; }
      g_nbars = 24;
      if (sqlite3_prepare_v2(g_db,
            "SELECT CAST(strftime('%H', pc_ts) AS INTEGER), COUNT(*) FROM scans GROUP BY 1", -1, &st, NULL) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW) {
          int h = sqlite3_column_int(st, 0);
          if (h >= 0 && h < 24) g_bars[h].count = sqlite3_column_int(st, 1);
        }
        sqlite3_finalize(st);
      }
    }
    if (sqlite3_prepare_v2(g_db, "SELECT COUNT(*), COUNT(DISTINCT uid), IFNULL(MAX(pc_ts),'') FROM scans", -1, &st, NULL) == SQLITE_OK) {
      if (sqlite3_step(st) == SQLITE_ROW) {
        wchar_t last[32];
        utf8_to_w((const char *)sqlite3_column_text(st, 2), last, 32);
        _snwprintf(sum, 159, L"Tổng %d lượt quẹt, %d thẻ khác nhau. Lượt gần nhất: %ls",
                   sqlite3_column_int(st, 0), sqlite3_column_int(st, 1), last[0] ? last : L"chưa có");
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
    int L = 34, T = 14, B = 34, R = 10, W, H, maxv = 0, step, top, i;
    HBRUSH bar = CreateSolidBrush(RGB(32, 36, 44));
    HPEN grid = CreatePen(PS_SOLID, 1, RGB(214, 218, 224));
    HPEN axis = CreatePen(PS_SOLID, 1, RGB(120, 126, 136));
    int mode = (int)SendMessageW(g_mode, CB_GETCURSEL, 0, 0);

    GetClientRect(h, &rc);
    FillRect(dc, &rc, (HBRUSH)GetStockObject(WHITE_BRUSH));
    W = rc.right - L - R;
    H = rc.bottom - T - B;
    SetBkMode(dc, TRANSPARENT);
    SelectObject(dc, g_font_small);

    for (i = 0; i < g_nbars; i++) if (g_bars[i].count > maxv) maxv = g_bars[i].count;
    if (maxv == 0) {
      RECT r2 = rc;
      DrawTextW(dc, L"Chưa có dữ liệu. Quẹt thẻ để thấy biểu đồ.", -1, &r2, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    } else {
      step = (maxv + 3) / 4;
      if (step < 1) step = 1;
      top = ((maxv + step - 1) / step) * step;
      SetTextColor(dc, RGB(79, 87, 102));
      for (i = 0; i <= top; i += step) {
        int y = T + H - (int)((long)H * i / top);
        wchar_t t[16];
        RECT tr;
        SelectObject(dc, grid);
        MoveToEx(dc, L, y, NULL);
        LineTo(dc, L + W, y);
        _snwprintf(t, 15, L"%d", i);
        tr.left = 0; tr.right = L - 5; tr.top = y - 8; tr.bottom = y + 8;
        DrawTextW(dc, t, -1, &tr, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
      }
      SelectObject(dc, axis);
      MoveToEx(dc, L, T, NULL);
      LineTo(dc, L, T + H);
      LineTo(dc, L + W, T + H);

      for (i = 0; i < g_nbars; i++) {
        int slot = W / g_nbars;
        int x0 = L + i * slot + slot / 5;
        int x1 = L + (i + 1) * slot - slot / 5;
        int y0 = T + H - (int)((long)H * g_bars[i].count / top);
        RECT br, tr;
        if (g_bars[i].count > 0) {
          wchar_t t[16];
          br.left = x0; br.right = x1; br.top = y0; br.bottom = T + H;
          FillRect(dc, &br, bar);
          _snwprintf(t, 15, L"%d", g_bars[i].count);
          SetTextColor(dc, RGB(22, 25, 31));
          tr.left = L + i * slot - 4; tr.right = L + (i + 1) * slot + 4; tr.top = y0 - 15; tr.bottom = y0;
          if (g_nbars <= 8) DrawTextW(dc, t, -1, &tr, DT_CENTER | DT_BOTTOM | DT_SINGLELINE);
        }
        if (mode == 0 || i % 3 == 0) {
          SetTextColor(dc, RGB(79, 87, 102));
          tr.left = L + i * slot - 6; tr.right = L + (i + 1) * slot + 6; tr.top = T + H + 3; tr.bottom = rc.bottom;
          DrawTextW(dc, g_bars[i].label, -1, &tr, DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);
        }
      }
    }
    DeleteObject(bar);
    DeleteObject(grid);
    DeleteObject(axis);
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
  CheckDlgButton(g_wnd, IDC_CK_UID, (g_cfg.info_mask & ATT_INFO_UID) ? BST_CHECKED : BST_UNCHECKED);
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
  c->info_mask = 0;
  if (IsDlgButtonChecked(g_wnd, IDC_CK_UID)) c->info_mask |= ATT_INFO_UID;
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
  char uid[16], t[16], d[16];
  wchar_t wu[20], wt[20], wd[20], buf[256];
  uid_hex(r, uid);
  rtc_text(r, t, d);
  utf8_to_w(uid[0] ? uid : "--", wu, 20);
  utf8_to_w(t, wt, 20);
  utf8_to_w(d, wd, 20);
  _snwprintf(buf, 255, L"RFID: %ls    RTC: %ls    Giờ board: %ls %ls    UID cuối: %ls    Khung lỗi CRC: %lu",
             (r->status & ATT_ST_RFID_OK) ? L"OK" : L"LỖI", (r->status & ATT_ST_RTC_OK) ? L"OK" : L"LỖI",
             wt, wd, wu, (unsigned long)g_parser.crc_errors);
  SetWindowTextW(g_board, buf);
}

static void save_scan(const att_report_t *r)
{
  char uid[16], t[16], d[16], ts[24], id[16], seq[16];
  const char *c[6];
  time_t now = time(NULL);
  int total;
  strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", localtime(&now));
  uid_hex(r, uid);
  rtc_text(r, t, d);
  db_insert(ts, uid, t, d, r->seq, r->status);
  sprintf(id, "%d", g_db ? (int)sqlite3_last_insert_rowid(g_db) : 0);
  sprintf(seq, "%u", r->seq);
  c[0] = id; c[1] = ts; c[2] = uid; c[3] = t; c[4] = d; c[5] = seq;
  list_insert(0, c);
  total = (int)SendMessageW(g_list, LVM_GETITEMCOUNT, 0, 0);
  if (total > LIST_MAX_ROWS) SendMessageW(g_list, LVM_DELETEITEM, (WPARAM)(total - 1), 0);
  chart_reload();
}

static void on_frame(const att_frame_t *f)
{
  int mine = g_pending_cmd && f->seq == g_pending_seq;
  wchar_t wu[20];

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
        att_report_unpack(f->payload, &r);
        show_board(&r);
        if (f->seq == 0) {                               /* báo cáo tự gửi khi quẹt thẻ */
          if (r.status & ATT_ST_CARD) {
            char u[16];
            uid_hex(&r, u);
            utf8_to_w(u, wu, 20);
            if (filter_allows(u, time(NULL))) {
              save_scan(&r);
              set_status(L"Quẹt thẻ %ls, đã lưu vào cơ sở dữ liệu.", wu);
            } else {
              g_dropped++;
              set_status(L"Quẹt thẻ %ls, bộ lọc bỏ qua, không lưu (đã bỏ %u lượt).", wu, g_dropped);
            }
          }
        } else if (mine) {                               /* trả lời lệnh Đọc thẻ ngay */
          if (r.status & ATT_ST_CARD) {
            char u[16];
            uid_hex(&r, u);
            utf8_to_w(u, wu, 20);
            set_status(L"Đọc ngay: thẻ %ls (không lưu, chỉ lần quẹt mới lưu).", wu);
          } else {
            set_status(L"Đọc ngay: không có thẻ trên đầu đọc.");
          }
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
    set_status(L"Giá trị không hợp lệ: chống lặp 2–3600 s, quảng bá 100–10000 ms, chọn ít nhất một thông tin.");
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
        case IDC_READNOW: if (send_cmd(ATT_CMD_READ_NOW, NULL, 0)) set_status(L"Đang đọc thẻ..."); break;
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

static void build_ui(void)
{
  LVCOLUMNW col;
  static const wchar_t *names[6] = { L"#", L"Giờ PC", L"UID thẻ", L"Giờ RTC", L"Ngày RTC", L"Seq" };
  static const int widths[6] = { 44, 150, 112, 84, 100, 50 };
  HWND b;

  mk(L"STATIC", L"Cổng COM:", 0, 12, 14, 84, 22, 0);
  g_com = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 100, 10, 110, 200, IDC_COM);
  mk(L"BUTTON", L"Làm mới", WS_TABSTOP, 218, 9, 74, 26, IDC_REFRESH);
  mk(L"BUTTON", L"Kết nối", WS_TABSTOP, 300, 9, 120, 26, IDC_CONNECT);
  g_link = mk(L"STATIC", L"Chưa kết nối", 0, 436, 14, 300, 22, IDC_LINK);

  mk(L"BUTTON", L"Cấu hình thiết bị (gửi xuống board qua UART)", BS_GROUPBOX, 10, 46, 600, 190, 0);
  mk(L"STATIC", L"Chống đọc lặp, giây (2–3600):", 0, 26, 74, 262, 22, 0);
  mk(L"EDIT", L"2", WS_BORDER | ES_NUMBER | WS_TABSTOP, 290, 71, 70, 24, IDC_PERIOD);
  mk(L"STATIC", L"Bộ lọc trên board: thẻ chạm lại trong khoảng này thì bỏ qua.", 0, 372, 74, 230, 40, 0);
  mk(L"STATIC", L"Chu kỳ quảng bá BLE, ms (100–10000):", 0, 26, 108, 262, 22, 0);
  mk(L"EDIT", L"1000", WS_BORDER | ES_NUMBER | WS_TABSTOP, 290, 105, 70, 24, IDC_ADV);
  mk(L"STATIC", L"Thông tin lấy và quảng bá:", 0, 26, 140, 220, 22, 0);
  mk(L"BUTTON", L"UID thẻ", BS_AUTOCHECKBOX | WS_TABSTOP, 290, 138, 80, 24, IDC_CK_UID);
  mk(L"BUTTON", L"Giờ, ngày RTC", BS_AUTOCHECKBOX | WS_TABSTOP, 390, 138, 130, 24, IDC_CK_TIME);
  mk(L"STATIC", L"Lọc dữ liệu trước khi lưu (PC):", 0, 26, 174, 262, 22, 0);
  g_filter = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 290, 171, 200, 120, IDC_FILTER);
  SendMessageW(g_filter, CB_ADDSTRING, 0, (LPARAM)L"Lưu mọi lượt quẹt");
  SendMessageW(g_filter, CB_ADDSTRING, 0, (LPARAM)L"Bỏ lượt lặp cùng thẻ");
  SendMessageW(g_filter, CB_ADDSTRING, 0, (LPARAM)L"Chỉ lượt đầu mỗi ngày");
  SendMessageW(g_filter, CB_SETCURSEL, 0, 0);
  mk(L"STATIC", L"trong (s):", 0, 500, 174, 58, 22, 0);
  mk(L"EDIT", L"30", WS_BORDER | ES_NUMBER | WS_TABSTOP, 560, 171, 44, 24, IDC_FWIN);
  mk(L"BUTTON", L"Board tự gửi báo cáo mỗi lần quẹt thẻ", BS_AUTOCHECKBOX | WS_TABSTOP, 26, 202, 330, 24, IDC_CK_STREAM);

  mk(L"BUTTON", L"Lệnh", BS_GROUPBOX, 620, 46, 370, 190, 0);
  mk(L"BUTTON", L"Đọc cấu hình", WS_TABSTOP, 634, 78, 164, 34, IDC_GET);
  mk(L"BUTTON", L"Áp dụng cấu hình", WS_TABSTOP, 810, 78, 164, 34, IDC_SET);
  mk(L"BUTTON", L"Đặt giờ RTC theo PC", WS_TABSTOP, 634, 124, 164, 34, IDC_SETTIME);
  mk(L"BUTTON", L"Đọc thẻ ngay", WS_TABSTOP, 810, 124, 164, 34, IDC_READNOW);
  mk(L"BUTTON", L"Kiểm tra kết nối", WS_TABSTOP, 634, 170, 164, 34, IDC_PING);

  mk(L"BUTTON", L"Trạng thái board", BS_GROUPBOX, 10, 244, 980, 52, 0);
  g_board = mk(L"STATIC", L"Chưa có dữ liệu từ board.", 0, 26, 267, 950, 22, IDC_BOARD);

  mk(L"STATIC", L"Lịch sử quẹt thẻ (đọc từ cơ sở dữ liệu attendance.db)", 0, 12, 304, 560, 20, 0);
  g_list = CreateWindowExW(WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
                           10, 326, 600, 292, g_wnd, (HMENU)(INT_PTR)IDC_LIST, g_inst, NULL);
  SendMessageW(g_list, WM_SETFONT, (WPARAM)g_font, TRUE);
  SendMessageW(g_list, LVM_SETEXTENDEDLISTVIEWSTYLE, 0, LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES);
  for (int i = 0; i < 6; i++) {
    memset(&col, 0, sizeof(col));
    col.mask = LVCF_TEXT | LVCF_WIDTH;
    col.pszText = (LPWSTR)names[i];
    col.cx = widths[i];
    SendMessageW(g_list, LVM_INSERTCOLUMNW, (WPARAM)i, (LPARAM)&col);
  }

  mk(L"STATIC", L"Thống kê:", 0, 620, 304, 66, 20, 0);
  g_mode = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 690, 300, 200, 120, IDC_MODE);
  SendMessageW(g_mode, CB_ADDSTRING, 0, (LPARAM)L"Số lượt quẹt theo thẻ");
  SendMessageW(g_mode, CB_ADDSTRING, 0, (LPARAM)L"Số lượt quẹt theo giờ");
  SendMessageW(g_mode, CB_SETCURSEL, 0, 0);
  b = mk(L"BUTTON", L"Cập nhật", WS_TABSTOP, 900, 299, 90, 26, IDC_CHART_REFRESH);
  (void)b;
  g_chart = CreateWindowExW(WS_EX_CLIENTEDGE, L"AttChart", L"", WS_CHILD | WS_VISIBLE, 620, 328, 370, 240, g_wnd, (HMENU)(INT_PTR)IDC_CHART, g_inst, NULL);
  g_summary = mk(L"STATIC", L"", 0, 620, 574, 370, 44, IDC_SUMMARY);

  g_status = mk(L"STATIC", L"Chọn cổng COM của board rồi bấm Kết nối.", SS_SUNKEN, 10, 626, 980, 24, IDC_STATUS);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show)
{
  WNDCLASSW wc;
  INITCOMMONCONTROLSEX icc;
  RECT rc = { 0, 0, 1000, 660 };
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
  g_font_small = CreateFontW(-12, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");

  AdjustWindowRect(&rc, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE);
  g_wnd = CreateWindowExW(0, L"AttCardMain", L"Điểm danh RFID, TinyRTC: cấu hình và thu thập dữ liệu",
                          WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                          CW_USEDEFAULT, CW_USEDEFAULT, rc.right - rc.left, rc.bottom - rc.top,
                          NULL, NULL, inst, NULL);
  build_ui();
  ui_connected(FALSE);
  db_open();
  list_load_recent();
  chart_reload();
  ports_refresh();
  if (!g_db) set_status(L"Không mở được cơ sở dữ liệu attendance.db, dữ liệu sẽ không được lưu.");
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
