"""Tests for supabase_uploader.py and its use in ble_scan.py, against a fake Supabase on localhost.

Run:  python3 ble/test_supabase_uploader.py
No network, no Bluetooth and no real key needed.
"""
import asyncio
import json
import os
import sqlite3
import sys
import tempfile
import threading
import time
import types
import unittest
from http.server import BaseHTTPRequestHandler, HTTPServer

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import ble_scan  # noqa: E402
from supabase_uploader import SupabaseUploader  # noqa: E402

SECRET = "test-secret-key-123"


class FakeSupabase:
    """Records every request; `script` is a list of status codes to answer with (then 201)."""

    def __init__(self):
        self.requests = []
        self.script = []
        outer = self

        class Handler(BaseHTTPRequestHandler):
            def log_message(self, *a):
                pass

            def do_POST(self):
                body = self.rfile.read(int(self.headers.get("Content-Length", 0)))
                # HTTP header names are case-insensitive (urllib sends "Apikey"), so compare in lower case
                outer.requests.append({"path": self.path,
                                       "headers": {k.lower(): v for k, v in self.headers.items()},
                                       "body": json.loads(body)})
                code = outer.script.pop(0) if outer.script else 201
                self.send_response(code)
                self.end_headers()
                if code >= 400:
                    self.wfile.write(b'{"message":"fake error"}')

        self.server = HTTPServer(("127.0.0.1", 0), Handler)
        self.url = "http://127.0.0.1:%d" % self.server.server_address[1]
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

    def close(self):
        self.server.shutdown()

    def rows(self):
        return [r for req in self.requests for r in req["body"]]


def wait_for(cond, seconds=8.0):
    end = time.time() + seconds
    while time.time() < end:
        if cond():
            return True
        time.sleep(0.05)
    return False


def make_uploader(fake, **kw):
    kw.setdefault("flush_seconds", 0.15)
    kw.setdefault("max_backoff", 0.3)
    return SupabaseUploader(fake.url, SECRET, "sensor_readings", **kw)


class UploaderTests(unittest.TestCase):
    def setUp(self):
        self.fake = FakeSupabase()

    def tearDown(self):
        self.fake.close()

    def test_request_format(self):
        up = make_uploader(self.fake)
        up.start()
        up.add({"device": "ATT-01", "temp_c": 27.3, "hum_pct": 60.5, "seq": 1})
        self.assertTrue(wait_for(lambda: self.fake.requests))
        up.stop()
        req = self.fake.requests[0]
        self.assertEqual(req["path"], "/rest/v1/sensor_readings")
        self.assertEqual(req["headers"]["apikey"], SECRET)
        self.assertEqual(req["headers"]["authorization"], "Bearer " + SECRET)
        self.assertEqual(req["headers"]["content-type"], "application/json")
        self.assertEqual(req["headers"]["prefer"], "return=minimal")
        self.assertEqual(req["body"], [{"device": "ATT-01", "temp_c": 27.3, "hum_pct": 60.5, "seq": 1}])
        self.assertEqual(up.sent, 1)

    def test_rows_are_batched(self):
        up = make_uploader(self.fake, batch_size=10, flush_seconds=0.5)
        for i in range(25):
            up.add({"seq": i})
        up.start()
        up.stop()
        self.assertEqual(sorted(r["seq"] for r in self.fake.rows()), list(range(25)))
        self.assertLessEqual(max(len(r["body"]) for r in self.fake.requests), 10)
        self.assertLessEqual(len(self.fake.requests), 4)
        self.assertEqual(up.sent, 25)

    def test_server_error_is_retried_without_losing_rows(self):
        self.fake.script = [500, 503]
        up = make_uploader(self.fake)
        up.start()
        up.add({"seq": 1})
        up.add({"seq": 2})
        self.assertTrue(wait_for(lambda: up.sent == 2))
        up.stop()
        self.assertEqual(up.dropped, 0)
        self.assertEqual(sorted(r["seq"] for r in self.fake.requests[-1]["body"]), [1, 2])
        self.assertGreaterEqual(len(self.fake.requests), 3)

    def test_rejected_rows_are_dropped_not_retried_forever(self):
        self.fake.script = [400]
        up = make_uploader(self.fake)
        up.start()
        up.add({"seq": 1})
        self.assertTrue(wait_for(lambda: up.dropped == 1))
        up.add({"seq": 2})                       # the next row still goes through
        self.assertTrue(wait_for(lambda: up.sent == 1))
        up.stop()
        self.assertEqual(len(self.fake.requests), 2)
        self.assertIn("HTTP 400", up.last_error or "HTTP 400")

    def test_queue_never_grows_past_limit(self):
        up = make_uploader(self.fake, max_queue=5)
        for i in range(8):                        # thread not started: nothing is sent
            up.add({"seq": i})
        self.assertEqual(up.pending(), 5)
        self.assertEqual(up.dropped, 3)
        self.assertEqual(sorted(r["seq"] for r in up._queue), [3, 4, 5, 6, 7])   # newest kept

    def test_unreachable_server_does_not_block_add(self):
        self.fake.close()
        up = SupabaseUploader("http://127.0.0.1:1", SECRET, timeout=0.3, flush_seconds=0.1, max_backoff=0.2)
        up.start()
        t0 = time.time()
        for i in range(50):
            up.add({"seq": i})
        self.assertLess(time.time() - t0, 0.5)
        self.assertTrue(wait_for(lambda: up.last_error is not None))
        self.assertGreater(up.pending(), 0)
        self.fake = FakeSupabase()                # for tearDown

    def test_unsendable_key_does_not_kill_the_worker(self):
        up = SupabaseUploader(self.fake.url, "hoặc", flush_seconds=0.1, max_backoff=0.2)   # "ặ" is not latin-1: cannot be an HTTP header; bypasses from_env
        up.start()
        up.add({"seq": 1})
        self.assertTrue(wait_for(lambda: up.dropped == 1))
        self.assertIn("cannot send", up.last_error)
        self.assertTrue(up._thread.is_alive())
        up._key = SECRET                                         # fixed: the same worker keeps going
        up.add({"seq": 2})
        self.assertTrue(wait_for(lambda: up.sent == 1))
        up.stop()

    def test_key_is_not_printed(self):
        import io
        import contextlib
        self.fake.script = [500, 400]
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            up = make_uploader(self.fake)
            up.start()
            up.add({"seq": 1})
            wait_for(lambda: up.dropped == 1)
            up.stop()
        self.assertNotIn(SECRET, buf.getvalue())
        self.assertNotIn(SECRET, up.last_error or "")


