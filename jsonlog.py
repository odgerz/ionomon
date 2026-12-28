"""jsonlog.py - optional --log-json event log (one compact JSON object per line).

Each confirmed event becomes one line, e.g.
  {"ts":"2026-12-28T10:14:08Z","type":"strike","dist_km":12,"count":4,"rssi_db":-60,"close":true}

Rotation (keeps the file from growing forever):
  * daily: at UTC midnight the file is renamed to <path>.YYYY-MM-DD (the UTC day
    it holds), and the newest KEEP_DAYS rotated files are kept.
  * size:  if the file passes MAX_BYTES it is rotated right away to
    <path>.YYYY-MM-DD.HHMMSS (UTC), and old rotated files are trimmed too.
A write error (disk full, permissions) is reported once and never stops the console.
"""

import calendar
import glob
import json
import math
import os
import sys
import time

KEEP_DAYS = 7                  # rotated files to keep
MAX_BYTES = 5 * 1024 * 1024    # rotate early past 5 MiB


def iso_utc(t):
    return time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(t))


def utc_day(t):
    return time.strftime("%Y-%m-%d", time.gmtime(t))


def _null_nonfinite(v):
    """Copy v with every NaN / +-Infinity number replaced by None."""
    if isinstance(v, float):
        return v if math.isfinite(v) else None
    if isinstance(v, dict):
        return dict((k, _null_nonfinite(x)) for k, x in v.items())
    if isinstance(v, (list, tuple)):
        return [_null_nonfinite(x) for x in v]
    return v


class JsonLogger:
    def __init__(self, path, keep=KEEP_DAYS, max_bytes=MAX_BYTES, clock=time.time, err=None):
        self.path = path
        self.keep = keep
        self.max_bytes = max_bytes
        self.clock = clock
        self.err = err if err is not None else sys.stderr
        self.failed = False
        self.written = 0
        self._check_startup()

    # ---- rotation helpers ----
    def _rotated(self):
        """Rotated files, oldest first, in true chronological order.

        Names are <path>.YYYY-MM-DD (the whole UTC day, written at midnight),
        <path>.YYYY-MM-DD.HHMMSS (a size rotation during that day), each with an
        optional collision suffix .N.  Plain filename order is wrong twice: the
        daily file sorts before that day's size rotations although it is newer,
        and ".10" sorts before ".2".  So sort on a parsed key instead.
        """
        files = glob.glob(glob.escape(self.path) + ".[0-9][0-9][0-9][0-9]-[0-9][0-9]-[0-9][0-9]*")
        return sorted(files, key=lambda p: self._order_key(p))

    def _order_key(self, p):
        rest = p[len(self.path) + 1:]
        parts = rest.split(".")
        day = parts[0]
        tod = "999999"          # daily file: end of its UTC day, after every size rotation
        coll = 0
        extra = parts[1:]
        if extra and len(extra[0]) == 6 and extra[0].isdigit():
            tod = extra[0]
            extra = extra[1:]
        if extra and extra[0].isdigit():
            coll = int(extra[0])
        return (day, tod, coll, rest)

    def _trim(self):
        old = self._rotated()
        for p in old[:max(0, len(old) - self.keep)]:
            try:
                os.remove(p)
            except OSError:
                pass

    def _rotate_to(self, suffix):
        target = "%s.%s" % (self.path, suffix)
        n = 1
        while os.path.exists(target):
            target = "%s.%s.%d" % (self.path, suffix, n)
            n += 1
        os.replace(self.path, target)
        self._trim()

    def _check_startup(self):
        """If the log was left over from an earlier UTC day, rotate it now."""
        try:
            st = os.stat(self.path)
        except OSError:
            return
        if st.st_size == 0:
            return
        try:
            with open(self.path, "rb") as f:
                first = f.readline().decode("utf-8", "replace")
            ts = json.loads(first).get("ts", "")
            day = ts[:10] if len(ts) >= 10 else utc_day(st.st_mtime)
        except (OSError, ValueError, AttributeError):
            day = utc_day(st.st_mtime)
        if day != utc_day(self.clock()):
            try:
                self._rotate_to(day)
            except OSError as e:
                self._fail(e)

    def _last_day(self):
        """UTC day of the newest record in the current file."""
        try:
            with open(self.path, "rb") as f:
                f.seek(0, os.SEEK_END)
                size = f.tell()
                f.seek(max(0, size - 4096))
                lines = f.read().decode("utf-8", "replace").strip().splitlines()
            for line in reversed(lines):
                try:
                    ts = json.loads(line).get("ts", "")
                    if len(ts) >= 10:
                        return ts[:10]
                except (ValueError, AttributeError):
                    continue
        except OSError:
            pass
        return None

    def _fail(self, e):
        if not self.failed:
            self.failed = True
            try:
                self.err.write("ionomon: --log-json %s: %s\n" % (self.path, e))
            except Exception:
                pass

    def write(self, kind, t, fields):
        """Append one event.  t is the event time (unix seconds)."""
        rec = {"ts": iso_utc(t), "type": kind}
        rec.update(fields)
        try:
            line = json.dumps(rec, separators=(",", ":"), ensure_ascii=False, allow_nan=False) + "\n"
        except ValueError:
            # NaN / Infinity are not valid JSON: write them as null instead.
            line = json.dumps(_null_nonfinite(rec), separators=(",", ":"),
                              ensure_ascii=False, allow_nan=False) + "\n"
        now = self.clock()
        try:
            if os.path.exists(self.path) and os.path.getsize(self.path) > 0:
                day = self._last_day()
                today = utc_day(now)
                if day is not None and day != today:
                    self._rotate_to(day)
                elif os.path.getsize(self.path) + len(line) > self.max_bytes:
                    self._rotate_to(time.strftime("%Y-%m-%d.%H%M%S", time.gmtime(now)))
            with open(self.path, "a", encoding="utf-8") as f:
                f.write(line)
            self.written += 1
            self.failed = False
        except OSError as e:
            self._fail(e)
