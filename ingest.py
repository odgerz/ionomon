"""ingest.py - JSON line parsing, timestamps, and non-blocking tailing.

Reads rtl_433 WH57 JSON lines and the generic ionomon event JSONL format from
regular files, FIFOs or stdin, plus WH57 snapshot files (re-read when changed).
Python's own json module does the parsing.
"""

import calendar
import json
import os
import select
import stat
import time

from physics import (TAG_SYS, SEV_NORMAL, beacon_index, log, meteor_ping, meteor_power,
                     set_goes, set_kp, sferics_sample, vlf_sample, wh57_report, c_long, finite)


def _flatten(obj, out):
    """Collect keys of nested objects; the outermost (first seen) key wins,
    which matches how the C parser scanned left to right."""
    if isinstance(obj, dict):
        for k, v in obj.items():
            if k not in out:
                out[k] = v
        for v in obj.values():
            _flatten(v, out)
    elif isinstance(obj, list):
        for v in obj:
            _flatten(v, out)
    return out


def parse_line(line):
    """Parse one JSON object line into a flat dict, or None if invalid."""
    try:
        obj = json.loads(line)
    except (ValueError, RecursionError):
        return None
    if not isinstance(obj, dict):
        return None
    return _flatten(obj, {})


def _num(d, key):
    """Numeric field (numbers, numeric strings, booleans). Returns None if absent/bad."""
    if d is None or key not in d:
        return None
    v = d[key]
    if isinstance(v, bool):
        return 1.0 if v else 0.0
    if isinstance(v, (int, float)):
        return float(v) if finite(v) else None
    if isinstance(v, str):
        if v == "true":
            return 1.0
        if v == "false":
            return 0.0
        try:
            f = float(v)
        except ValueError:
            return None
        return f if finite(f) else None
    return None


def _str(d, key):
    """Field as text (strings as-is, numbers formatted), or None."""
    if d is None or key not in d:
        return None
    v = d[key]
    if isinstance(v, str):
        return v
    if isinstance(v, bool):
        return "true" if v else "false"
    if isinstance(v, (int, float)):
        return repr(v) if isinstance(v, float) else str(v)
    return None


def _is_digits(s):
    return len(s) > 0 and all("0" <= c <= "9" for c in s)


def parse_time(s, fallback):
    """Accepts epoch seconds, "YYYY-MM-DD HH:MM:SS", "YYYY-MM-DDTHH:MM:SS" with
    optional Z/offset.  rtl_433 default timestamps are local time; "Z" or an
    explicit offset is honoured."""
    if not s:
        return fallback
    if s[0].isdigit() and 9 <= len(s) <= 11 and "-" not in s:
        try:
            return int(s)
        except ValueError:
            pass
    # sscanf "%d-%d-%d%c%d:%d:%lf"
    try:
        date, rest = s[:10], s[10:]
        parts = date.split("-")
        if len(parts) != 3 or len(s) < 19:
            return fallback
        Y, Mo, D = (int(p) for p in parts)
        sep = s[10]
        if sep.isspace() and sep != " ":
            pass
        hh, mm = s[11:13], s[14:16]
        if s[13] != ":" or not s[11:13].isdigit() or not s[14:16].isdigit():
            return fallback
        h, mi = int(hh), int(mm)
        # seconds: read a float prefix
        tail = s[17:]
        i = 0
        if i < len(tail) and tail[i] in "+-":
            i += 1
        j = i
        while j < len(tail) and tail[j].isdigit():
            j += 1
        if j < len(tail) and tail[j] == ".":
            j += 1
            while j < len(tail) and tail[j].isdigit():
                j += 1
        if j == i or not any(ch.isdigit() for ch in tail[i:j]):
            return fallback
        sec = float(tail[i:j])
    except (ValueError, IndexError):
        return fallback
    if Y < 1970 or not (1 <= Mo <= 12) or not (1 <= D <= 31) or not (0 <= h <= 23) or not (0 <= mi <= 59):
        return fallback
    tm = (Y, Mo, D, h, mi, int(sec), 0, 0, -1)
    tz = ""
    for ch in s[19:]:
        if ch in "Z+-":
            tz = ch + s[19:][s[19:].index(ch) + 1:]
            break
    if tz.startswith("Z"):
        return calendar.timegm(tm[:8] + (0,))
    if tz[:1] in ("+", "-"):
        digits = tz[1:]
        oh = om = None
        if len(digits) >= 2 and digits[:2].isdigit():
            oh = int(digits[:2])
            rest2 = digits[2:]
            if rest2.startswith(":"):
                rest2 = rest2[1:]
            if len(rest2) >= 2 and rest2[:2].isdigit():
                om = int(rest2[:2])
            else:
                om = 0
        if oh is not None:
            off = oh * 3600 + om * 60
            if tz[0] == "-":
                off = -off
            return calendar.timegm(tm[:8] + (0,)) - off
    try:
        return int(time.mktime(tm))
    except (OverflowError, ValueError):
        return fallback