class EnvTests(unittest.TestCase):
    def setUp(self):
        self.saved = {k: os.environ.pop(k, None) for k in ("SUPABASE_URL", "SUPABASE_KEY", "SUPABASE_TABLE")}

    def tearDown(self):
        for k, v in self.saved.items():
            if v is None:
                os.environ.pop(k, None)
            else:
                os.environ[k] = v

    def test_off_without_variables(self):
        self.assertIsNone(SupabaseUploader.from_env())
        os.environ["SUPABASE_URL"] = "https://x.supabase.co"
        self.assertIsNone(SupabaseUploader.from_env())          # key missing

    def test_on_with_variables(self):
        os.environ["SUPABASE_URL"] = "https://abc.supabase.co/"
        os.environ["SUPABASE_KEY"] = SECRET
        up = SupabaseUploader.from_env()
        self.assertEqual(up.endpoint, "https://abc.supabase.co/rest/v1/sensor_readings")
        self.assertEqual(up.host, "abc.supabase.co")
        os.environ["SUPABASE_TABLE"] = "my_table"
        self.assertTrue(SupabaseUploader.from_env().endpoint.endswith("/rest/v1/my_table"))

    def test_placeholder_or_bad_key_is_refused(self):
        os.environ["SUPABASE_URL"] = "https://abc.supabase.co"
        for bad in ("<khóa publishable hoặc anon>", "<anon key>", "key with space", 'abc"def', "khóa"):
            os.environ["SUPABASE_KEY"] = bad
            with self.assertRaises(ValueError, msg=bad):
                SupabaseUploader.from_env()
        os.environ["SUPABASE_KEY"] = "eyJhbGciOi.payload_part-1.sig"          # normal key shapes are accepted
        self.assertIsNotNone(SupabaseUploader.from_env())
        os.environ["SUPABASE_KEY"] = "sb_publishable_AbC123-xyz"
        self.assertIsNotNone(SupabaseUploader.from_env())

    def test_plain_http_to_internet_is_refused(self):
        os.environ["SUPABASE_URL"] = "http://abc.supabase.co"
        os.environ["SUPABASE_KEY"] = SECRET
        with self.assertRaises(ValueError):
            SupabaseUploader.from_env()


def board_payload(temp_x10, hum_x10, hh, mm, ss, dd, mo, yy, status, seq):
    return ble_scan.make_payload(temp_x10, hum_x10, types.SimpleNamespace(
        tm_hour=hh, tm_min=mm, tm_sec=ss, tm_mday=dd, tm_mon=mo, tm_year=2000 + yy), status, seq)


