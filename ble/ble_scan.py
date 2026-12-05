"""BLE scanner for the attendance board (RFID RC522 + TinyRTC): decode its advertising data and show it.

Needs a laptop with Bluetooth and `pip install bleak` (not needed for --demo).
Usage: python ble_scan.py [--db ../attendance.db] [--seconds N] [--port 8765]
                          [--no-ui] [--no-browser] [--demo]

Advertising packet (firmware custom_adv.h): complete local name "ATT-01" plus
manufacturer data with company ID 0x02FF. The 16 data bytes are:
  uid_len, uid[7], hour, minute, second, day, month, year (BCD), status, seq
A field that is not available (no card yet, item not selected, RTC error) is 0xFF.
status bits: 1 = RFID chip answers, 2 = RTC readable, 4 = packet carries a card.
Every packet with a new `seq` is stored in the `adv` table of the SQLite file
shared with attcard_gui.exe. A local web page (ble/ui) shows the live data at
http://127.0.0.1:<port>/ ; --demo feeds it labeled sample data instead of
scanning, so the page can be previewed without a board.
"""
import argparse
import asyncio
import json
import os
import pathlib
import random
import sqlite3
import threading
import time
import webbrowser
from collections import deque
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

DEVICE_PREFIX = "ATT"
COMPANY_ID = 0x02FF
PAYLOAD_LEN = 16
INVALID = 0xFF
ST_RFID_OK, ST_RTC_OK, ST_CARD = 0x01, 0x02, 0x04
HERE = os.path.dirname(os.path.abspath(__file__))
UI_DIR = os.path.join(HERE, "ui")
DEFAULT_DB = os.path.join(HERE, "..", "attendance.db")
HISTORY_SECONDS = 300
RATE_WINDOW = 5.0

SCHEMA = """
CREATE TABLE IF NOT EXISTS adv (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  pc_ts TEXT NOT NULL, address TEXT, rssi INTEGER, uid TEXT,
  rtc_time TEXT, rtc_date TEXT, seq INTEGER, status INTEGER);
"""

CONTENT_TYPES = {
    ".html": "text/html; charset=utf-8",
    ".css": "text/css; charset=utf-8",
    ".js": "application/javascript; charset=utf-8",
    ".woff2": "font/woff2",
    ".svg": "image/svg+xml",
}


def bcd(b):
    """BCD byte -> int, or None for 0xFF or a bad digit."""
    if b == INVALID or (b >> 4) > 9 or (b & 15) > 9:
        return None
    return (b >> 4) * 10 + (b & 15)


def decode_fields(payload: bytes):
    """Return a dict of decoded fields (None for missing ones) or None."""
    if len(payload) < PAYLOAD_LEN:
        return None
    uid_len = payload[0]
    uid = None
    if uid_len in (4, 7):
        uid = payload[1:1 + uid_len].hex().upper()
    t = [bcd(x) for x in payload[8:11]]
    d = [bcd(x) for x in payload[11:14]]
    ok_t = None not in t
    ok_d = None not in d
    status = payload[14]
    return {"uid": uid, "uid_len": uid_len if uid else None,
            "hour": t[0] if ok_t else None, "minute": t[1] if ok_t else None,
            "second": t[2] if ok_t else None,
            "day": d[0] if ok_d else None, "month": d[1] if ok_d else None,
            "year": d[2] if ok_d else None,
            "status": status, "rfid_ok": bool(status & ST_RFID_OK),
            "rtc_ok": bool(status & ST_RTC_OK), "card": bool(status & ST_CARD),
            "seq": payload[15]}


def decode(payload: bytes):
    """Return (uid, time_text, date_text, status, seq); None when not an attendance packet."""
    f = decode_fields(payload)
    if f is None:
        return None
    time_text = date_text = None
    if f["hour"] is not None:
        time_text = f"{f['hour']:02d}:{f['minute']:02d}:{f['second']:02d}"
    if f["day"] is not None:
        date_text = f"{f['day']:02d}/{f['month']:02d}/20{f['year']:02d}"
    return f["uid"], time_text, date_text, f["status"], f["seq"]