def line_time(d, now):
    for key in ("time", "t"):
        v = _str(d, key)
        if v is not None:
            t = parse_time(v, 0)
            if t > 0:
                return t
    return now


def wh57_model(m):
    return m is not None and "WH57" in m


def _wh57_fields(d):
    cv = _num(d, "strike_count")
    have_count = cv is not None
    count = c_long(cv) if have_count else 0
    dv = _num(d, "strike_distance")
    if dv is None:
        dv = _num(d, "distance_km")
    have_dist = dv is not None
    dist = dv if have_dist else -1.0
    bv = _num(d, "battery_ok")
    have_batt = bv is not None
    batt = have_batt and bv != 0.0
    rv = _num(d, "rssi")
    return have_count, count, have_dist, dist, have_batt, batt, rv is not None, (rv if rv is not None else 0.0)


def ingest_wh57_line(s, line, now):
    d = parse_line(line)
    if d is None:
        return
    model = d.get("model")
    if not isinstance(model, str) or not wh57_model(model):
        return
    wh57_report(s, line_time(d, now), *_wh57_fields(d))


def ingest_event_line(s, line, now):
    """Generic events JSONL:
      {"type":"vlf","beacon":"NLK","snr_db":28.4}
      {"type":"vlf","sferics_per_min":34,"peak_khz":7.8}
      {"type":"met","snr_db":18.2,"dur_s":0.9,"doppler_hz":-42}
      {"type":"met","power_db":-31.2}
      {"type":"swpc","kp":2.3,"goes_class":"M2.4"}
      {"type":"wh57", ...} or any rtl_433 WH57 line
      {"type":"sys","msg":"..."}
    """
    d = parse_line(line)
    if d is None:
        return
    t = line_time(d, now)
    typ = d.get("type")
    if not isinstance(typ, str):
        model = d.get("model")
        if isinstance(model, str) and wh57_model(model):
            wh57_report(s, t, *_wh57_fields(d))
        return
    tl = typ.lower()
    if tl in ("wh57", "lightning"):
        model = d.get("model")
        if isinstance(model, str) and not wh57_model(model):
            return
        wh57_report(s, t, *_wh57_fields(d))
        return
    if tl == "vlf":
        beacon = d.get("beacon") if isinstance(d.get("beacon"), str) else d.get("station")
        if isinstance(beacon, str):
            bi = beacon_index(beacon)
            v = _num(d, "snr_db")
            if v is None:
                v = _num(d, "snr")
            if bi >= 0 and v is not None:
                vlf_sample(s, t, bi, v)
        v = _num(d, "sferics_per_min")
        if v is None:
            v = _num(d, "sferics")
        if v is not None:
            pk = _num(d, "peak_khz")
            sferics_sample(s, t, v, pk if pk is not None else 0.0)
        return
    if tl in ("met", "meteor"):
        dur = None
        for k in ("dur_s", "duration_s", "dur"):
            dur = _num(d, k)
            if dur is not None:
                break
        if dur is not None:
            snr = _num(d, "snr_db")
            if snr is None:
                snr = _num(d, "snr")
            if snr is not None:
                dop = _num(d, "doppler_hz")
                if dop is None:
                    dop = _num(d, "doppler")
                meteor_ping(s, t, snr, dur, dop is not None, dop if dop is not None else 0.0)
            return
        v = _num(d, "power_db")
        if v is None:
            v = _num(d, "power")
        if v is not None:
            meteor_power(s, t, v)
        return
    if tl in ("swpc", "space"):
        v = _num(d, "kp")
        if v is not None:
            set_kp(s, v)
        cls = d.get("goes_class") if isinstance(d.get("goes_class"), str) else d.get("goes")
        if isinstance(cls, str):
            set_goes(s, t, cls)
        return
    if tl == "sys":
        msg = d.get("msg")
        if isinstance(msg, str):
            log(s, t, TAG_SYS, SEV_NORMAL, False, msg)
        return


