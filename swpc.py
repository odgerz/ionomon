"""swpc.py - NOAA SWPC Kp + GOES X-ray parsing and the optional --swpc poller.

The poller runs in a background thread and fetches with "curl -fsS --max-time 5"
(no shell), so the display loop never waits on the network.  Results are handed
to the main loop through a small lock-protected mailbox.
"""

import json
import math
import os
import subprocess
import threading
import time

from physics import TAG_SYS, SEV_NORMAL, finite, log, set_goes, set_kp

SWPC_KP_URL = "https://services.swpc.noaa.gov/products/noaa-planetary-k-index.json"
SWPC_XRAY_URL = "https://services.swpc.noaa.gov/json/goes/primary/xrays-6-hour.json"
SWPC_POLL_SEC = 300


def goes_flux_class(flux):
    """0.1-0.8 nm X-ray flux (W/m^2) -> flare class like M2.4, or None if invalid."""
    if not finite(flux) or flux < 0.0:
        return None
    if flux >= 1e-4:
        letter, decade = "X", 1e-4
    elif flux >= 1e-5:
        letter, decade = "M", 1e-5
    elif flux >= 1e-6:
        letter, decade = "C", 1e-6
    elif flux >= 1e-7:
        letter, decade = "B", 1e-7
    else:
        letter, decade = "A", 1e-8
    mag = flux / decade
    # keep the printed magnitude inside its own letter (C9.97 -> C9.9, not C10.0)
    if letter != "X" and mag >= 9.95:
        mag = 9.9
    if letter == "A" and mag < 0.05:
        mag = 0.0
    return "%s%.1f" % (letter, mag)


def _loads(text):
    try:
        return json.loads(text)
    except (ValueError, TypeError, RecursionError):
        return None


def _to_num(v):
    if isinstance(v, bool):
        return None
    if isinstance(v, (int, float)):
        return float(v) if math.isfinite(v) else None
    if isinstance(v, str):
        try:
            f = float(v)
        except ValueError:
            return None
        return f if math.isfinite(f) else None
    return None


def parse_kp(text):
    """Latest planetary Kp.  Supports the current object-array feed
    [{"time_tag":"...","Kp":2.33,...}, ...] and the legacy row feed
    [["time_tag","Kp","a_running","station_count"],["2026-..","2.33",..],..]."""
    data = _loads(text)
    if not isinstance(data, list):
        return None
    last = None
    for row in data:
        if isinstance(row, dict) and "Kp" in row:
            d = _to_num(row["Kp"])
            if d is not None and 0.0 <= d <= 9.0:
                last = d
    if last is not None:
        return last
    for row in data:
        if isinstance(row, list) and len(row) >= 2:
            d = _to_num(row[1])
            if d is not None and 0.0 <= d <= 9.0:
                last = d
    return last


def parse_xray(text):
    """Latest GOES long-channel (0.1-0.8 nm) X-ray flux in W/m^2.  If the feed
    has no "energy" fields at all, the last "flux" is used."""
    data = _loads(text)
    if not isinstance(data, list):
        return None
    objs = [o for o in data if isinstance(o, dict)]
    any_energy = any("energy" in o for o in objs)
    last = None
    for o in objs:
        if any_energy:
            e = o.get("energy")
            if not (isinstance(e, str) and e.startswith("0.1-0.8nm")):
                continue
        d = _to_num(o.get("flux"))
        if d is not None and d >= 0.0:
            last = d
    return last


def _env_or(name, dflt):
    v = os.environ.get(name)
    return v if v else dflt


def fetch_url(url, stop):
    try:
        p = subprocess.run(["curl", "-fsS", "--max-time", "5", "--", url],
                           stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, timeout=12)
    except (OSError, subprocess.TimeoutExpired):
        return None
    if stop.is_set() or p.returncode != 0:
        return None
    return p.stdout.decode("utf-8", "replace")


class Swpc:
    def __init__(self):
        self.stop = threading.Event()
        self.lock = threading.Lock()
        self.pend_kp = self.pend_goes = self.pend_log = False
        self.kp = 0.0
        self.goes = ""
        self.logmsg = ""
        self.was_offline = False
        self.ever_ok = False
        self.thread = threading.Thread(target=self._run, name="swpc", daemon=True)
        self.thread.start()

    def _publish_log(self, msg):
        with self.lock:
            self.logmsg = msg
            self.pend_log = True

    def _poll_once(self):
        kp_ok = xr_ok = False
        kp = 0.0
        cls = None
        body = fetch_url(_env_or("IONOMON_SWPC_KP_URL", SWPC_KP_URL), self.stop)
        if body is not None:
            v = parse_kp(body)
            if v is not None:
                kp_ok, kp = True, v
        if self.stop.is_set():
            return
        body = fetch_url(_env_or("IONOMON_SWPC_XRAY_URL", SWPC_XRAY_URL), self.stop)
        if body is not None:
            fx = parse_xray(body)
            if fx is not None:
                cls = goes_flux_class(fx)
                xr_ok = cls is not None
        if self.stop.is_set():
            return
        with self.lock:
            if kp_ok:
                self.kp, self.pend_kp = kp, True
            if xr_ok:
                self.goes, self.pend_goes = cls, True
        if kp_ok or xr_ok:
            if self.was_offline or not self.ever_ok:
                self._publish_log("SWPC online    Kp %s  GOES %s" % ("ok" if kp_ok else "--", cls if xr_ok else "--"))
            self.was_offline = not (kp_ok and xr_ok)
            self.ever_ok = True
        elif not self.was_offline:
            self._publish_log("SWPC offline   keeping last Kp / GOES" if self.ever_ok
                              else "SWPC offline   Kp / GOES unavailable")
            self.was_offline = True

    def _run(self):
        while not self.stop.is_set():
            self._poll_once()
            self.stop.wait(SWPC_POLL_SEC)

    def apply(self, s, now):
        """Main loop: copy any new results into the state.  Returns True if changed."""
        with self.lock:
            pk, pg, pl = self.pend_kp, self.pend_goes, self.pend_log
            kp, goes, msg = self.kp, self.goes, self.logmsg
            self.pend_kp = self.pend_goes = self.pend_log = False
        if pk:
            set_kp(s, kp)
        if pg:
            set_goes(s, now, goes)
        if pl:
            log(s, now, TAG_SYS, SEV_NORMAL, False, msg)
        return pk or pg or pl

    def close(self):
        self.stop.set()