def rtc_offset(fields, now):
    """Seconds the board's RTC is ahead of this PC's clock, or None.

    Needs both time and date in the payload. The RTC counts whole seconds, so
    the value moves in a sawtooth between -1 and 0 around its true offset."""
    if fields["hour"] is None or fields["day"] is None:
        return None
    try:
        rtc = time.mktime((2000 + fields["year"], fields["month"], fields["day"],
                           fields["hour"], fields["minute"], fields["second"],
                           0, 0, -1))
    except (ValueError, OverflowError):
        return None
    return rtc - now


class Registry:
    """Thread-safe table of every BLE device heard, for the web page."""

    def __init__(self, demo: bool):
        self.demo = demo
        self.lock = threading.Lock()
        self.devices = {}
        self.started = time.time()
        self.error = None  # text shown on the page when scanning fails

    def clear(self):
        with self.lock:
            self.devices.clear()

    def update(self, address, name, rssi, mfg):
        now = time.time()
        with self.lock:
            d = self.devices.get(address)
            if d is None:
                d = {"address": address, "name": None, "first_seen": now,
                     "packets": 0, "history": deque(maxlen=2000),
                     "stamps": deque(maxlen=200), "fields": None, "raw": None,
                     "offsets": deque(maxlen=2000), "log": deque(maxlen=40)}
                self.devices[address] = d
            if name:
                d["name"] = name
            d["rssi"] = rssi
            d["last_seen"] = now
            d["packets"] += 1
            d["history"].append((now, rssi))
            d["stamps"].append(now)
            if mfg is not None:
                fields = decode_fields(bytes(mfg))
                if fields is not None:
                    d["fields"] = fields
                    d["raw"] = list(mfg)
                    d["log"].append((now, rssi, list(mfg), fields))
                    offset = rtc_offset(fields, now)
                    if offset is not None:
                        d["offsets"].append((now, offset))

    def snapshot(self):
        now = time.time()
        out = []
        with self.lock:
            for d in self.devices.values():
                is_att = d["fields"] is not None
                recent = sum(1 for t in d["stamps"] if now - t <= RATE_WINDOW)
                window = max(min(RATE_WINDOW, now - d["first_seen"]), 1.0)
                tail = list(d["stamps"])[-9:]
                interval = ((tail[-1] - tail[0]) / (len(tail) - 1)
                            if len(tail) >= 2 else None)
                out.append({
                    "interval": None if interval is None else round(interval, 3),
                    "address": d["address"],
                    "name": d["name"],
                    "is_attcard": is_att,
                    "rssi": d["rssi"],
                    "first_seen": d["first_seen"],
                    "last_seen": d["last_seen"],
                    "packets": d["packets"],
                    "rate": round(recent / window, 1),
                    "history": [[round(t - now, 1), r] for t, r in d["history"]
                                if now - t <= HISTORY_SECONDS],
                    "offset_history": [[round(t - now, 1), round(v, 2)]
                                       for t, v in d["offsets"]
                                       if now - t <= HISTORY_SECONDS],
                    "log": [[round(t - now, 1), r, raw, f]
                            for t, r, raw, f in list(d["log"])[-14:]],
                    "fields": d["fields"],
                    "raw": d["raw"],
                })
        return {"demo": self.demo, "error": self.error,
                "now": now, "started": self.started,
                "company_id": COMPANY_ID, "devices": out}


def history(db_path):
    """Aggregate the stored `adv` rows for the analysis panel of the web page."""
    out = {"total": 0, "uids": 0, "devices": 0, "first": None, "last": None,
           "by_uid": [], "by_hour": [0] * 24, "by_device": []}
    if not os.path.isfile(db_path):
        return out
    try:
        con = sqlite3.connect(pathlib.Path(db_path).resolve().as_uri() + "?mode=ro", uri=True)
        try:
            row = con.execute("SELECT COUNT(*), COUNT(DISTINCT uid), COUNT(DISTINCT address),"
                              " MIN(pc_ts), MAX(pc_ts) FROM adv").fetchone()
            out.update(total=row[0], uids=row[1], devices=row[2], first=row[3], last=row[4])
            out["by_uid"] = [{"uid": u, "count": c} for u, c in con.execute(
                "SELECT uid, COUNT(*) FROM adv WHERE uid IS NOT NULL"
                " GROUP BY uid ORDER BY COUNT(*) DESC, uid LIMIT 8")]
            for h, c in con.execute("SELECT CAST(strftime('%H', pc_ts) AS INTEGER), COUNT(*)"
                                    " FROM adv GROUP BY 1"):
                if h is not None and 0 <= h < 24:
                    out["by_hour"][h] = c
            out["by_device"] = [{"address": a, "count": c, "avg": round(avg, 1), "min": lo, "max": hi}
                                for a, c, avg, lo, hi in con.execute(
                "SELECT address, COUNT(*), AVG(rssi), MIN(rssi), MAX(rssi) FROM adv"
                " GROUP BY address ORDER BY COUNT(*) DESC")]
        finally:
            con.close()
    except sqlite3.Error:
        pass  # no table yet: report an empty history
    return out


