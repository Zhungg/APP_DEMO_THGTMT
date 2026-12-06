"""BLE scanner for the sensor board (DHT11 temperature and humidity + TinyRTC): decode its advertising data and show it.

Needs a laptop with Bluetooth and `pip install bleak` (not needed for --demo).
Usage: python ble_scan.py [--db ../sensor.db] [--seconds N] [--port 8765]
                          [--no-ui] [--no-browser] [--demo]

Advertising packet (firmware custom_adv.h): complete local name "ATT-01" plus
manufacturer data with company ID 0x02FF. The 12 data bytes are, all BCD:
  temp x10 (2 bytes), humidity x10 (2 bytes), hour, minute, second, day, month, year, status, seq
Example: 27.3 C is `02 73`, 60.5 % is `06 05`. A field that is not available
(sensor error, item not selected, RTC error) is 0xFF.
status bits: 1 = DHT11 read OK, 2 = RTC readable, 8 = DHT11 failed, value is stale.
Optional: set SUPABASE_URL and SUPABASE_KEY (see supabase_uploader.py) and every new packet is also
sent to a Supabase table; --no-upload turns that off.
Every packet with new content is stored in the `adv` table of the SQLite file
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
from datetime import datetime
from collections import deque
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

DEVICE_PREFIX = "ATT"
COMPANY_ID = 0x02FF
PAYLOAD_LEN = 12
INVALID = 0xFF
ST_DHT_OK, ST_RTC_OK, ST_STALE = 0x01, 0x02, 0x08
HERE = os.path.dirname(os.path.abspath(__file__))
UI_DIR = os.path.join(HERE, "ui")
DEFAULT_DB = os.path.join(HERE, "..", "sensor.db")
HISTORY_SECONDS = 300
RATE_WINDOW = 5.0

SCHEMA = """
CREATE TABLE IF NOT EXISTS adv (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  pc_ts TEXT NOT NULL, address TEXT, rssi INTEGER, temp_x10 INTEGER, hum_x10 INTEGER,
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


def bcd4(hi, lo):
    """Two BCD bytes -> int 0..9999, or None."""
    a, b = bcd(hi), bcd(lo)
    return None if a is None or b is None else a * 100 + b


def decode_fields(payload: bytes):
    """Return a dict of decoded fields (None for missing ones) or None."""
    if len(payload) < PAYLOAD_LEN:
        return None
    temp = bcd4(payload[0], payload[1])
    hum = bcd4(payload[2], payload[3])
    t = [bcd(x) for x in payload[4:7]]
    d = [bcd(x) for x in payload[7:10]]
    ok_t = None not in t
    ok_d = None not in d
    status = payload[10]
    return {"temp": None if temp is None else temp / 10,
            "hum": None if hum is None else hum / 10,
            "hour": t[0] if ok_t else None, "minute": t[1] if ok_t else None,
            "second": t[2] if ok_t else None,
            "day": d[0] if ok_d else None, "month": d[1] if ok_d else None,
            "year": d[2] if ok_d else None,
            "status": status, "dht_ok": bool(status & ST_DHT_OK),
            "rtc_ok": bool(status & ST_RTC_OK), "stale": bool(status & ST_STALE),
            "seq": payload[11]}


def decode(payload: bytes):
    """Return (temp_x10, hum_x10, time_text, date_text, status, seq); None when not a board packet."""
    f = decode_fields(payload)
    if f is None:
        return None
    time_text = date_text = None
    if f["hour"] is not None:
        time_text = f"{f['hour']:02d}:{f['minute']:02d}:{f['second']:02d}"
    if f["day"] is not None:
        date_text = f"{f['day']:02d}/{f['month']:02d}/20{f['year']:02d}"
    t10 = None if f["temp"] is None else int(round(f["temp"] * 10))
    h10 = None if f["hum"] is None else int(round(f["hum"] * 10))
    return t10, h10, time_text, date_text, f["status"], f["seq"]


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
                     "offsets": deque(maxlen=2000), "log": deque(maxlen=40),
                     "temps": deque(maxlen=2000), "hums": deque(maxlen=2000)}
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
                    if fields["temp"] is not None:
                        d["temps"].append((now, fields["temp"]))
                    if fields["hum"] is not None:
                        d["hums"].append((now, fields["hum"]))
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
                    "temp_history": [[round(t - now, 1), v] for t, v in d["temps"]
                                     if now - t <= HISTORY_SECONDS],
                    "hum_history": [[round(t - now, 1), v] for t, v in d["hums"]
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
    out = {"total": 0, "devices": 0, "first": None, "last": None,
           "temp": None, "hum": None, "recent": [],
           "by_hour": [{"temp": None, "hum": None} for _ in range(24)], "by_device": []}
    if not os.path.isfile(db_path):
        return out
    try:
        con = sqlite3.connect(pathlib.Path(db_path).resolve().as_uri() + "?mode=ro", uri=True)
        try:
            row = con.execute("SELECT COUNT(*), COUNT(DISTINCT address), MIN(pc_ts), MAX(pc_ts) FROM adv").fetchone()
            out.update(total=row[0], devices=row[1], first=row[2], last=row[3])
            for key, col in (("temp", "temp_x10"), ("hum", "hum_x10")):
                lo, avg, hi = con.execute(
                    f"SELECT MIN({col}), AVG({col}), MAX({col}) FROM adv WHERE {col} IS NOT NULL").fetchone()
                if lo is not None:
                    out[key] = {"min": lo / 10, "avg": round(avg / 10, 1), "max": hi / 10}
            out["recent"] = [{"t": t, "temp": None if a is None else a / 10, "hum": None if b is None else b / 10}
                             for t, a, b in reversed(con.execute(
                "SELECT pc_ts, temp_x10, hum_x10 FROM adv WHERE address = ("
                " SELECT address FROM adv ORDER BY id DESC LIMIT 1) ORDER BY id DESC LIMIT 120").fetchall())]
            for h, a, b in con.execute("SELECT CAST(strftime('%H', pc_ts) AS INTEGER), AVG(temp_x10), AVG(hum_x10)"
                                       " FROM adv GROUP BY 1"):
                if h is not None and 0 <= h < 24:
                    out["by_hour"][h] = {"temp": None if a is None else round(a / 10, 1),
                                         "hum": None if b is None else round(b / 10, 1)}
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


def bcd4_bytes(v):
    return [to_bcd(v // 100), to_bcd(v % 100)]


def make_payload(temp_x10, hum_x10, now_struct, status, seq):
    """Build the 12 data bytes exactly like firmware custom_adv.c."""
    data = []
    data += bcd4_bytes(temp_x10) if temp_x10 is not None else [INVALID] * 2
    data += bcd4_bytes(hum_x10) if hum_x10 is not None else [INVALID] * 2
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
    # address, name, base rssi, rtc skew (s), base temp x10, base humidity x10
    cast = [
        ("AA:BB:CC:00:00:01", "ATT-01", -52, 0, 273, 605),
        ("AA:BB:CC:00:00:02", "ATT-01", -67, 7, 291, 548),
        ("AA:BB:CC:00:00:03", "ATT-01", -81, -3, 255, 702),
        ("5C:E8:11:3A:90:4D", "Mi Smart Band 6", -74, 0, None, None),
        ("F0:12:7B:6E:C5:20", None, -90, 0, None, None),
    ]
    levels = {a: float(base) for a, _, base, *_ in cast}
    temp = {a: t for a, _, _, _, t, _ in cast}
    hum = {a: h for a, _, _, _, _, h in cast}
    seq = {a: 0 for a, *_ in cast}
    next_sample = {a: 0.0 for a, *_ in cast}
    end = time.time() + seconds if seconds > 0 else None
    print("Demo mode: sample data, no Bluetooth scan. Ctrl+C to stop")
    while end is None or time.time() < end:
        for address, name, base, skew, t0, h0 in cast:
            levels[address] += rng.uniform(-2.0, 2.0)
            levels[address] += (base - levels[address]) * 0.15
            mfg = None
            if t0 is not None:
                if time.time() >= next_sample[address]:       # board takes a new sample
                    temp[address] = min(400, max(150, temp[address] + rng.randint(-2, 2)))
                    hum[address] = min(950, max(200, hum[address] + rng.randint(-3, 3)))
                    seq[address] += 1
                    next_sample[address] = time.time() + 2
                # this board's RTC runs `skew` seconds off the PC clock
                now = time.localtime(time.time() + skew)
                mfg = make_payload(temp[address], hum[address], now, ST_DHT_OK | ST_RTC_OK, seq[address])
            registry.update(address, name, int(round(levels[address])), mfg)
        time.sleep(0.4)


def supabase_row(name, rssi, decoded):
    """One Supabase row (columns of the sensor_readings table) for a decoded board packet."""
    t10, h10, time_text, date_text, status, seq = decoded
    return {"device": name or "ATT",
            "measured_at": datetime.now().astimezone().isoformat(timespec="seconds"),
            "rtc_time": time_text, "rtc_date": date_text,
            "temp_c": None if t10 is None else t10 / 10,
            "hum_pct": None if h10 is None else h10 / 10,
            "rssi": rssi, "seq": seq, "status": status}


async def run_scan(registry: Registry, db_path: str, seconds: float, uploader=None) -> None:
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
        t10, h10, t, d, status, seq = decoded
        db.execute(
            "INSERT INTO adv(pc_ts, address, rssi, temp_x10, hum_x10, rtc_time, rtc_date, seq, status)"
            " VALUES(?,?,?,?,?,?,?,?,?)",
            (time.strftime("%Y-%m-%d %H:%M:%S"), device.address, adv.rssi, t10, h10, t, d, seq, status))
        db.commit()
        if uploader is not None:
            uploader.add(supabase_row(name, adv.rssi, decoded))
        shown = " | ".join(x for x in (None if t10 is None else f"{t10 / 10:.1f} C",
                                       None if h10 is None else f"{h10 / 10:.1f} %", t, d) if x)
        print(f"{name} [{device.address}] {shown or 'no data'} | seq {seq} | RSSI {adv.rssi} dBm")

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
                        help="SQLite file shared with attcard_gui.exe (default ../sensor.db)")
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
    parser.add_argument("--no-upload", action="store_true",
                        help="do not send to Supabase even if SUPABASE_URL and SUPABASE_KEY are set")
    args = parser.parse_args()

    uploader = None
    if args.demo:
        if os.environ.get("SUPABASE_URL"):
            print("Supabase: not used in --demo (sample data is never uploaded)")
    elif not args.no_upload:
        from supabase_uploader import SupabaseUploader
        try:
            uploader = SupabaseUploader.from_env()
        except ValueError as exc:
            print("Supabase: " + str(exc) + ". Upload is off.")
        if uploader is None:
            print("Supabase: off (set SUPABASE_URL and SUPABASE_KEY to send data)")
        else:
            uploader.start()
            print(f"Supabase: sending new packets to table '{uploader.table}' at {uploader.host}")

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
                asyncio.run(run_scan(registry, args.db, args.seconds, uploader))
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
    if uploader is not None:
        uploader.stop()
        print(f"Supabase: sent {uploader.sent} rows, dropped {uploader.dropped}")