class ScanFlowTests(unittest.TestCase):
    """ble_scan.run_scan with a fake Bluetooth scanner: packet -> SQLite and -> Supabase."""

    def test_row_matches_table_columns(self):
        row = ble_scan.supabase_row("ATT-01", -60, (273, 605, "09:30:15", "05/12/2026", 3, 7))
        self.assertEqual(sorted(row), sorted(["device", "measured_at", "rtc_time", "rtc_date",
                                              "temp_c", "hum_pct", "rssi", "seq", "status"]))
        self.assertEqual((row["temp_c"], row["hum_pct"], row["rssi"], row["seq"], row["status"]),
                         (27.3, 60.5, -60, 7, 3))
        self.assertRegex(row["measured_at"], r"^\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d[+-]\d\d:\d\d$")
        bad = ble_scan.supabase_row("ATT-01", -60, (None, None, None, None, 0, 1))
        self.assertIsNone(bad["temp_c"])
        self.assertIsNone(bad["hum_pct"])
        self.assertIsNone(bad["rtc_time"])

    def test_scan_sends_new_packets_only(self):
        fake = FakeSupabase()
        packets = [board_payload(273, 605, 9, 30, 15, 5, 12, 26, 3, 1),
                   board_payload(273, 605, 9, 30, 15, 5, 12, 26, 3, 1),      # identical: not stored again
                   board_payload(274, 604, 9, 30, 17, 5, 12, 26, 3, 2),
                   # DHT11 and RTC both failed: every data field is 0xFF
                   bytes([0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 3])]

        class FakeScanner:
            def __init__(self, cb):
                self.cb = cb

            async def __aenter__(self):
                adv = types.SimpleNamespace
                for p in packets:
                    self.cb(adv(address="AA:BB:CC:00:00:01", name="ATT-01"),
                            adv(local_name="ATT-01", rssi=-61, manufacturer_data={0x02FF: p}))
                    # a device that is not a board must be ignored by the upload
                self.cb(adv(address="11:22:33:44:55:66", name="Other"),
                        adv(local_name="Other", rssi=-70, manufacturer_data={0x004C: b"\x01\x02"}))
                return self

            async def __aexit__(self, *a):
                return False

        fake_bleak = types.ModuleType("bleak")
        fake_bleak.BleakScanner = FakeScanner
        sys.modules["bleak"] = fake_bleak
        try:
            with tempfile.TemporaryDirectory() as tmp:
                db_path = os.path.join(tmp, "t.db")
                up = make_uploader(fake)
                up.start()
                asyncio.run(ble_scan.run_scan(ble_scan.Registry(demo=False), db_path, 0.2, up))
                up.stop()
                stored = sqlite3.connect(db_path).execute("SELECT COUNT(*) FROM adv").fetchone()[0]
        finally:
            del sys.modules["bleak"]
            rows = fake.rows()
            fake.close()
        self.assertEqual(stored, 3)                       # duplicate not stored
        self.assertEqual([r["seq"] for r in rows], [1, 2, 3])          # same rows as SQLite got
        self.assertEqual(rows[0]["temp_c"], 27.3)
        self.assertEqual(rows[0]["rtc_time"], "09:30:15")
        self.assertEqual(rows[0]["rtc_date"], "05/12/2026")
        self.assertIsNone(rows[2]["temp_c"])              # sensor error (0xFF) becomes null, not 0
        self.assertIsNone(rows[2]["hum_pct"])
        self.assertIsNone(rows[2]["rtc_time"])
        self.assertTrue(all(r["device"] == "ATT-01" and r["rssi"] == -61 for r in rows))

    def test_scan_without_uploader_works_as_before(self):
        class FakeScanner:
            def __init__(self, cb):
                self.cb = cb

            async def __aenter__(self):
                adv = types.SimpleNamespace
                self.cb(adv(address="AA:BB:CC:00:00:01", name="ATT-01"),
                        adv(local_name="ATT-01", rssi=-61,
                            manufacturer_data={0x02FF: board_payload(273, 605, 9, 30, 15, 5, 12, 26, 3, 1)}))
                return self

            async def __aexit__(self, *a):
                return False

        fake_bleak = types.ModuleType("bleak")
        fake_bleak.BleakScanner = FakeScanner
        sys.modules["bleak"] = fake_bleak
        try:
            with tempfile.TemporaryDirectory() as tmp:
                db_path = os.path.join(tmp, "t.db")
                asyncio.run(ble_scan.run_scan(ble_scan.Registry(demo=False), db_path, 0.1))
                self.assertEqual(sqlite3.connect(db_path).execute("SELECT COUNT(*) FROM adv").fetchone()[0], 1)
        finally:
            del sys.modules["bleak"]


if __name__ == "__main__":
    unittest.main(verbosity=2)
