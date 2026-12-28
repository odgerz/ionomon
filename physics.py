"""physics.py - detection logic for ionomon.

Ported from the C rfmon physics.c.  Everything here is plain Python data and
maths: solar elevation, VLF beacon baselines and SID detection, WH57 lightning,
meteor pings, sferic bursts and the 6-hour sparklines.  No terminal or file I/O
happens here, apart from the optional --log-json event logger attached to the
state (see jsonlog.py).
"""

import math
import time
from collections import deque

VERSION = "1.0.0"

RF_NB = 3
RF_NLK, RF_NPM, RF_NML = 0, 1, 2

LOG_MAX = 512
HIST_MAX = 1024
BUCKETS = 12
BUCKET_SEC = 1800

# Event severity (controls the monochrome attribute used when drawing)
SEV_DIM, SEV_NORMAL, SEV_BOLD, SEV_INVERT = 0, 1, 2, 3
# Event log tags
TAG_MET, TAG_VLF, TAG_433, TAG_SYS = 0, 1, 2, 3

DEG = math.pi / 180.0


def finite(x):
    return isinstance(x, (int, float)) and math.isfinite(x)


def lround(x):
    """C lround(): round half away from zero."""
    return int(math.floor(x + 0.5)) if x >= 0 else -int(math.floor(-x + 0.5))


def c_long(x):
    """C cast of a double to long: truncate toward zero."""
    return int(x)


class Cfg:
    def __init__(self, lat=45.44, lon=-122.63, alert_km=25.0, meteor_mhz=60.309):
        self.lat = lat
        self.lon = lon
        self.alert_km = alert_km
        self.meteor_mhz = meteor_mhz

    def copy(self):
        return Cfg(self.lat, self.lon, self.alert_km, self.meteor_mhz)


class Event:
    __slots__ = ("t", "tag", "sev", "heartbeat", "alert", "text")

    def __init__(self, t, tag, sev, heartbeat, text):
        self.t = t
        self.tag = tag
        self.sev = sev
        self.heartbeat = heartbeat
        self.alert = sev >= SEV_BOLD   # counts for the [f] ALERTS filter
        self.text = text


class Hist:
    """Rolling history of (time, value) samples, at most HIST_MAX entries."""

    def __init__(self):
        self.items = deque(maxlen=HIST_MAX)

    @property
    def n(self):
        return len(self.items)

    def push(self, t, v):
        self.items.append((t, v))

    def clear(self):
        self.items.clear()

    def values_in(self, frm, to):
        return [v for (t, v) in self.items if frm <= t <= to]

    def count_in(self, frm, to):
        return sum(1 for (t, v) in self.items if frm <= t <= to)

    def median_window(self, frm, to):
        return median(self.values_in(frm, to))


