/*
 * attcard_ble.c - App PC (Win32, thuần C) bắt gói quảng bá BLE của board và hiển thị dữ liệu (ý cộng 2 của câu 1).
 *
 * - Quét BLE bằng WinRT BluetoothLEAdvertisementWatcher (gọi qua COM vtable, không cần header WinRT).
 * - Chọn thiết bị theo tiền tố tên (mặc định "ATT"), mỗi thiết bị một dòng: RSSI, nhiệt độ, độ ẩm, giờ ngày RTC, seq.
 * - Giải mã gói: company ID 0x02FF + 12 byte, tất cả dạng BCD
 *     nhiệt độ x10 (2 byte), độ ẩm x10 (2 byte), giờ, phút, giây, ngày, tháng, năm, status, seq.   0xFF = trường không hợp lệ.
 * - Đồ thị RSSI 60 giây của thiết bị đang chọn.
 * - Mỗi gói có nội dung mới được lưu vào bảng adv của sensor.db (cùng file với attcard_gui và ble_scan.py).
 *
 * Chạy với tham số --selftest <giây> để quét không giao diện, ghi kết quả ra selftest.txt rồi thoát.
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
#include <stdlib.h>
#include <time.h>
#include "sqlite/sqlite3.h"

#define DB_FILE        "sensor.db"
#define MAX_DEV        64
#define HIST_N         240
#define HIST_SECONDS   60
#define COMPANY_ATT    0x02FF
#define ATT_DATA_LEN   12
#define WM_ADV         (WM_APP + 1)

enum {
  IDC_PREFIX = 100, IDC_START, IDC_SAVE, IDC_INFO, IDC_LIST, IDC_DECODE, IDC_RSSI, IDC_SUMMARY, IDC_STATUS,
  IDT_UI = 1, IDT_DEMO
};

/* ---- WinRT khai báo tay ---- */
typedef HRESULT (WINAPI *PFN_RoInitialize)(int);
typedef HRESULT (WINAPI *PFN_RoActivateInstance)(void *, void **);
typedef HRESULT (WINAPI *PFN_WindowsCreateString)(const wchar_t *, UINT32, void **);
typedef HRESULT (WINAPI *PFN_WindowsDeleteString)(void *);
typedef const wchar_t *(WINAPI *PFN_WindowsGetStringRawBuffer)(void *, UINT32 *);

static PFN_RoInitialize p_RoInitialize;
static PFN_RoActivateInstance p_RoActivateInstance;
static PFN_WindowsCreateString p_WindowsCreateString;
static PFN_WindowsDeleteString p_WindowsDeleteString;
static PFN_WindowsGetStringRawBuffer p_WindowsGetStringRawBuffer;

static const GUID IID_IWatcher  = { 0xA6AC336F, 0xF3D3, 0x4297, { 0x8D, 0x6C, 0xC8, 0x1E, 0xA6, 0x62, 0x3F, 0x40 } };
static const GUID IID_IBufAcc   = { 0x905A0FEF, 0xBC53, 0x11DF, { 0x8C, 0x49, 0x00, 0x1E, 0x4F, 0xC6, 0x86, 0xDA } };
/* ITypedEventHandler<BluetoothLEAdvertisementWatcher, BluetoothLEAdvertisementReceivedEventArgs> */
static const GUID IID_RecvHandler = { 0x90EB4ECA, 0xD465, 0x5EA0, { 0xA6, 0x1C, 0x03, 0x3C, 0x8C, 0x5E, 0xCE, 0xF2 } };
static const GUID IID_IUnknown_ = { 0x00000000, 0x0000, 0x0000, { 0xC0, 0, 0, 0, 0, 0, 0, 0x46 } };
static const GUID IID_IAgile    = { 0x94EA2B94, 0xE9CC, 0x49E0, { 0xC0, 0xFF, 0xEE, 0x64, 0xCA, 0x8F, 0x5B, 0x90 } };

typedef HRESULT (__stdcall *fn_p)(void *, void *);          /* (this, a) */
typedef HRESULT (__stdcall *fn_pp)(void *, void *, void *);
typedef ULONG   (__stdcall *fn_rel)(void *);
#define VTBL(p)  (*(void ***)(p))
#define CALL0(p, i)            ((fn_rel)VTBL(p)[i])(p)
#define CALL1(p, i, a)         ((fn_p)VTBL(p)[i])(p, (void *)(a))
#define CALL2(p, i, a, b)      ((fn_pp)VTBL(p)[i])(p, (void *)(a), (void *)(b))
static void rel(void *p) { if (p) CALL0(p, 2); }

/* ---- dữ liệu thiết bị ---- */
typedef struct {
  ULONGLONG addr;
  wchar_t name[32];
  int rssi;
  unsigned packets;
  DWORD last_tick;
  int has_mfr;
  unsigned short company;
  int mfr_len;
  unsigned char mfr[32];
  int last_saved_seq;                       /* -1 = chưa lưu gói nào */
  unsigned char last_saved_data[ATT_DATA_LEN];
  int hist_n, hist_head;
  int hist_rssi[HIST_N];
  DWORD hist_t[HIST_N];
} bdev_t;

typedef struct {
  ULONGLONG addr;
  int rssi;
  wchar_t name[32];
  int has_mfr;
  unsigned short company;
  int len;
  unsigned char data[32];
} adv_msg_t;

static HINSTANCE g_inst;
static HWND g_wnd, g_prefix, g_start, g_list, g_decode, g_rssi, g_summary, g_status, g_info;
static HFONT g_font, g_font_small, g_font_mono;
static bdev_t g_dev[MAX_DEV];
static int g_ndev;
static ULONGLONG g_sel_addr;
static int g_dirty;
static int g_scanning;
static void *g_watcher;
static LONG64 g_token;
static sqlite3 *g_db;
static int g_demo;
static const char *g_dbfile = DB_FILE;
static wchar_t g_last_status[256];
static volatile LONG g_events;            /* số gói nhận, đếm từ luồng WinRT */