# ---------------- tail ----------------
MAX_LINE = 65535


class Tail:
    """Non-blocking follower for a file, FIFO or stdin ("-").

    snapshot=True re-reads the whole file whenever its mtime/size/inode changes
    (used for --wh57-state).  Otherwise new complete lines are delivered, and
    file rotation / truncation is detected like tail -F.
    """

    def __init__(self, path, from_start=False, snapshot=False):
        self.path = path
        self.from_start = from_start
        self.snapshot = snapshot
        self.is_stdin = path == "-"
        self.fd = None
        self.buf = b""
        self.dropping = False
        self.snap_sig = None
        if self.is_stdin:
            self.fd = 0
            try:
                os.set_blocking(0, False)
            except OSError:
                pass
        else:
            self.fd = self._open_path()

    def _open_path(self):
        try:
            fd = os.open(self.path, os.O_RDONLY | os.O_CLOEXEC | os.O_NONBLOCK)
        except OSError:
            return None
        try:
            st = os.fstat(fd)
            if stat.S_ISREG(st.st_mode) and not self.from_start and not self.snapshot:
                os.lseek(fd, 0, os.SEEK_END)
        except OSError:
            pass
        return fd

    def close(self):
        if self.fd is not None and not self.is_stdin:
            try:
                os.close(self.fd)
            except OSError:
                pass
        self.fd = None

    def fileno(self):
        return self.fd

    def _deliver(self, cb):
        lines = 0
        parts = self.buf.split(b"\n")
        self.buf = parts.pop()          # incomplete tail
        for p in parts:
            if not self.dropping and p:
                cb(p.decode("utf-8", "replace").rstrip("\r"))
                lines += 1
            self.dropping = False
        if len(self.buf) >= MAX_LINE:
            self.buf = b""
            self.dropping = True
        return lines

    def poll(self, cb):
        if self.snapshot:
            return self._poll_snapshot(cb)
        lines = 0
        if self.fd is None:
            self.fd = self._open_path()
            if self.fd is None:
                return 0
        elif not self.is_stdin:
            try:
                fst = os.fstat(self.fd)
                if stat.S_ISREG(fst.st_mode):
                    try:
                        pst = os.stat(self.path)
                        rotated = (pst.st_ino != fst.st_ino or pst.st_dev != fst.st_dev)
                    except OSError:
                        rotated = False
                    if rotated:
                        os.close(self.fd)
                        self.from_start = True
                        self.fd = self._open_path()
                        self.from_start = False
                        self.buf = b""
                        if self.fd is None:
                            return 0
                    elif os.lseek(self.fd, 0, os.SEEK_CUR) > fst.st_size:
                        os.lseek(self.fd, 0, os.SEEK_SET)
                        self.buf = b""
            except OSError:
                pass
        for _ in range(64):
            if len(self.buf) >= MAX_LINE:
                break
            if self.is_stdin:
                # only read when data (or EOF) is ready
                r, _, _ = select.select([0], [], [], 0)
                if not r:
                    break
            try:
                data = os.read(self.fd, MAX_LINE - len(self.buf))
            except BlockingIOError:
                break
            except OSError:
                break
            if data:
                self.buf += data
                lines += self._deliver(cb)
                continue
            # EOF: a pipe writer closed -> reopen later; regular file waits
            if not self.is_stdin:
                try:
                    if stat.S_ISFIFO(os.fstat(self.fd).st_mode):
                        os.close(self.fd)
                        self.fd = None
                except OSError:
                    pass
            break
        return lines

    def _poll_snapshot(self, cb):
        try:
            st = os.stat(self.path)
        except OSError:
            return 0
        sig = (st.st_mtime_ns, st.st_size, st.st_ino)
        if self.snap_sig == sig:
            return 0
        try:
            fd = os.open(self.path, os.O_RDONLY | os.O_CLOEXEC | os.O_NONBLOCK)
        except OSError:
            return 0
        self.snap_sig = sig
        data = b""
        try:
            while len(data) < MAX_LINE:
                chunk = os.read(fd, MAX_LINE - len(data))
                if not chunk:
                    break
                data += chunk
        except OSError:
            pass
        finally:
            os.close(fd)
        if data and not data.endswith(b"\n"):
            data += b"\n"
        self.buf = data
        self.dropping = False
        return self._deliver(cb)