def median(vals):
    if not vals:
        return 0.0
    s = sorted(vals)
    n = len(s)
    if n % 2 == 1:
        return s[n // 2]
    return 0.5 * (s[n // 2 - 1] + s[n // 2])


# ---------------- solar elevation (NOAA solar position algorithm) ----------
def solar_elevation(t, lat, lon):
    """Apparent solar elevation in degrees (with refraction) at unix time t."""
    jd = t / 86400.0 + 2440587.5
    jc = (jd - 2451545.0) / 36525.0
    l0 = math.fmod(280.46646 + jc * (36000.76983 + jc * 0.0003032), 360.0)
    m = 357.52911 + jc * (35999.05029 - 0.0001537 * jc)
    e = 0.016708634 - jc * (0.000042037 + 0.0000001267 * jc)
    c = (math.sin(m * DEG) * (1.914602 - jc * (0.004817 + 0.000014 * jc))
         + math.sin(2.0 * m * DEG) * (0.019993 - 0.000101 * jc)
         + math.sin(3.0 * m * DEG) * 0.000289)
    true_long = l0 + c
    omega = 125.04 - 1934.136 * jc
    lam = true_long - 0.00569 - 0.00478 * math.sin(omega * DEG)
    eps0 = 23.0 + (26.0 + (21.448 - jc * (46.815 + jc * (0.00059 - jc * 0.001813))) / 60.0) / 60.0
    eps = eps0 + 0.00256 * math.cos(omega * DEG)
    decl = math.asin(math.sin(eps * DEG) * math.sin(lam * DEG))
    y = math.tan(eps / 2.0 * DEG)
    y *= y
    eqtime = 4.0 * (y * math.sin(2.0 * l0 * DEG) - 2.0 * e * math.sin(m * DEG)
                    + 4.0 * e * y * math.sin(m * DEG) * math.cos(2.0 * l0 * DEG)
                    - 0.5 * y * y * math.sin(4.0 * l0 * DEG)
                    - 1.25 * e * e * math.sin(2.0 * m * DEG)) / DEG
    secs = math.fmod(float(t), 86400.0)
    if secs < 0:
        secs += 86400.0
    tst = math.fmod(secs / 60.0 + eqtime + 4.0 * lon, 1440.0)
    if tst < 0:
        tst += 1440.0
    ha = tst / 4.0 - 180.0
    cosz = math.sin(lat * DEG) * math.sin(decl) + math.cos(lat * DEG) * math.cos(decl) * math.cos(ha * DEG)
    cosz = max(-1.0, min(1.0, cosz))
    elev = 90.0 - math.acos(cosz) / DEG
    # atmospheric refraction correction (NOAA)
    if elev > 85.0:
        refr = 0.0
    else:
        te = math.tan(elev * DEG)
        if elev > 5.0:
            refr = 58.1 / te - 0.07 / te ** 3 + 0.000086 / te ** 5
        elif elev > -0.575:
            refr = 1735.0 + elev * (-518.2 + elev * (103.4 + elev * (-12.79 + elev * 0.711)))
        else:
            refr = -20.772 / te
        refr /= 3600.0
    return elev + refr


class Beacon:
    def __init__(self, name, khz, skywave):
        self.name = name
        self.khz = khz
        self.skywave = skywave
        self.have = False
        self.snr = 0.0
        self.baseline = 0.0
        self.delta = 0.0
        self.have_base = False
        self.tx_off = False
        self.last_sample = 0
        self.shift_t = 0        # last time |delta| >= 2.0 (and not tx-off)
        self.shift_delta = 0.0
        self.big_t = 0          # last time |skywave delta| >= 2.5
        self.big_delta = 0.0
        self.hist = Hist()


class Sid:
    def __init__(self):
        self.active = False
        self.onset = 0
        self.beacon = RF_NPM
        self.onset_delta = 0.0
        self.peak_delta = 0.0
        self.calm_since = 0
        self.reason = ""


class Wh57:
    def __init__(self):
        self.have_count = False
        self.prev_count = 0
        self.have_sensor = False
        self.battery_ok = False
        self.have_batt = False
        self.rssi = 0.0
        self.have_rssi = False
        self.have_strike = False
        self.last_km = 0.0
        self.last_t = 0
        self.today = 0
        self.today_yday = -1
        self.today_year = 0
        self.alert = False
        self.alert_t = 0
        self.alert_until = 0
        self.alert_km = 0.0
        self.alert_count = 0
        self.strikes_total = 0


class Meteor:
    def __init__(self):
        self.pings = Hist()   # v = snr
        self.durs = Hist()
        self.have_best = False
        self.best_snr = 0.0
        self.best_dur = 0.0
        self.best_t = 0
        self.floor_hist = Hist()
        self.in_ping = False
        self.ping_start = 0
        self.ping_peak = 0.0
        self.last_above = 0


class Sferics:
    def __init__(self):
        self.have = False
        self.rate = 0.0
        self.peak_khz = 0.0
        self.base = Hist()
        self.last_burst_log = 0


class Spark:
    """6 hours of 30-minute buckets."""

    def __init__(self):
        self.v = [0.0] * BUCKETS
        self.idx = [0] * BUCKETS
        self.used = [False] * BUCKETS


class State:
    def __init__(self, cfg):
        self.cfg = cfg.copy()
        self.b = [Beacon("NLK", 24.8, False), Beacon("NPM", 21.4, True), Beacon("NML", 25.2, True)]
        self.sid = Sid()
        self.wh = Wh57()
        self.met = Meteor()
        self.sf = Sferics()
        self.sp_vlf = Spark()
        self.sp_lt = Spark()
        self.sp_met = Spark()
        self.have_kp = False
        self.kp = 0.0
        self.have_goes = False
        self.goes = ""
        self.goes_t = 0
        self.src_seen = [False, False, False]   # VLF, 433, MET
        self.src_last = [0, 0, 0]
        self.log = deque(maxlen=LOG_MAX)        # oldest first
        self.alert_serial = 0                   # bumped on every inverted alert
        self.jlog = None                        # optional jsonlog.JsonLogger

    @property
    def log_n(self):
        return len(self.log)


def log(s, t, tag, sev, heartbeat, text):
    s.log.append(Event(t, tag, sev, heartbeat, text))
    if sev == SEV_INVERT:
        s.alert_serial += 1


def beacon_index(name):
    if name is None:
        return -1
    for i, n in enumerate(("NLK", "NPM", "NML")):
        if name.lower() == n.lower():
            return i
    if name.startswith("24.8"):
        return RF_NLK
    if name.startswith("21.4"):
        return RF_NPM
    if name.startswith("25.2"):
        return RF_NML
    return -1


def trend(b):
    if not b.have or not b.have_base:
        return "="
    if b.delta >= 1.0:
        return "U"
    if b.delta <= -1.0:
        return "D"
    return "="


def km_to_mi(km):
    return km * 0.621371


def kp_word(kp):
    for limit, word in ((3.0, "quiet"), (4.0, "unsettled"), (5.0, "active"), (6.0, "G1 storm"),
                        (7.0, "G2 storm"), (8.0, "G3 storm"), (9.0, "G4 storm")):
        if kp < limit:
            return word
    return "G5 storm"


def goes_level(cls):
    """GOES class -> numeric level: A1.0 = 0.01, B1.0 = 0.1, C1.0 = 1, M1 = 10, X1 = 100.
    Returns < 0 if invalid."""
    if cls is None:
        return -1.0
    cls = cls.lstrip(" ")
    if not cls:
        return -1.0
    mult = {"A": 0.01, "B": 0.1, "C": 1.0, "M": 10.0, "X": 100.0}.get(cls[0].upper())
    if mult is None:
        return -1.0
    p = cls[1:]
    mag = 1.0
    if p:
        try:
            mag = float(p)
        except ValueError:
            return -1.0
        if not math.isfinite(mag) or mag < 0.0:
            return -1.0
    return mult * mag


def set_kp(s, kp):
    if finite(kp) and 0.0 <= kp <= 9.0:
        s.kp = kp
        s.have_kp = True


def set_goes(s, t, cls):
    if goes_level(cls) < 0.0:
        return
    cls = cls.lstrip(" ")
    s.goes = cls[:11]
    if s.goes and "a" <= s.goes[0] <= "z":
        s.goes = s.goes[0].upper() + s.goes[1:]
    s.have_goes = True
    s.goes_t = t


# ---------------- SID logic ----------------
def goes_confirms(s, now):
    if not s.have_goes:
        return False
    if abs(now - s.goes_t) > 30 * 60:
        return False
    return goes_level(s.goes) >= 5.0


_last_night_log = 0   # process-wide, like the C static


def _jlog(s, kind, t, **fields):
    if s.jlog is not None:
        s.jlog.write(kind, t, fields)


def sid_evaluate(s, now):
    global _last_night_log
    elev = solar_elevation(now, s.cfg.lat, s.cfg.lon)
    daylight = elev > 0.0
    shifted = 0
    best = -1
    best_abs = -1.0
    sky = -1

    for i, b in enumerate(s.b):
        if b.shift_t != 0 and now - b.shift_t <= 300 and now >= b.shift_t - 5:
            shifted += 1
            if abs(b.shift_delta) > best_abs:
                best_abs = abs(b.shift_delta)
                best = i
        if b.skywave and b.big_t != 0 and now - b.big_t <= 300 and now >= b.big_t - 5:
            # fabs(): a skywave *dip* counts by magnitude too
            if sky < 0 or abs(b.big_delta) > abs(s.b[sky].big_delta):
                sky = i

    trig_a = shifted >= 2
    trig_b = sky >= 0 and goes_confirms(s, now)
    if not trig_a and not trig_b:
        return

    if trig_a:
        pick, d = best, s.b[best].shift_delta
        # prefer a skywave beacon for display when it is one of the shifted ones
        for i, b in enumerate(s.b):
            if b.skywave and b.shift_t != 0 and now - b.shift_t <= 300 and abs(b.shift_delta) >= 2.0:
                pick, d = i, b.shift_delta
                break
    else:
        pick, d = sky, s.b[sky].big_delta

    if s.sid.active:
        if abs(d) > abs(s.sid.peak_delta):
            s.sid.peak_delta = d
        return

    if not daylight:
        if now - _last_night_log > 600 or _last_night_log == 0:
            b = s.b[pick]
            log(s, now, TAG_VLF, SEV_NORMAL, False,
                "%s %.1fk %+.1f dB  night jump ignored (sun %.1f deg)" % (b.name, b.khz, d, elev))
            _last_night_log = now
        return

    sid = s.sid
    sid.active = True
    sid.onset = now
    sid.beacon = pick
    sid.onset_delta = d
    sid.peak_delta = d
    sid.calm_since = 0
    sid.reason = ("%d beacons shifted" % shifted) if trig_a else ("skywave + GOES %s" % s.goes)
    b = s.b[pick]
    if s.have_goes and goes_confirms(s, now):
        log(s, now, TAG_VLF, SEV_INVERT, False,
            "SID onset  %s %.1fk %+.1f dB  GOES %s  (%s)" % (b.name, b.khz, d, s.goes, sid.reason))
    else:
        log(s, now, TAG_VLF, SEV_INVERT, False,
            "SID onset  %s %.1fk %+.1f dB  (%s)" % (b.name, b.khz, d, sid.reason))
    json_sid(s, now, "onset")


def json_sid(s, t, state):
    """--log-json record for a SID onset or end."""
    if s.jlog is None:
        return
    b = s.b[s.sid.beacon]
    s.jlog.write("sid", t, {
        "state": state,
        "beacon": b.name,
        "khz": round(b.khz, 1),
        "delta_db": round(s.sid.onset_delta, 1),
        "peak_db": round(s.sid.peak_delta, 1),
        "goes": s.goes if s.have_goes else None,
    })


def hist_prune_flare(h, frm, to, baseline):
    """Drop flare-period samples that deviate >= 1 dB from the frozen quiet
    baseline.  Covers samples stored before the SID was confirmed (the onset
    sample itself, and the leading edge up to 5 min earlier)."""
    keep = [(t, v) for (t, v) in h.items
            if not (frm <= t <= to and abs(v - baseline) >= 1.0)]
    if len(keep) != len(h.items):
        h.items = deque(keep, maxlen=HIST_MAX)


def sid_release(s, now, why="cleared"):
    """Called whenever a SID stops being active (auto-clear or manual ack):
    scrub flare-period samples so the rolling baseline stays anchored to the
    frozen pre-flare quiet level instead of bouncing to the flare level."""
    if not s.sid.active:
        return
    json_sid(s, now, "end")
    s.sid.active = False
    s.sid.calm_since = 0
    frm = s.sid.onset - 300
    for b in s.b:
        if b.have_base:
            hist_prune_flare(b.hist, frm, now, b.baseline)
        b.shift_t = 0
        b.big_t = 0


def sid_tick(s, now):
    if not s.sid.active:
        return
    calm = True
    for b in s.b:
        if b.have and b.have_base and abs(b.delta) >= 1.0:
            calm = False
    if calm:
        if s.sid.calm_since == 0:
            s.sid.calm_since = now
    else:
        s.sid.calm_since = 0
    clear_calm = s.sid.calm_since != 0 and now - s.sid.calm_since >= 300
    clear_max = now - s.sid.onset >= 45 * 60
    if clear_calm or clear_max:
        mins = int((now - s.sid.onset) / 60)
        b = s.b[s.sid.beacon]
        log(s, now, TAG_VLF, SEV_NORMAL, False, "SID ended  %s %.1fk  after %dm (%s)"
            % (b.name, b.khz, mins, "recovered" if clear_calm else "45m max"))
        sid_release(s, now)


def vlf_sample(s, t, bi, snr):
    if bi < 0 or bi >= RF_NB or not finite(snr):
        return
    b = s.b[bi]
    s.src_seen[0] = True
    s.src_last[0] = t

    # baseline: median of the preceding 15 minutes, excluding the last 60 s.
    # While a SID is active, hold the pre-flare baseline so a long (25-40 min)
    # M-class flare is not absorbed into the rolling 15-min median and the SID
    # is not auto-cleared early while the signal is still elevated.
    nbase = b.hist.count_in(t - 15 * 60, t - 60)
    if not (s.sid.active and b.have_base):
        if nbase >= 3:
            b.baseline = b.hist.median_window(t - 15 * 60, t - 60)
            b.have_base = True
        elif not b.have_base and b.hist.n >= 3:
            b.baseline = b.hist.median_window(t - 15 * 60, t)
            b.have_base = True
    # Do not record elevated flare samples into the baseline history while a SID
    # is active: if flare samples were stored, the rolling median would jump to
    # the flare level as soon as the SID clears and read the recovered quiet
    # signal as a phantom negative SID.  Quiet samples (|delta| < 1 dB) are kept.
    if not (s.sid.active and b.have_base and abs(snr - b.baseline) >= 1.0):
        b.hist.push(t, snr)
    b.snr = snr
    b.have = True
    b.last_sample = t
    b.delta = snr - b.baseline if b.have_base else 0.0

    was_off = b.tx_off
    b.tx_off = b.have_base and b.delta <= -15.0
    if b.tx_off and not was_off:
        log(s, t, TAG_VLF, SEV_BOLD, False, "%s %.1fk  %.1f dB cliff  transmitter off? (not SID)"
            % (b.name, b.khz, b.delta))
        b.shift_t = 0
        b.big_t = 0
    elif not b.tx_off and was_off:
        log(s, t, TAG_VLF, SEV_NORMAL, False, "%s %.1fk  back on air  %+.1f dB" % (b.name, b.khz, snr))

    if b.have_base and not b.tx_off:
        if abs(b.delta) >= 2.0:
            b.shift_t = t
            b.shift_delta = b.delta
        if b.skywave and abs(b.delta) >= 2.5:
            b.big_t = t
            b.big_delta = b.delta
    spark_add(s.sp_vlf, t, abs(b.delta), False)
    sid_evaluate(s, t)
    sid_tick(s, t)


def sferics_sample(s, t, per_min, peak_khz):
    if not finite(per_min) or per_min < 0.0:
        return
    s.src_seen[0] = True
    s.src_last[0] = t
    base = 0.0
    nb = s.sf.base.count_in(t - 30 * 60, t - 60)
    if nb >= 3:
        base = s.sf.base.median_window(t - 30 * 60, t - 60)
    s.sf.base.push(t, per_min)
    s.sf.have = True
    s.sf.rate = per_min
    s.sf.peak_khz = peak_khz
    spark_add(s.sp_vlf, t, per_min, False)

    if nb >= 3 and per_min >= 30.0 and per_min >= 2.5 * (base if base > 1.0 else 1.0):
        if t - s.sf.last_burst_log >= 120 or s.sf.last_burst_log == 0:
            if finite(peak_khz) and peak_khz > 0.0:
                log(s, t, TAG_VLF, SEV_BOLD, False, "sferic burst   %.0f/min    peak %.1f kHz" % (per_min, peak_khz))
            else:
                log(s, t, TAG_VLF, SEV_BOLD, False, "sferic burst   %.0f/min" % per_min)
            s.sf.last_burst_log = t
            _jlog(s, "sferic_burst", t, rate_min=int(lround(per_min)),
                  peak_khz=round(peak_khz, 1) if (finite(peak_khz) and peak_khz > 0.0) else None)


# ---------------- WH57 lightning ----------------
def day_rollover(w, t):
    lt = time.localtime(t)
    if w.today_yday != lt.tm_yday or w.today_year != lt.tm_year:
        w.today = 0
        w.today_yday = lt.tm_yday
        w.today_year = lt.tm_year


def lightning_tick(s, now):
    if s.wh.alert and now >= s.wh.alert_until:
        s.wh.alert = False
    day_rollover(s.wh, now)


def _batt_word(w):
    return ("ok" if w.battery_ok else "LOW") if w.have_batt else "?"


def wh57_report(s, t, have_count, count, have_dist, dist, have_batt, batt, have_rssi, rssi):
    w = s.wh
    s.src_seen[1] = True
    s.src_last[1] = t
    if have_batt:
        w.battery_ok = batt
        w.have_batt = True
    if have_rssi and finite(rssi):
        w.rssi = rssi
        w.have_rssi = True
    w.have_sensor = True
    day_rollover(w, t)

    valid_dist = have_dist and finite(dist) and 1.0 <= dist <= 40.0

    if not have_count:
        return
    if not w.have_count:
        # first report: learn the counter, never fire a strike
        w.have_count = True
        w.prev_count = count
        log(s, t, TAG_433, SEV_DIM, True, "WH57 online    count %d  batt %s" % (count, _batt_word(w)))
        return
    if count == w.prev_count:
        if w.have_rssi:
            log(s, t, TAG_433, SEV_DIM, True, "WH57 heartbeat batt %s   RSSI %.0f dB" % (_batt_word(w), w.rssi))
        else:
            log(s, t, TAG_433, SEV_DIM, True, "WH57 heartbeat batt %s" % _batt_word(w))
        return
    if count < w.prev_count:
        # sensor reboot / counter reset: resync without a false strike storm
        log(s, t, TAG_433, SEV_NORMAL, False, "WH57 counter reset %d -> %d (resync)" % (w.prev_count, count))
        w.prev_count = count
        return

    inc = count - w.prev_count
    w.prev_count = count
    w.strikes_total += inc
    w.today += 1 if inc > 1000 else inc
    spark_add(s.sp_lt, t, float(1 if inc > 1000 else inc), True)
    rssi_txt = ("  RSSI %.0f dB" % w.rssi) if w.have_rssi else ""

    if not valid_dist:
        log(s, t, TAG_433, SEV_NORMAL, False, "STRIKE  dist n/a  count #%d" % count)
        # sentinel / out-of-range distance: count the strike, keep last valid distance
        if not w.have_strike:
            w.have_strike = True
            w.last_km = -1.0
        w.last_t = t
        _jlog(s, "strike", t, dist_km=None, count=count,
              rssi_db=int(lround(w.rssi)) if w.have_rssi else None, close=False)
        return
    w.have_strike = True
    w.last_t = t
    w.last_km = dist

    close = dist <= s.cfg.alert_km
    if close:
        w.alert = True
        w.alert_t = t
        w.alert_until = t + 15 * 60
        w.alert_km = dist
        w.alert_count = count
        sev = SEV_INVERT
    else:
        sev = SEV_BOLD
    log(s, t, TAG_433, sev, False, "STRIKE  %.0f km (%.1f mi)  count #%d%s"
        % (dist, km_to_mi(dist), count, rssi_txt))
    _jlog(s, "strike", t, dist_km=int(lround(dist)) if float(dist).is_integer() else round(dist, 1),
          count=count, rssi_db=int(lround(w.rssi)) if w.have_rssi else None, close=close)


# ---------------- meteors ----------------
def meteor_record(s, t, snr, dur, have_dop, dop):
    kind = "underdense" if dur < 0.8 else "overdense"
    sev = SEV_INVERT if dur >= 2.0 else SEV_BOLD
    if have_dop:
        log(s, t, TAG_MET, sev, False, "ping %+.1f dB  dur %.1fs  doppler %+.0f Hz  (%s)" % (snr, dur, dop, kind))
    else:
        log(s, t, TAG_MET, sev, False, "ping %+.1f dB  dur %.1fs  (%s)" % (snr, dur, kind))
    s.met.pings.push(t, snr)
    s.met.durs.push(t, dur)
    spark_add(s.sp_met, t, 1.0, True)
    if not s.met.have_best or snr > s.met.best_snr or t - s.met.best_t > 6 * 3600:
        s.met.have_best = True
        s.met.best_snr = snr
        s.met.best_dur = dur
        s.met.best_t = t
    _jlog(s, "meteor", t, freq_mhz=round(s.cfg.meteor_mhz, 3), snr_db=round(snr, 1), dur_s=round(dur, 2),
          doppler_hz=(int(lround(dop)) if finite(dop) else None) if have_dop else None, **{"class": kind})


def meteor_ping(s, t, snr, dur, have_dop, dop):
    if not finite(snr) or not finite(dur):
        return
    s.src_seen[2] = True
    s.src_last[2] = t
    if dur < 0.15 or snr < 8.0:
        return   # single-frame click / too weak
    meteor_record(s, t, snr, dur, have_dop, dop)


def meteor_power(s, t, power_db):
    """Raw narrowband power sample (dB).  Ping = >= 8 dB over rolling median
    floor for >= 0.15 s."""
    if not finite(power_db):
        return
    m = s.met
    s.src_seen[2] = True
    s.src_last[2] = t
    nf = m.floor_hist.count_in(t - 600, t - 5)
    floor_db = m.floor_hist.median_window(t - 600, t - 5) if nf >= 3 else power_db
    snr = power_db - floor_db
    if snr < 6.0:
        m.floor_hist.push(t, power_db)

    if snr >= 8.0:
        if not m.in_ping:
            m.in_ping = True
            m.ping_start = t
            m.ping_peak = snr
        elif snr > m.ping_peak:
            m.ping_peak = snr
        m.last_above = t
    elif m.in_ping and snr < 6.0:
        dur = float(m.last_above - m.ping_start)
        m.in_ping = False
        if dur >= 0.15 and m.ping_peak >= 8.0:
            meteor_record(s, m.ping_start, m.ping_peak, dur, False, 0.0)


# ---------------- sparklines ----------------
def spark_level(sp, t, level):
    """Store a display level 0..7 directly (demo seeding)."""
    spark_add(sp, t, float(level), False)


def spark_add(sp, t, v, accumulate):
    idx = int(t / BUCKET_SEC) if t >= 0 else -int(-t / BUCKET_SEC) - (1 if (-t) % BUCKET_SEC else 0)
    slot = idx % BUCKETS
    if sp.used[slot] and sp.idx[slot] > idx:
        return   # older than what this slot already holds
    if not sp.used[slot] or sp.idx[slot] != idx:
        sp.used[slot] = True
        sp.idx[slot] = idx
        sp.v[slot] = 0.0
    if accumulate:
        sp.v[slot] += v
    elif v > sp.v[slot]:
        sp.v[slot] = v


def spark_get(sp, now):
    cur = int(now / BUCKET_SEC) if now >= 0 else -int(-now / BUCKET_SEC) - (1 if (-now) % BUCKET_SEC else 0)
    out = []
    for i in range(BUCKETS):
        idx = cur - (BUCKETS - 1 - i)
        slot = idx % BUCKETS
        out.append(sp.v[slot] if (sp.used[slot] and sp.idx[slot] == idx) else 0.0)
    return out


UNI_BLOCKS = "\u2581\u2582\u2583\u2584\u2585\u2586\u2587\u2588"
ASC_BLOCKS = ".:-=+*#%"


def spark_render(v, ascii_mode):
    mx = max([0.0] + list(v))
    out = []
    for x in v:
        lvl = 0
        if mx > 0.0 and x > 0.0:
            lvl = lround(x) if mx <= 7.0 else lround(x / mx * 7.0)
            lvl = max(0, min(7, lvl))
        out.append(ASC_BLOCKS[lvl] if ascii_mode else UNI_BLOCKS[lvl])
    return "".join(out)