/* ---- tiện ích ---- */
static void set_status(const wchar_t *fmt, ...)
{
  wchar_t buf[256];
  va_list ap;
  va_start(ap, fmt);
  _vsnwprintf(buf, 255, fmt, ap);
  va_end(ap);
  buf[255] = 0;
  wcscpy(g_last_status, buf);
  if (g_status) SetWindowTextW(g_status, buf);
}

static void utf8_to_w(const char *s, wchar_t *out, int cap)
{
  if (!s) s = "";
  if (MultiByteToWideChar(CP_UTF8, 0, s, -1, out, cap) == 0) out[0] = 0;
}

static void addr_text(ULONGLONG a, wchar_t *out)           /* out >= 18 */
{
  _snwprintf(out, 18, L"%02X:%02X:%02X:%02X:%02X:%02X", (unsigned)(a >> 40) & 255, (unsigned)(a >> 32) & 255,
             (unsigned)(a >> 24) & 255, (unsigned)(a >> 16) & 255, (unsigned)(a >> 8) & 255, (unsigned)a & 255);
}

static int bcd(unsigned char b)                            /* -1 nếu 0xFF hoặc sai chữ số */
{
  if (b == 0xFF || (b >> 4) > 9 || (b & 15) > 9) return -1;
  return (b >> 4) * 10 + (b & 15);
}

/* ---- giải mã gói ATT ---- */
typedef struct {
  int ok;
  int temp, hum;                                           /* x10, -1 nếu không hợp lệ */
  int h, mi, s, d, mo, y;                                  /* -1 nếu không hợp lệ */
  int status, seq;
} att_t;

static int bcd4(unsigned char hi, unsigned char lo)
{
  int a = bcd(hi), b = bcd(lo);
  return (a < 0 || b < 0) ? -1 : a * 100 + b;
}

static att_t att_decode(const unsigned char *p, int len)
{
  att_t a;
  memset(&a, 0, sizeof(a));
  if (len < ATT_DATA_LEN) return a;
  a.ok = 1;
  a.temp = bcd4(p[0], p[1]);
  a.hum = bcd4(p[2], p[3]);
  a.h = bcd(p[4]); a.mi = bcd(p[5]); a.s = bcd(p[6]);
  a.d = bcd(p[7]); a.mo = bcd(p[8]); a.y = bcd(p[9]);
  a.status = p[10];
  a.seq = p[11];
  return a;
}

static int x10_str(int v, char *out)                       /* v = -1: không hợp lệ */
{
  if (v < 0) { strcpy(out, "--"); return 0; }
  sprintf(out, "%d.%d", v / 10, v % 10);
  return 1;
}

static int att_time(const att_t *a, char *t)
{
  if (a->h < 0 || a->mi < 0 || a->s < 0) { strcpy(t, "--"); return 0; }
  sprintf(t, "%02d:%02d:%02d", a->h, a->mi, a->s);
  return 1;
}

static int att_date(const att_t *a, char *d)
{
  if (a->d < 0 || a->mo < 0 || a->y < 0) { strcpy(d, "--"); return 0; }
  sprintf(d, "%02d/%02d/20%02d", a->d, a->mo, a->y);
  return 1;
}

static int is_att(const bdev_t *v) { return v->has_mfr && v->company == COMPANY_ATT && v->mfr_len >= ATT_DATA_LEN; }

/* ---- cơ sở dữ liệu ---- */
static void db_open(void)
{
  if (sqlite3_open(g_dbfile, &g_db) != SQLITE_OK) { g_db = NULL; return; }
  sqlite3_exec(g_db,
    "CREATE TABLE IF NOT EXISTS adv ("
    " id INTEGER PRIMARY KEY AUTOINCREMENT,"
    " pc_ts TEXT NOT NULL, address TEXT, rssi INTEGER, temp_x10 INTEGER, hum_x10 INTEGER,"
    " rtc_time TEXT, rtc_date TEXT, seq INTEGER, status INTEGER);", NULL, NULL, NULL);
}

static void db_save(const bdev_t *v, const att_t *a)
{
  sqlite3_stmt *st;
  char ts[24], t[16], d[16], ad[24];
  wchar_t wa[20];
  time_t now = time(NULL);
  if (!g_db) return;
  if (sqlite3_prepare_v2(g_db,
        "INSERT INTO adv(pc_ts,address,rssi,temp_x10,hum_x10,rtc_time,rtc_date,seq,status) VALUES(?,?,?,?,?,?,?,?,?)",
        -1, &st, NULL) != SQLITE_OK) return;
  strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", localtime(&now));
  addr_text(v->addr, wa);
  WideCharToMultiByte(CP_UTF8, 0, wa, -1, ad, sizeof(ad), NULL, NULL);
  att_time(a, t);
  att_date(a, d);
  sqlite3_bind_text(st, 1, ts, -1, SQLITE_STATIC);
  sqlite3_bind_text(st, 2, ad, -1, SQLITE_STATIC);
  sqlite3_bind_int(st, 3, v->rssi);
  if (a->temp >= 0) sqlite3_bind_int(st, 4, a->temp); else sqlite3_bind_null(st, 4);
  if (a->hum >= 0) sqlite3_bind_int(st, 5, a->hum); else sqlite3_bind_null(st, 5);
  if (strcmp(t, "--")) sqlite3_bind_text(st, 6, t, -1, SQLITE_STATIC); else sqlite3_bind_null(st, 6);
  if (strcmp(d, "--")) sqlite3_bind_text(st, 7, d, -1, SQLITE_STATIC); else sqlite3_bind_null(st, 7);
  sqlite3_bind_int(st, 8, a->seq);
  sqlite3_bind_int(st, 9, a->status);
  sqlite3_step(st);
  sqlite3_finalize(st);
}