def make_handler(registry: Registry, db_path: str):
    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def _send(self, status, body, content_type):
            self.send_response(status)
            self.send_header("Content-Type", content_type)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)

        def do_GET(self):
            path = self.path.split("?", 1)[0]
            if path == "/api/state":
                body = json.dumps(registry.snapshot()).encode("utf-8")
                self._send(200, body, "application/json")
                return
            if path == "/api/history":
                body = json.dumps(history(db_path)).encode("utf-8")
                self._send(200, body, "application/json")
                return
            if path == "/":
                path = "/index.html"
            full = os.path.normpath(os.path.join(UI_DIR, path.lstrip("/")))
            if not full.startswith(UI_DIR + os.sep) or not os.path.isfile(full):
                self._send(404, b"Not found", "text/plain; charset=utf-8")
                return
            with open(full, "rb") as handle:
                data = handle.read()
            ext = os.path.splitext(full)[1].lower()
            self._send(200, data, CONTENT_TYPES.get(ext, "application/octet-stream"))

        def do_POST(self):
            if self.path.split("?", 1)[0] == "/api/clear":
                registry.clear()
                self._send(200, b"{}", "application/json")
                return
            self._send(404, b"Not found", "text/plain; charset=utf-8")

    return Handler


def start_server(registry: Registry, port: int, db_path: str):
    server = ThreadingHTTPServer(("127.0.0.1", port), make_handler(registry, db_path))
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server


