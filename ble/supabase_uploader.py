"""Send sensor rows to a Supabase table through its REST API (PostgREST), without extra packages.

Used by ble_scan.py: every new board packet becomes one row. Rows are queued and sent in the
background in small batches, so a slow or broken network never slows the Bluetooth scan.

Configuration comes from environment variables (never write the key into a file in the repo):
  SUPABASE_URL    project URL, for example https://abcdxyz.supabase.co
  SUPABASE_KEY    the anon public key (Project Settings > API). Do not use the service_role key.
  SUPABASE_TABLE  table name, default sensor_readings
Without SUPABASE_URL and SUPABASE_KEY nothing is sent.
"""
import json
import os
import threading
import time
import urllib.error
import urllib.request
from collections import deque


class SupabaseUploader:
    def __init__(self, url, key, table="sensor_readings", batch_size=50, flush_seconds=2.0,
                 max_queue=1000, timeout=10.0, max_backoff=30.0):
        self.endpoint = url.rstrip("/") + "/rest/v1/" + table
        self.host = url.rstrip("/").split("//", 1)[-1]
        self.table = table
        self._key = key
        self.batch_size = batch_size
        self.flush_seconds = flush_seconds
        self.max_queue = max_queue
        self.timeout = timeout
        self.max_backoff = max_backoff
        self.sent = 0           # rows accepted by Supabase
        self.dropped = 0        # rows lost: queue full or rejected by the server
        self.last_error = None
        self._queue = deque()
        self._cond = threading.Condition()
        self._stop = False
        self._thread = None

    @classmethod
    def from_env(cls):
        """Return an uploader if SUPABASE_URL and SUPABASE_KEY are set, otherwise None."""
        url = os.environ.get("SUPABASE_URL", "").strip()
        key = os.environ.get("SUPABASE_KEY", "").strip()
        if not url or not key:
            return None
        if not (url.startswith("https://") or url.startswith("http://localhost")
                or url.startswith("http://127.0.0.1")):
            raise ValueError("SUPABASE_URL must start with https://")
        if not key.isascii() or not key.isprintable() or any(c in key for c in " <>\"'"):
            raise ValueError("SUPABASE_KEY is not a valid key (it looks like the example text, not the real "
                             "key: copy the anon or publishable key from Project Settings > API Keys)")
        return cls(url, key, os.environ.get("SUPABASE_TABLE", "sensor_readings").strip()
                   or "sensor_readings")

    # ---- public ------------------------------------------------------------
    def start(self):
        self._thread = threading.Thread(target=self._run, name="supabase-uploader", daemon=True)
        self._thread.start()

    def add(self, row):
        """Queue one row (dict). Never blocks. The oldest row is dropped if the queue is full."""
        with self._cond:
            if len(self._queue) >= self.max_queue:
                self._queue.popleft()
                self.dropped += 1
            self._queue.append(row)
            if len(self._queue) >= self.batch_size:
                self._cond.notify()

    def stop(self, flush_seconds=5.0):
        """Try to send what is left (for up to flush_seconds) and end the thread."""
        deadline = time.time() + flush_seconds
        while time.time() < deadline:
            with self._cond:
                if not self._queue:
                    break
                self._cond.notify()
            time.sleep(0.1)
        with self._cond:
            self._stop = True
            self._cond.notify()
        if self._thread:
            self._thread.join(timeout=2.0)

    def pending(self):
        with self._cond:
            return len(self._queue)

    # ---- worker ------------------------------------------------------------
    def _take_batch(self):
        with self._cond:
            if not self._queue and not self._stop:
                self._cond.wait(self.flush_seconds)
            if len(self._queue) < self.batch_size and not self._stop:
                self._cond.wait(self.flush_seconds)          # let a few more rows join the batch
            batch = []
            while self._queue and len(batch) < self.batch_size:
                batch.append(self._queue.popleft())
            return batch

    def _requeue_front(self, batch):
        with self._cond:
            for row in reversed(batch):
                if len(self._queue) >= self.max_queue:
                    self.dropped += 1
                else:
                    self._queue.appendleft(row)

    def _post(self, batch):
        """Return None on success, or (retry, message)."""
        req = urllib.request.Request(
            self.endpoint, json.dumps(batch).encode("utf-8"), method="POST",
            headers={"apikey": self._key, "Authorization": "Bearer " + self._key,
                     "Content-Type": "application/json", "Prefer": "return=minimal"})
        try:
            with urllib.request.urlopen(req, timeout=self.timeout):
                return None
        except urllib.error.HTTPError as exc:
            body = exc.read(300).decode("utf-8", "replace")
            retry = exc.code >= 500 or exc.code in (408, 429)
            return retry, f"HTTP {exc.code}: {body}"
        except (urllib.error.URLError, OSError) as exc:
            return True, f"network: {exc}"
        except Exception as exc:          # for example a key that cannot be sent as an HTTP header
            return False, f"cannot send: {type(exc).__name__}: {exc}"

    def _run(self):
        backoff = 1.0
        while True:
            batch = self._take_batch()
            if not batch:
                if self._stop:
                    return
                continue
            result = self._post(batch)
            if result is None:
                self.sent += len(batch)
                self.last_error = None
                backoff = 1.0
                continue
            retry, message = result
            self.last_error = message
            if retry and not self._stop:
                print(f"Supabase: {message}; retrying in {backoff:.0f} s ({self.pending() + len(batch)} rows waiting)")
                self._requeue_front(batch)
                time.sleep(backoff)
                backoff = min(backoff * 2, self.max_backoff)
            else:
                self.dropped += len(batch)
                print(f"Supabase rejected {len(batch)} rows: {message}")
                backoff = 1.0