static void summary_reload(void)
{
  sqlite3_stmt *st;
  wchar_t buf[200], last[32];
  if (!g_db) { SetWindowTextW(g_summary, L"Không mở được cơ sở dữ liệu."); return; }
  if (sqlite3_prepare_v2(g_db,
        "SELECT COUNT(*), IFNULL(AVG(temp_x10),0), IFNULL(AVG(hum_x10),0), IFNULL(AVG(rssi),0), IFNULL(MIN(rssi),0),"
        " IFNULL(MAX(rssi),0), IFNULL(MAX(pc_ts),'') FROM adv", -1, &st, NULL) != SQLITE_OK) return;
  if (sqlite3_step(st) == SQLITE_ROW) {
    utf8_to_w((const char *)sqlite3_column_text(st, 6), last, 32);
    if (sqlite3_column_int(st, 0) == 0)
      _snwprintf(buf, 199, L"Cơ sở dữ liệu: chưa lưu gói nào.");
    else
      _snwprintf(buf, 199, L"Cơ sở dữ liệu: %d gói. Trung bình %.1f °C, %.1f %%. RSSI trung bình %.0f dBm (từ %d đến %d). Gói gần nhất: %ls",
                 sqlite3_column_int(st, 0), sqlite3_column_double(st, 1) / 10.0, sqlite3_column_double(st, 2) / 10.0,
                 sqlite3_column_double(st, 3), sqlite3_column_int(st, 4), sqlite3_column_int(st, 5), last);
    SetWindowTextW(g_summary, buf);
  }
  sqlite3_finalize(st);
}

/* ---- nhận gói từ luồng WinRT ---- */
static bdev_t *dev_find(ULONGLONG addr, int create)
{
  for (int i = 0; i < g_ndev; i++) if (g_dev[i].addr == addr) return &g_dev[i];
  if (!create || g_ndev >= MAX_DEV) return NULL;
  memset(&g_dev[g_ndev], 0, sizeof(bdev_t));
  g_dev[g_ndev].addr = addr;
  g_dev[g_ndev].last_saved_seq = -1;
  return &g_dev[g_ndev++];
}

static void on_adv(const adv_msg_t *m)
{
  InterlockedIncrement(&g_events);
  bdev_t *v = dev_find(m->addr, 1);
  DWORD now = GetTickCount();
  if (!v) return;
  v->rssi = m->rssi;
  v->packets++;
  v->last_tick = now;
  if (m->name[0]) wcscpy(v->name, m->name);
  if (m->has_mfr) {
    v->has_mfr = 1;
    v->company = m->company;
    v->mfr_len = m->len;
    memcpy(v->mfr, m->data, m->len);
  }
  v->hist_rssi[v->hist_head] = m->rssi;
  v->hist_t[v->hist_head] = now;
  v->hist_head = (v->hist_head + 1) % HIST_N;
  if (v->hist_n < HIST_N) v->hist_n++;

  /* lưu khi gói ATT có nội dung mới */
  if (is_att(v) && v->name[0] && !_wcsnicmp(v->name, L"ATT", 3) && IsDlgButtonChecked(g_wnd, IDC_SAVE)) {
    att_t a = att_decode(v->mfr, v->mfr_len);
    if (a.ok && memcmp(v->last_saved_data, v->mfr, ATT_DATA_LEN) != 0) {
      memcpy(v->last_saved_data, v->mfr, ATT_DATA_LEN);
      v->last_saved_seq = a.seq;
      db_save(v, &a);
      summary_reload();
    }
  }
  g_dirty = 1;
}

/* ---- handler ITypedEventHandler (đối tượng COM tối giản, tĩnh) ---- */
typedef struct { void **vtbl; LONG ref; } handler_t;

static HRESULT __stdcall h_qi(void *self, const GUID *iid, void **out)
{
  if (IsEqualGUID(iid, &IID_IUnknown_) || IsEqualGUID(iid, &IID_RecvHandler) || IsEqualGUID(iid, &IID_IAgile)) {
    *out = self;
    return S_OK;
  }
  *out = NULL;
  return E_NOINTERFACE;
}
static ULONG __stdcall h_addref(void *self) { return (ULONG)InterlockedIncrement(&((handler_t *)self)->ref); }
static ULONG __stdcall h_release(void *self) { return (ULONG)InterlockedDecrement(&((handler_t *)self)->ref); }

static HRESULT __stdcall h_invoke(void *self, void *sender, void *args)
{
  void *adv = NULL, *vec = NULL;
  short rssi = 0;
  ULONGLONG addr = 0;
  adv_msg_t *m;
  UINT32 n = 0;
  (void)self; (void)sender;

  m = (adv_msg_t *)calloc(1, sizeof(*m));
  if (!m) return S_OK;
  CALL1(args, 6, &rssi);                                   /* get_RawSignalStrengthInDBm */
  CALL1(args, 7, &addr);                                   /* get_BluetoothAddress */
  m->rssi = rssi;
  m->addr = addr;
  if (SUCCEEDED(CALL1(args, 10, &adv)) && adv) {           /* get_Advertisement */
    void *hs = NULL;
    if (SUCCEEDED(CALL1(adv, 8, &hs)) && hs) {             /* get_LocalName */
      UINT32 l = 0;
      const wchar_t *w = p_WindowsGetStringRawBuffer(hs, &l);
      if (w && l) { if (l > 31) l = 31; memcpy(m->name, w, l * sizeof(wchar_t)); m->name[l] = 0; }
      p_WindowsDeleteString(hs);
    }
    if (SUCCEEDED(CALL1(adv, 11, &vec)) && vec) {          /* get_ManufacturerData: IVector */
      CALL1(vec, 7, &n);                                   /* get_Size */
      for (UINT32 i = 0; i < n; i++) {
        void *md = NULL, *buf = NULL, *acc = NULL;
        UINT16 company = 0;
        UINT32 len = 0;
        if (FAILED(CALL2(vec, 6, i, &md)) || !md) continue;   /* GetAt */
        CALL1(md, 6, &company);                            /* get_CompanyId */
        if (SUCCEEDED(CALL1(md, 8, &buf)) && buf) {        /* get_Data: IBuffer */
          CALL1(buf, 7, &len);                             /* get_Length */
          if (SUCCEEDED(((HRESULT (__stdcall *)(void *, const GUID *, void **))VTBL(buf)[0])(buf, &IID_IBufAcc, &acc)) && acc) {
            unsigned char *bytes = NULL;
            CALL1(acc, 3, &bytes);                         /* IBufferByteAccess::Buffer */
            if (bytes && (!m->has_mfr || company == COMPANY_ATT)) {
              m->has_mfr = 1;
              m->company = company;
              m->len = len > 32 ? 32 : (int)len;
              memcpy(m->data, bytes, m->len);
            }
            rel(acc);
          }
          rel(buf);
        }
        rel(md);
      }
      rel(vec);
    }
    rel(adv);
  }
  if (!g_wnd || !PostMessageW(g_wnd, WM_ADV, 0, (LPARAM)m)) free(m);
  return S_OK;
}