def to_bcd(v):
    return ((v // 10) << 4) | (v % 10)


def make_payload(uid, now_struct, status, seq):
    """Build the 16 data bytes exactly like firmware custom_adv.c."""
    if uid is None:
        data = [INVALID] * 8
    else:
        raw = list(uid) + [0] * (7 - len(uid))
        data = [len(uid)] + raw
    if status & ST_RTC_OK:
        data += [to_bcd(now_struct.tm_hour), to_bcd(now_struct.tm_min), to_bcd(now_struct.tm_sec),
                 to_bcd(now_struct.tm_mday), to_bcd(now_struct.tm_mon), to_bcd(now_struct.tm_year % 100)]
    else:
        data += [INVALID] * 6
    data += [status, seq & 0xFF]
    return bytes(data)


def run_demo(registry: Registry, seconds: float) -> None:
    """Feed labeled sample devices; no Bluetooth involved."""
    rng = random.Random(7)
    cards = [bytes.fromhex(x) for x in ("04A1B2C3", "04D4E5F6", "0488112A", "04F00D31D2A980")]
    # address, name, base rssi, rtc skew (s), card scanned at start
    cast = [
        ("AA:BB:CC:00:00:01", "ATT-01", -52, 0, True),
        ("AA:BB:CC:00:00:02", "ATT-01", -67, 7, True),
        ("AA:BB:CC:00:00:03", "ATT-01", -81, -3, False),
        ("5C:E8:11:3A:90:4D", "Mi Smart Band 6", -74, 0, None),
        ("F0:12:7B:6E:C5:20", None, -90, 0, None),
    ]
    levels = {a: float(base) for a, _, base, _, _ in cast}
    uid = {a: (rng.choice(cards) if had else None) for a, _, _, _, had in cast}
    seq = {a: 0 for a, *_ in cast}
    next_scan = time.time() + 6
    end = time.time() + seconds if seconds > 0 else None
    print("Demo mode: sample data, no Bluetooth scan. Ctrl+C to stop")
    while end is None or time.time() < end:
        if time.time() >= next_scan:           # somebody taps a card on a random board
            a = rng.choice(["AA:BB:CC:00:00:01", "AA:BB:CC:00:00:02", "AA:BB:CC:00:00:03"])
            uid[a] = rng.choice(cards)
            seq[a] += 1
            next_scan = time.time() + rng.uniform(5, 12)
        for address, name, base, skew, had in cast:
            levels[address] += rng.uniform(-2.0, 2.0)
            levels[address] += (base - levels[address]) * 0.15
            mfg = None
            if had is not None:
                # this board's RTC runs `skew` seconds off the PC clock
                now = time.localtime(time.time() + skew)
                status = ST_RFID_OK | ST_RTC_OK | (ST_CARD if uid[address] else 0)
                mfg = make_payload(uid[address], now, status, seq[address])
            registry.update(address, name, int(round(levels[address])), mfg)
        time.sleep(0.4)


async def run_scan(registry: Registry, db_path: str, seconds: float) -> None:
    from bleak import BleakScanner  # imported late so --demo works without it

    db = sqlite3.connect(db_path, check_same_thread=False)
    db.executescript(SCHEMA)
    last = {}

    def on_advert(device, adv):
        name = adv.local_name or device.name
        data = adv.manufacturer_data.get(COMPANY_ID)
        registry.update(device.address, name, adv.rssi, data)
        if data is None or not (name or "").startswith(DEVICE_PREFIX):
            return
        decoded = decode(bytes(data))
        if decoded is None or last.get(device.address) == decoded:
            return
        last[device.address] = decoded
        uid, t, d, status, seq = decoded
        db.execute(
            "INSERT INTO adv(pc_ts, address, rssi, uid, rtc_time, rtc_date, seq, status)"
            " VALUES(?,?,?,?,?,?,?,?)",
            (time.strftime("%Y-%m-%d %H:%M:%S"), device.address, adv.rssi, uid, t, d, seq, status))
        db.commit()
        shown = " | ".join(x for x in (uid, t, d) if x)
        print(f"{name} [{device.address}] {shown or 'no card yet'} | seq {seq} | RSSI {adv.rssi} dBm")

    print(f"Scanning for '{DEVICE_PREFIX}*' (company 0x{COMPANY_ID:04X}) ... Ctrl+C to stop")
    async with BleakScanner(on_advert):
        try:
            if seconds > 0:
                await asyncio.sleep(seconds)
            else:
                while True:
                    await asyncio.sleep(1)
        except asyncio.CancelledError:
            pass
    db.close()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--db", default=DEFAULT_DB,
                        help="SQLite file shared with attcard_gui.exe (default ../attendance.db)")
    parser.add_argument("--seconds", type=float, default=0,
                        help="stop after N seconds (default: run until Ctrl+C)")
    parser.add_argument("--port", type=int, default=8765,
                        help="port of the local web page (default 8765)")
    parser.add_argument("--no-ui", action="store_true",
                        help="do not start the local web page")
    parser.add_argument("--no-browser", action="store_true",
                        help="start the web page but do not open a browser")
    parser.add_argument("--demo", action="store_true",
                        help="show labeled sample data instead of scanning")
    args = parser.parse_args()

    registry = Registry(demo=args.demo)
    if not args.no_ui:
        start_server(registry, args.port, args.db)
        url = f"http://127.0.0.1:{args.port}/"
        print(f"Web page: {url}")
        if not args.no_browser:
            try:
                webbrowser.open(url)
            except Exception:
                pass
    try:
        if args.demo:
            run_demo(registry, args.seconds)
        else:
            try:
                asyncio.run(run_scan(registry, args.db, args.seconds))
            except ImportError:
                registry.error = "Chưa cài bleak. Chạy: pip install bleak"
            except Exception as exc:  # Bluetooth off, adapter missing, permission
                registry.error = ("Không quét được Bluetooth: " + str(exc)
                                  + ". Bật Bluetooth của laptop rồi chạy lại.")
            if registry.error:
                print(registry.error)
                if not args.no_ui:
                    print("Web page stays up to show the error. Ctrl+C to stop")
                    while True:
                        time.sleep(1)
    except KeyboardInterrupt:
        pass