static void *g_vtbl_handler[4] = { (void *)h_qi, (void *)h_addref, (void *)h_release, (void *)h_invoke };
static handler_t g_handler = { g_vtbl_handler, 1 };

/* ---- điều khiển watcher ---- */
static BOOL winrt_load(void)
{
  HMODULE m = LoadLibraryW(L"combase.dll");
  if (!m) return FALSE;
  p_RoInitialize = (PFN_RoInitialize)GetProcAddress(m, "RoInitialize");
  p_RoActivateInstance = (PFN_RoActivateInstance)GetProcAddress(m, "RoActivateInstance");
  p_WindowsCreateString = (PFN_WindowsCreateString)GetProcAddress(m, "WindowsCreateString");
  p_WindowsDeleteString = (PFN_WindowsDeleteString)GetProcAddress(m, "WindowsDeleteString");
  p_WindowsGetStringRawBuffer = (PFN_WindowsGetStringRawBuffer)GetProcAddress(m, "WindowsGetStringRawBuffer");
  return p_RoInitialize && p_RoActivateInstance && p_WindowsCreateString && p_WindowsDeleteString && p_WindowsGetStringRawBuffer;
}

static void remove_received(void)
{
  ((HRESULT (__stdcall *)(void *, LONG64))VTBL(g_watcher)[20])(g_watcher, g_token);
}

static void scan_stop(void)
{
  if (!g_watcher) return;
  CALL0(g_watcher, 18);                                    /* Stop */
  remove_received();
  rel(g_watcher);
  g_watcher = NULL;
}

static BOOL scan_start(void)
{
  static const wchar_t cls[] = L"Windows.Devices.Bluetooth.Advertisement.BluetoothLEAdvertisementWatcher";
  void *hs = NULL, *insp = NULL;
  HRESULT hr;
  if (g_watcher) return TRUE;
  if (FAILED(p_WindowsCreateString(cls, (UINT32)wcslen(cls), &hs))) return FALSE;
  hr = p_RoActivateInstance(hs, &insp);
  p_WindowsDeleteString(hs);
  if (FAILED(hr) || !insp) { set_status(L"Không tạo được bộ quét BLE (lỗi 0x%08lX). Cần Windows 10 trở lên.", (unsigned long)hr); return FALSE; }
  hr = ((HRESULT (__stdcall *)(void *, const GUID *, void **))VTBL(insp)[0])(insp, &IID_IWatcher, &g_watcher);
  rel(insp);
  if (FAILED(hr) || !g_watcher) { g_watcher = NULL; set_status(L"Không lấy được giao diện bộ quét (0x%08lX).", (unsigned long)hr); return FALSE; }
  CALL1(g_watcher, 12, 1);                                 /* put_ScanningMode = Active, nhận cả scan response */
  hr = CALL2(g_watcher, 19, &g_handler, &g_token);         /* add_Received */
  if (FAILED(hr)) { rel(g_watcher); g_watcher = NULL; set_status(L"add_Received thất bại (0x%08lX).", (unsigned long)hr); return FALSE; }
  hr = (HRESULT)CALL0(g_watcher, 17);                      /* Start */
  if (FAILED(hr)) {
    remove_received();
    rel(g_watcher); g_watcher = NULL;
    set_status(L"Không bắt đầu quét được (0x%08lX). Bật Bluetooth của Windows rồi thử lại.", (unsigned long)hr);
    return FALSE;
  }
  return TRUE;
}


/* ---- giao diện ---- */
static void list_refresh(void)
{
  wchar_t prefix[32];
  int shown = 0, sel_row = -1;
  DWORD now = GetTickCount();
  GetWindowTextW(g_prefix, prefix, 32);

  SendMessageW(g_list, WM_SETREDRAW, FALSE, 0);
  SendMessageW(g_list, LVM_DELETEALLITEMS, 0, 0);
  for (int i = 0; i < g_ndev; i++) {
    bdev_t *v = &g_dev[i];
    wchar_t c[9][40];
    char t[16], d[16], tp[16], hm[16];
    LVITEMW it;
    int row;
    if (prefix[0] && _wcsnicmp(v->name, prefix, wcslen(prefix)) != 0) continue;
    wcscpy(c[0], v->name[0] ? v->name : L"(không tên)");
    addr_text(v->addr, c[1]);
    _snwprintf(c[2], 39, L"%d", v->rssi);
    c[3][0] = c[4][0] = c[5][0] = c[6][0] = c[7][0] = 0;
    if (is_att(v)) {
      att_t a = att_decode(v->mfr, v->mfr_len);
      att_time(&a, t);
      att_date(&a, d);
      x10_str(a.temp, tp);
      x10_str(a.hum, hm);
      utf8_to_w(tp, c[3], 40);
      utf8_to_w(hm, c[4], 40);
      utf8_to_w(t, c[5], 40);
      utf8_to_w(d, c[6], 40);
      _snwprintf(c[7], 39, L"%d", a.seq);
    } else if (v->has_mfr) {
      _snwprintf(c[3], 39, L"hãng 0x%04X", v->company);
    }
    _snwprintf(c[8], 39, L"%u", v->packets);
    memset(&it, 0, sizeof(it));
    it.mask = LVIF_TEXT | LVIF_PARAM;
    it.iItem = shown;
    it.pszText = c[0];
    it.lParam = (LPARAM)i;
    row = (int)SendMessageW(g_list, LVM_INSERTITEMW, 0, (LPARAM)&it);
    for (int k = 1; k < 9; k++) {
      LVITEMW s;
      memset(&s, 0, sizeof(s));
      s.iSubItem = k;
      s.pszText = c[k];
      SendMessageW(g_list, LVM_SETITEMTEXTW, (WPARAM)row, (LPARAM)&s);
    }
    if (v->addr == g_sel_addr) sel_row = row;
    shown++;
  }
  if (sel_row < 0 && shown > 0) {
    LVITEMW q;
    memset(&q, 0, sizeof(q));
    q.mask = LVIF_PARAM;
    q.iItem = 0;
    SendMessageW(g_list, LVM_GETITEMW, 0, (LPARAM)&q);
    g_sel_addr = g_dev[q.lParam].addr;
    sel_row = 0;
  }
  if (sel_row >= 0) {
    LVITEMW q;
    memset(&q, 0, sizeof(q));
    q.stateMask = LVIS_SELECTED | LVIS_FOCUSED;
    q.state = LVIS_SELECTED | LVIS_FOCUSED;
    SendMessageW(g_list, LVM_SETITEMSTATE, (WPARAM)sel_row, (LPARAM)&q);
  }
  SendMessageW(g_list, WM_SETREDRAW, TRUE, 0);
  (void)now;
  {
    wchar_t buf[160];
    if (g_demo)
      _snwprintf(buf, 159, L"Chế độ demo: gói quảng bá giả lập của %d board (không dùng Bluetooth). Đã nhận %ld gói.", g_ndev, (long)g_events);
    else if (g_scanning)
      _snwprintf(buf, 159, L"Đang quét. Thấy %d thiết bị, hiển thị %d. Đã nhận %ld gói quảng bá.", g_ndev, shown, (long)g_events);
    else
      _snwprintf(buf, 159, L"Đã dừng quét. %d thiết bị, hiển thị %d.", g_ndev, shown);
    set_status(L"%ls", buf);
  }
}

static void decode_refresh(void)
{
  bdev_t *v = dev_find(g_sel_addr, 0);
  wchar_t rows[14][3][96];
  int n = 0;
  LVITEMW it;

  SendMessageW(g_decode, LVM_DELETEALLITEMS, 0, 0);
  if (!v) return;

  wcscpy(rows[n][0], L"Tên thiết bị"); wcscpy(rows[n][1], L"Local name"); wcscpy(rows[n][2], v->name[0] ? v->name : L"(không có)"); n++;
  wcscpy(rows[n][0], L"RSSI"); wcscpy(rows[n][1], L""); _snwprintf(rows[n][2], 95, L"%d dBm", v->rssi); n++;
  if (v->has_mfr) {
    wcscpy(rows[n][0], L"ID hãng");
    _snwprintf(rows[n][1], 95, L"%02X %02X", v->company & 255, v->company >> 8);
    _snwprintf(rows[n][2], 95, L"0x%04X%ls", v->company, v->company == COMPANY_ATT ? L" (ATT)" : L"");
    n++;
  }
  if (is_att(v)) {
    att_t a = att_decode(v->mfr, v->mfr_len);
    char t[16], d[16];
    wchar_t wt[20], wd[20], wv[24];
    char tp[16], hm[16];
    att_time(&a, t);
    att_date(&a, d);
    utf8_to_w(t, wt, 20);
    utf8_to_w(d, wd, 20);
    x10_str(a.temp, tp);
    x10_str(a.hum, hm);
    wcscpy(rows[n][0], L"Nhiệt độ");
    _snwprintf(rows[n][1], 95, L"%02X %02X", v->mfr[0], v->mfr[1]);
    utf8_to_w(tp, wv, 24);
    if (a.temp >= 0) _snwprintf(rows[n][2], 95, L"%ls °C", wv); else wcscpy(rows[n][2], L"không hợp lệ (FF)");
    n++;
    wcscpy(rows[n][0], L"Độ ẩm");
    _snwprintf(rows[n][1], 95, L"%02X %02X", v->mfr[2], v->mfr[3]);
    utf8_to_w(hm, wv, 24);
    if (a.hum >= 0) _snwprintf(rows[n][2], 95, L"%ls %%", wv); else wcscpy(rows[n][2], L"không hợp lệ (FF)");
    n++;
    wcscpy(rows[n][0], L"Giờ RTC");
    _snwprintf(rows[n][1], 95, L"%02X %02X %02X", v->mfr[4], v->mfr[5], v->mfr[6]);
    wcscpy(rows[n][2], wt);
    n++;
    wcscpy(rows[n][0], L"Ngày RTC");
    _snwprintf(rows[n][1], 95, L"%02X %02X %02X", v->mfr[7], v->mfr[8], v->mfr[9]);
    wcscpy(rows[n][2], wd);
    n++;
    wcscpy(rows[n][0], L"Cờ trạng thái");
    _snwprintf(rows[n][1], 95, L"%02X", a.status);
    _snwprintf(rows[n][2], 95, L"DHT11 %ls, RTC %ls%ls", (a.status & 1) ? L"OK" : L"lỗi", (a.status & 2) ? L"OK" : L"lỗi",
               (a.status & 8) ? L", giá trị cũ" : L"");
    n++;
    wcscpy(rows[n][0], L"Số thứ tự gói");
    _snwprintf(rows[n][1], 95, L"%02X", a.seq);
    _snwprintf(rows[n][2], 95, L"%d", a.seq);
    n++;
  } else if (v->has_mfr) {
    wcscpy(rows[n][0], L"Dữ liệu hãng");
    rows[n][1][0] = 0;
    for (int i = 0; i < v->mfr_len && i < 8; i++) _snwprintf(rows[n][1] + i * 3, 4, L"%02X ", v->mfr[i]);
    _snwprintf(rows[n][2], 95, L"%d byte, không phải gói của board ATT", v->mfr_len);
    n++;
  }
  for (int r = 0; r < n; r++) {
    int row;
    memset(&it, 0, sizeof(it));
    it.mask = LVIF_TEXT;
    it.iItem = r;
    it.pszText = rows[r][0];
    row = (int)SendMessageW(g_decode, LVM_INSERTITEMW, 0, (LPARAM)&it);
    for (int k = 1; k < 3; k++) {
      LVITEMW s;
      memset(&s, 0, sizeof(s));
      s.iSubItem = k;
      s.pszText = rows[r][k];
      SendMessageW(g_decode, LVM_SETITEMTEXTW, (WPARAM)row, (LPARAM)&s);
    }
  }
}

static LRESULT CALLBACK rssi_proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
  if (m == WM_PAINT) {
    PAINTSTRUCT ps;
    RECT rc;
    HDC dc = BeginPaint(h, &ps);
    int L = 44, T = 14, B = 22, R = 12, W, H;
    HPEN grid = CreatePen(PS_SOLID, 1, RGB(214, 218, 224));
    HPEN axis = CreatePen(PS_SOLID, 1, RGB(120, 126, 136));
    HPEN line = CreatePen(PS_SOLID, 2, RGB(32, 36, 44));
    HPEN weak = CreatePen(PS_DOT, 1, RGB(160, 90, 60));
    bdev_t *v = dev_find(g_sel_addr, 0);
    DWORD now = GetTickCount();
    const int lo = -100, hi = -30;

    GetClientRect(h, &rc);
    FillRect(dc, &rc, (HBRUSH)GetStockObject(WHITE_BRUSH));
    W = rc.right - L - R;
    H = rc.bottom - T - B;
    SetBkMode(dc, TRANSPARENT);
    SelectObject(dc, g_font_small);
    SetTextColor(dc, RGB(79, 87, 102));
    for (int val = lo; val <= hi; val += 10) {
      int y = T + H - (H * (val - lo)) / (hi - lo);
      wchar_t t[16];
      RECT tr;
      SelectObject(dc, grid);
      MoveToEx(dc, L, y, NULL);
      LineTo(dc, L + W, y);
      _snwprintf(t, 15, L"%d", val);
      tr.left = 0; tr.right = L - 6; tr.top = y - 8; tr.bottom = y + 8;
      DrawTextW(dc, t, -1, &tr, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    }
    {
      int y = T + H - (H * (-85 - lo)) / (hi - lo);          /* ngưỡng tín hiệu yếu */
      SelectObject(dc, weak);
      MoveToEx(dc, L, y, NULL);
      LineTo(dc, L + W, y);
    }
    SelectObject(dc, axis);
    MoveToEx(dc, L, T, NULL);
    LineTo(dc, L, T + H);
    LineTo(dc, L + W, T + H);
    {
      RECT tr;
      tr.left = L; tr.right = L + 80; tr.top = T + H + 3; tr.bottom = rc.bottom;
      DrawTextW(dc, L"60 giây trước", -1, &tr, DT_LEFT | DT_SINGLELINE);
      tr.left = L + W - 40; tr.right = L + W + 8;
      DrawTextW(dc, L"nay", -1, &tr, DT_RIGHT | DT_SINGLELINE);
    }
    if (v && v->hist_n > 0) {
      int first = 1;
      SelectObject(dc, line);
      for (int k = 0; k < v->hist_n; k++) {
        int idx = (v->hist_head - v->hist_n + k + HIST_N) % HIST_N;
        long age = (long)(now - v->hist_t[idx]);
        int val, x, y;
        if (age > HIST_SECONDS * 1000) continue;
        val = v->hist_rssi[idx];
        if (val < lo) val = lo;
        if (val > hi) val = hi;
        x = L + W - (int)((long)W * age / (HIST_SECONDS * 1000));
        y = T + H - (H * (val - lo)) / (hi - lo);
        if (first) { MoveToEx(dc, x, y, NULL); first = 0; } else LineTo(dc, x, y);
      }
    } else {
      RECT r2 = rc;
      SetTextColor(dc, RGB(79, 87, 102));
      DrawTextW(dc, L"Chưa có gói nào. Bấm Bắt đầu quét.", -1, &r2, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
    DeleteObject(grid); DeleteObject(axis); DeleteObject(line); DeleteObject(weak);
    EndPaint(h, &ps);
    return 0;
  }
  return DefWindowProcW(h, m, w, l);
}

/* ---- chế độ --demo: giả lập 2 board để xem giao diện khi chưa có phần cứng ---- */
static unsigned char to_bcd(int v) { return (unsigned char)(((v / 10) << 4) | (v % 10)); }

static void demo_tick(void)
{
  static const ULONGLONG addr[2] = { 0xCC86EC7DBD5BULL, 0xCC86EC7DBD6AULL };
  static const wchar_t *name[2] = { L"ATT-01", L"ATT-02" };
  static int tick, seq[2], rssi[2] = { -58, -71 }, temp[2] = { 273, 291 }, hum[2] = { 605, 548 };
  static unsigned char data[2][ATT_DATA_LEN];
  time_t now = time(NULL);
  struct tm *tm = localtime(&now);
  tick++;
  for (int b = 0; b < 2; b++) {
    adv_msg_t m;
    if (tick % 3 == 1 + b % 2) {                         /* board lấy mẫu mới */
      seq[b]++;
      temp[b] += (rand() % 5) - 2;
      hum[b] += (rand() % 7) - 3;
      if (temp[b] < 150) temp[b] = 150;
      if (temp[b] > 400) temp[b] = 400;
      if (hum[b] < 200) hum[b] = 200;
      if (hum[b] > 950) hum[b] = 950;
      data[b][0] = to_bcd(temp[b] / 100); data[b][1] = to_bcd(temp[b] % 100);
      data[b][2] = to_bcd(hum[b] / 100); data[b][3] = to_bcd(hum[b] % 100);
      data[b][4] = to_bcd(tm->tm_hour); data[b][5] = to_bcd(tm->tm_min); data[b][6] = to_bcd(tm->tm_sec);
      data[b][7] = to_bcd(tm->tm_mday); data[b][8] = to_bcd(tm->tm_mon + 1); data[b][9] = to_bcd(tm->tm_year % 100);
      data[b][10] = 3;
      data[b][11] = (unsigned char)seq[b];
    } else if (!seq[b]) {                                /* chưa có mẫu nào */
      memset(data[b], 0xFF, ATT_DATA_LEN);
      data[b][10] = 0;
      data[b][11] = 0;
    }
    rssi[b] += (rand() % 7) - 3 + (rssi[b] < (b ? -75 : -62) ? 1 : -1);
    memset(&m, 0, sizeof(m));
    m.addr = addr[b];
    m.rssi = rssi[b];
    wcscpy(m.name, name[b]);
    m.has_mfr = 1;
    m.company = COMPANY_ATT;
    m.len = ATT_DATA_LEN;
    memcpy(m.data, data[b], ATT_DATA_LEN);
    on_adv(&m);
  }
}

static void do_toggle(void)
{
  if (g_scanning) {
    scan_stop();
    g_scanning = 0;
    SetWindowTextW(g_start, L"Bắt đầu quét");
  } else if (scan_start()) {
    g_scanning = 1;
    SetWindowTextW(g_start, L"Dừng quét");
  }
  list_refresh();
}

static LRESULT CALLBACK wnd_proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
  switch (m) {
    case WM_COMMAND:
      switch (LOWORD(w)) {
        case IDC_START: do_toggle(); break;
        case IDC_PREFIX: if (HIWORD(w) == EN_CHANGE) { g_dirty = 1; } break;
      }
      return 0;
    case WM_NOTIFY: {
      NMHDR *nh = (NMHDR *)l;
      if (nh->idFrom == IDC_LIST && nh->code == LVN_ITEMCHANGED) {
        NMLISTVIEW *nl = (NMLISTVIEW *)l;
        if ((nl->uChanged & LVIF_STATE) && (nl->uNewState & LVIS_SELECTED) && !(nl->uOldState & LVIS_SELECTED)) {
          LVITEMW q;
          memset(&q, 0, sizeof(q));
          q.mask = LVIF_PARAM;
          q.iItem = nl->iItem;
          SendMessageW(g_list, LVM_GETITEMW, 0, (LPARAM)&q);
          g_sel_addr = g_dev[q.lParam].addr;
          decode_refresh();
          InvalidateRect(g_rssi, NULL, TRUE);
        }
      }
      return 0;
    }
    case WM_ADV: {
      adv_msg_t *a = (adv_msg_t *)l;
      on_adv(a);
      free(a);
      return 0;
    }
    case WM_TIMER:
      if (w == IDT_DEMO) demo_tick();
      if (w == IDT_UI && g_dirty) {
        g_dirty = 0;
        list_refresh();
        decode_refresh();
        InvalidateRect(g_rssi, NULL, TRUE);
      }
      return 0;
    case WM_CTLCOLORSTATIC: {
      HDC dc = (HDC)w;
      SetBkMode(dc, TRANSPARENT);
      return (LRESULT)GetSysColorBrush(COLOR_BTNFACE);
    }
    case WM_DESTROY:
      KillTimer(h, IDT_UI);
      scan_stop();
      if (g_db) sqlite3_close(g_db);
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProcW(h, m, w, l);
}

static HWND mk(const wchar_t *cls, const wchar_t *text, DWORD style, int x, int y, int w, int h, int id)
{
  HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, x, y, w, h, g_wnd, (HMENU)(INT_PTR)id, g_inst, NULL);
  SendMessageW(c, WM_SETFONT, (WPARAM)g_font, TRUE);
  return c;
}

static HWND mk_list(int id, int x, int y, int w, int h, const wchar_t **names, const int *widths, int n)
{
  HWND lv = CreateWindowExW(WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
                            x, y, w, h, g_wnd, (HMENU)(INT_PTR)id, g_inst, NULL);
  SendMessageW(lv, WM_SETFONT, (WPARAM)g_font, TRUE);
  SendMessageW(lv, LVM_SETEXTENDEDLISTVIEWSTYLE, 0, LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES);
  for (int i = 0; i < n; i++) {
    LVCOLUMNW col;
    memset(&col, 0, sizeof(col));
    col.mask = LVCF_TEXT | LVCF_WIDTH;
    col.pszText = (LPWSTR)names[i];
    col.cx = widths[i];
    SendMessageW(lv, LVM_INSERTCOLUMNW, (WPARAM)i, (LPARAM)&col);
  }
  return lv;
}

static void build_ui(void)
{
  static const wchar_t *n1[9] = { L"Tên", L"Địa chỉ", L"RSSI", L"°C", L"%RH", L"Giờ RTC", L"Ngày RTC", L"Seq", L"Gói" };
  static const int w1[9] = { 56, 132, 40, 46, 46, 72, 88, 34, 38 };
  static const wchar_t *n2[3] = { L"Trường", L"Byte hex", L"Giá trị" };
  static const int w2[3] = { 90, 104, 176 };

  mk(L"STATIC", L"Tên thiết bị bắt đầu bằng:", 0, 12, 14, 170, 22, 0);
  g_prefix = mk(L"EDIT", L"ATT", WS_BORDER | WS_TABSTOP, 184, 10, 100, 24, IDC_PREFIX);
  g_start = mk(L"BUTTON", L"Bắt đầu quét", WS_TABSTOP, 296, 9, 130, 26, IDC_START);
  mk(L"BUTTON", L"Lưu gói mới vào cơ sở dữ liệu", BS_AUTOCHECKBOX | WS_TABSTOP, 444, 10, 250, 24, IDC_SAVE);
  CheckDlgButton(g_wnd, IDC_SAVE, BST_CHECKED);
  g_info = mk(L"STATIC", L"Để trống ô tên: xem mọi thiết bị BLE.", 0, 700, 14, 290, 22, IDC_INFO);

  mk(L"STATIC", L"Thiết bị đang quảng bá", 0, 12, 46, 300, 20, 0);
  g_list = mk_list(IDC_LIST, 10, 68, 590, 280, n1, w1, 9);
  mk(L"STATIC", L"Giải mã gói quảng bá của thiết bị đang chọn", 0, 614, 46, 370, 20, 0);
  g_decode = mk_list(IDC_DECODE, 610, 68, 380, 280, n2, w2, 3);

  mk(L"STATIC", L"RSSI (dBm) của thiết bị đang chọn theo thời gian. Đường chấm: ngưỡng yếu -85 dBm", 0, 12, 358, 620, 20, 0);
  g_rssi = CreateWindowExW(WS_EX_CLIENTEDGE, L"AttRssi", L"", WS_CHILD | WS_VISIBLE, 10, 380, 980, 210, g_wnd, (HMENU)(INT_PTR)IDC_RSSI, g_inst, NULL);
  g_summary = mk(L"STATIC", L"", 0, 12, 596, 976, 22, IDC_SUMMARY);
  g_status = mk(L"STATIC", L"Bấm Bắt đầu quét. Cần bật Bluetooth của Windows.", SS_SUNKEN, 10, 626, 980, 24, IDC_STATUS);
}

static void selftest(int seconds, const char *out)
{
  FILE *f;
  DWORD end = GetTickCount() + (DWORD)seconds * 1000;
  MSG msg;
  g_wnd = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, g_inst, NULL);   /* nhận WM_ADV */
  if (!scan_start()) { f = fopen(out, "w"); if (f) { char e[512]; WideCharToMultiByte(CP_UTF8, 0, g_last_status, -1, e, sizeof(e), NULL, NULL); fprintf(f, "scan_start failed: %s\n", e); fclose(f); } return; }
  while ((LONG)(GetTickCount() - end) < 0) {
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
      if (msg.message == WM_ADV) { on_adv((adv_msg_t *)msg.lParam); free((void *)msg.lParam); }
    }
    Sleep(20);
  }
  scan_stop();
  f = fopen(out, "w");
  if (!f) return;
  fprintf(f, "events=%ld devices=%d\n", (long)g_events, g_ndev);
  for (int i = 0; i < g_ndev; i++) {
    bdev_t *v = &g_dev[i];
    char nm[64];
    wchar_t a[20];
    char ab[24];
    WideCharToMultiByte(CP_UTF8, 0, v->name, -1, nm, sizeof(nm), NULL, NULL);
    addr_text(v->addr, a);
    WideCharToMultiByte(CP_UTF8, 0, a, -1, ab, sizeof(ab), NULL, NULL);
    fprintf(f, "%s | %s | rssi %d | pkts %u", ab, nm[0] ? nm : "-", v->rssi, v->packets);
    if (v->has_mfr) {
      fprintf(f, " | company 0x%04X len %d:", v->company, v->mfr_len);
      for (int k = 0; k < v->mfr_len && k < 20; k++) fprintf(f, " %02X", v->mfr[k]);
    }
    fprintf(f, "\n");
  }
  fclose(f);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show)
{
  WNDCLASSW wc;
  INITCOMMONCONTROLSEX icc;
  RECT rc = { 0, 0, 1000, 660 };
  MSG msg;
  (void)prev;
  g_inst = inst;

  if (!winrt_load() || FAILED(p_RoInitialize(1))) {                 /* RO_INIT_MULTITHREADED */
    MessageBoxW(NULL, L"Không khởi tạo được Windows Runtime. Cần Windows 10 trở lên.", L"Lỗi", MB_ICONERROR);
    return 1;
  }
  if (cmd && strstr(cmd, "--selftest")) {
    const char *p = strstr(cmd, "--selftest") + 10;
    int sec = atoi(p);
    selftest(sec > 0 ? sec : 8, "selftest.txt");
    return 0;
  }

  icc.dwSize = sizeof(icc);
  icc.dwICC = ICC_LISTVIEW_CLASSES;
  InitCommonControlsEx(&icc);

  memset(&wc, 0, sizeof(wc));
  wc.lpfnWndProc = wnd_proc;
  wc.hInstance = inst;
  wc.hCursor = LoadCursor(NULL, IDC_ARROW);
  wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
  wc.lpszClassName = L"AttBleMain";
  RegisterClassW(&wc);
  memset(&wc, 0, sizeof(wc));
  wc.lpfnWndProc = rssi_proc;
  wc.hInstance = inst;
  wc.hCursor = LoadCursor(NULL, IDC_ARROW);
  wc.lpszClassName = L"AttRssi";
  RegisterClassW(&wc);

  g_font = CreateFontW(-14, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
  g_font_small = CreateFontW(-12, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
  g_font_mono = g_font;

  AdjustWindowRect(&rc, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE);
  g_wnd = CreateWindowExW(0, L"AttBleMain", L"Bắt gói quảng bá BLE: nhiệt độ, độ ẩm, giờ RTC",
                          WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                          CW_USEDEFAULT, CW_USEDEFAULT, rc.right - rc.left, rc.bottom - rc.top,
                          NULL, NULL, inst, NULL);
  build_ui();
  g_demo = cmd && strstr(cmd, "--demo") != NULL;
  if (g_demo) g_dbfile = "attcard_demo.db";                 /* không làm bẩn sensor.db thật */
  db_open();
  summary_reload();
  SetTimer(g_wnd, IDT_UI, 250, NULL);
  if (g_demo) {
    SetTimer(g_wnd, IDT_DEMO, 700, NULL);
    set_status(L"Chế độ demo: gói quảng bá giả lập của 2 board ATT-01, ATT-02 (không dùng Bluetooth).");
  }
  ShowWindow(g_wnd, show);
  UpdateWindow(g_wnd);
  if (strstr(cmd ? cmd : "", "--auto")) do_toggle();

  while (GetMessageW(&msg, NULL, 0, 0) > 0) {
    if (!IsDialogMessageW(g_wnd, &msg)) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
  }
  return (int)msg.wParam;
}
