"""ui.py - monochrome frame renderer.

Builds the screen as a list of (text, severity) rows, exactly like the C rfmon
ui.c.  render_ansi() turns those rows into ANSI text for --dump-frame, and
app.py draws the same rows with curses for the live console.  Only monochrome
attributes are used: dim, bold and reverse video.
"""

import calendar
import time

from physics import (BUCKETS, SEV_DIM, SEV_INVERT, SEV_NORMAL, TAG_433, TAG_MET, TAG_VLF,
                     km_to_mi, kp_word, spark_get, spark_render, trend)

FILT_ALL, FILT_ALERTS, FILT_VLF, FILT_433, FILT_MET = range(5)
FILT_COUNT = 5
FILTER_NAMES = ("ALL", "ALERTS", "VLF", "433", "MET")


class View:
    def __init__(self):
        self.filter = FILT_ALL
        self.bell = True
        self.show_utc = False
        self.verbose = False
        self.ascii = False
        self.plain = False
        self.cols = 80
        self.rows = 24
        self.now = 0


def display_width(s):
    """Display columns of s, ignoring ANSI CSI escapes.  Control chars are 0 wide."""
    w = 0
    i = 0
    while i < len(s):
        ch = s[i]
        if ch == "\x1b":
            i += 1
            if i < len(s) and s[i] == "[":
                i += 1
                while i < len(s) and not ("@" <= s[i] <= "~"):
                    i += 1
                i += 1
            continue
        o = ord(ch)
        if not (o < 0x20 or o == 0x7F):
            w += 1
        i += 1
    return w


class Cell:
    def __init__(self):
        self.txt = ""

    @property
    def width(self):
        return display_width(self.txt)

    def puts(self, s):
        self.txt += s

    def pad(self, width):
        if self.width < width:
            self.txt += " " * (width - self.width)

    def clip(self, width):
        if self.width <= width:
            return
        out = []
        w = 0
        i = 0
        s = self.txt
        while i < len(s):
            if s[i] == "\x1b":
                j = i + 1
                if j < len(s) and s[j] == "[":
                    j += 1
                    while j < len(s) and not ("@" <= s[j] <= "~"):
                        j += 1
                    j += 1
                out.append(s[i:j])
                i = j
                continue
            cw = 0 if (ord(s[i]) < 0x20 or ord(s[i]) == 0x7F) else 1
            if w + cw > width:
                break
            w += cw
            out.append(s[i])
            i += 1
        self.txt = "".join(out)


class Frame:
    def __init__(self, cols, rows):
        self.cols = min(cols, 1024)
        self.rows = rows
        if self.cols < 20:
            self.cols = 20
        if self.rows < 4:
            self.rows = 4
        self.lines = []   # (text, sev)

    def emit_line(self, c, sev):
        if len(self.lines) >= self.rows:
            return
        c.clip(self.cols)
        if sev == SEV_INVERT:
            c.pad(self.cols)
        self.lines.append((c.txt, sev))

    def emit_text(self, s, sev):
        c = Cell()
        c.puts(s)
        self.emit_line(c, sev)

    def emit_divider(self):
        self.emit_text("-" * self.cols, SEV_NORMAL)


# Pacific time without depending on the process TZ
def pacific_offset(t):
    """US DST: starts 2nd Sun Mar 10:00 UTC, ends 1st Sun Nov 09:00 UTC."""
    u = time.gmtime(t)
    year = u.tm_year
    mar1 = calendar.timegm((year, 3, 1, 0, 0, 0))
    wday_sun0 = (time.gmtime(mar1).tm_wday + 1) % 7       # C tm_wday: Sunday = 0
    second_sun_mar = 1 + (7 - wday_sun0) % 7 + 7
    dst_start = calendar.timegm((year, 3, second_sun_mar, 10, 0, 0))
    nov1 = calendar.timegm((year, 11, 1, 0, 0, 0))
    wday_sun0 = (time.gmtime(nov1).tm_wday + 1) % 7
    first_sun_nov = 1 + (7 - wday_sun0) % 7
    dst_end = calendar.timegm((year, 11, first_sun_nov, 9, 0, 0))
    return -7 * 3600 if dst_start <= t < dst_end else -8 * 3600


def fmt_clock(t, utc, secs):
    adj = int(t) if utc else int(t) + pacific_offset(t)
    g = time.gmtime(adj)
    if secs:
        return "%02d:%02d:%02d" % (g.tm_hour, g.tm_min, g.tm_sec)
    return "%02d:%02d" % (g.tm_hour, g.tm_min)


def fmt_ago(s):
    s = max(0, int(s))
    if s < 60:
        return "%ds" % s
    if s < 3600:
        return "%dm%02ds" % (s // 60, s % 60)
    return "%dh%02dm" % (s // 3600, (s % 3600) // 60)


def fmt_ago_short(s):
    s = max(0, int(s))
    if s < 60:
        return "%ds ago" % s
    if s < 3600:
        return "%dm ago" % (s // 60)
    return "%dh ago" % (s // 3600)


def trend_glyph(tr, ascii_mode):
    if tr == "U":
        return "^" if ascii_mode else "\u25b2"
    if tr == "D":
        return "v" if ascii_mode else "\u25bc"
    return "="


def src_status(s, i, now):
    if not s.src_seen[i]:
        return "--"
    if now - s.src_last[i] > 30 * 60:
        return "stale"
    return "ok"


def top_bar(s, v):
    lt = s.wh.alert
    sid = s.sid.active
    sev = SEV_NORMAL
    if lt:
        if sid:
            ago = fmt_ago_short(v.now - s.wh.alert_t)[:-4]   # drop " ago"
        else:
            ago = fmt_ago(v.now - s.wh.alert_t)
        rem = max(0, int(s.wh.alert_until - v.now))
        clr = "%d:%02d" % (rem // 60, rem % 60)
        if sid:
            b = s.b[s.sid.beacon]
            if s.have_goes:
                buf = " !! LIGHTNING %.0f km (%s ago) clr %s | SID %s %+.1f dB %s !!" % (
                    s.wh.alert_km, ago, clr, b.name, s.sid.onset_delta, s.goes)
            else:
                buf = " !! LIGHTNING %.0f km (%s ago) clr %s | SID %s %+.1f dB !!" % (
                    s.wh.alert_km, ago, clr, b.name, s.sid.onset_delta)
        else:
            buf = " !! LIGHTNING %.0f km | last flash %s ago | clr %s | %d today !!" % (
                s.wh.alert_km, ago, clr, s.wh.today)
        sev = SEV_INVERT
    elif sid:
        b = s.b[s.sid.beacon]
        ago = fmt_ago_short(v.now - s.sid.onset)
        if s.have_goes:
            buf = " !! SID ALERT | %s %.1fk %+.1f dB (pk %+.1f) | %s | GOES %s !!" % (
                b.name, b.khz, s.sid.onset_delta, s.sid.peak_delta, ago, s.goes)
        else:
            buf = " !! SID ALERT | %s %.1fk %+.1f dB (pk %+.1f) | %s !!" % (
                b.name, b.khz, s.sid.onset_delta, s.sid.peak_delta, ago)
        sev = SEV_INVERT
    else:
        utc = fmt_clock(v.now, True, False)
        pt = fmt_clock(v.now, False, False)
        kp = "Kp %.1f (%s)" % (s.kp, kp_word(s.kp)) if s.have_kp else "Kp --"
        buf = " %s UTC | %s PT | %s | VLF [%s]  433 [%s]  MET [%s]" % (
            utc, pt, kp, src_status(s, 0, v.now), src_status(s, 1, v.now), src_status(s, 2, v.now))
    c = Cell()
    c.puts(buf)
    return c, sev


def panel(s, v, f):
    cols = f.cols
    cw = max(8, (cols - 7) // 3)
    col = [["" for _ in range(5)] for _ in range(3)]

    col[0][0] = "VLF (96k)"
    for k in range(2):
        b = s.b[k]
        if b.have:
            col[0][k + 1] = "%s %.1fk: %+.1f dB %s%s" % (b.name, b.khz, b.snr, trend_glyph(trend(b), v.ascii),
                                                        " off" if b.tx_off else "")
        else:
            col[0][k + 1] = "%s %.1fk:   -- dB" % (b.name, b.khz)
    col[0][3] = "sferics:   %.0f / min" % s.sf.rate if s.sf.have else "sferics:   -- / min"
    col[0][4] = "6h: " + spark_render(spark_get(s.sp_vlf, v.now), v.ascii)

    col[1][0] = "LIGHTNING (WH57)"
    if s.wh.have_strike and s.wh.last_km >= 1.0:
        col[1][1] = "last: %.0f km (%s)" % (s.wh.last_km, fmt_ago_short(v.now - s.wh.last_t))
    elif s.wh.have_strike:
        col[1][1] = "last: dist n/a"
    else:
        col[1][1] = "last: quiet"
    col[1][2] = "today: %d strike%s" % (s.wh.today, "" if s.wh.today == 1 else "s")
    if s.wh.have_sensor:
        bw = ("ok" if s.wh.battery_ok else "LOW") if s.wh.have_batt else "?"
        if s.wh.have_rssi:
            col[1][3] = "batt: %s  RSSI %.0fdB" % (bw, s.wh.rssi)
        else:
            col[1][3] = "batt: %s" % bw
    else:
        col[1][3] = "batt: --  (WH57 ETA)"
    col[1][4] = "6h: " + spark_render(spark_get(s.sp_lt, v.now), v.ascii)

    col[2][0] = "METEOR (%.3f MHz)" % s.cfg.meteor_mhz
    pings_hr = sum(1 for (t, _) in s.met.pings.items if v.now - t <= 3600 and t <= v.now + 5)
    col[2][1] = "rate:  %d pings/hr" % pings_hr if s.src_seen[2] else "rate:  -- pings/hr"
    if s.met.have_best and v.now - s.met.best_t <= 6 * 3600:
        col[2][2] = "best: %+.0f dB (%.1fs)" % (s.met.best_snr, s.met.best_dur)
    else:
        col[2][2] = "best: --"
    col[2][3] = "6h: " + spark_render(spark_get(s.sp_met, v.now), v.ascii)
    col[2][4] = ""

    for r in range(5):
        line = Cell()
        line.puts(" ")
        for k in range(3):
            cc = Cell()
            cc.puts(col[k][r])
            cc.clip(cw)
            if k < 2:
                cc.pad(cw)
            line.puts(cc.txt)
            if k < 2:
                line.puts(" | ")
        f.emit_line(line, SEV_NORMAL)


def tag_name(t):
    return {TAG_MET: "MET", TAG_VLF: "VLF", TAG_433: "433"}.get(t, "SYS")


def event_visible(e, v):
    if e.heartbeat and not v.verbose:
        return False
    if v.filter == FILT_ALERTS:
        return e.alert
    if v.filter == FILT_VLF:
        return e.tag == TAG_VLF
    if v.filter == FILT_433:
        return e.tag == TAG_433
    if v.filter == FILT_MET:
        return e.tag == TAG_MET
    return True


def event_log(s, v, f, last_line):
    shown = 0
    items = list(s.log)
    # newest first by insertion, then stable sort by timestamp (newest first)
    order = list(reversed(items))
    order.sort(key=lambda e: e.t, reverse=True)
    for e in order:
        if len(f.lines) >= last_line:
            break
        if not event_visible(e, v):
            continue
        c = Cell()
        c.puts(" %s [%s] " % (fmt_clock(e.t, v.show_utc, True), tag_name(e.tag)))
        c.puts(e.text)
        f.emit_line(c, e.sev)
        shown += 1
    if shown == 0 and len(f.lines) < last_line:
        msg = " (no events%s%s)" % (" for filter " if v.filter != FILT_ALL else "",
                                    FILTER_NAMES[v.filter] if v.filter != FILT_ALL else "")
        f.emit_text(msg, SEV_DIM)
    while len(f.lines) < last_line:
        f.emit_text("", SEV_NORMAL)


def render(s, v):
    """Return the frame as a list of (text, severity) rows."""
    f = Frame(v.cols, v.rows)
    top, sev = top_bar(s, v)
    f.emit_line(top, sev)

    if f.rows >= 10:
        f.emit_divider()
        panel(s, v, f)
        f.emit_divider()
        event_log(s, v, f, f.rows - 2)
        f.emit_divider()
    else:
        # very short terminal: log only
        event_log(s, v, f, f.rows - 1)
    fn = FILTER_NAMES
    if f.cols >= 70:
        keys = " [f] filter  [a] bell: %s  [u] utc/pt  [v] verbose  [c] ack  [q] quit" % ("on" if v.bell else "off")
    else:
        keys = " [f]%s [a]bell:%s [u]%s [v]%s [c]ack [q]quit" % (
            fn[v.filter], "on" if v.bell else "off", "utc" if v.show_utc else "pt", "on" if v.verbose else "off")
    if v.filter != FILT_ALL and f.cols >= 70:
        fk = " [f] filter:%s  [a] bell: %s  [u] utc/pt  [v] verbose  [c] ack  [q] quit" % (
            fn[v.filter], "on" if v.bell else "off")
        if len(fk) <= f.cols:
            keys = fk
    f.emit_text(keys, SEV_NORMAL)
    while len(f.lines) < f.rows:
        f.emit_text("", SEV_NORMAL)
    return f.lines


SEV_ON = {SEV_DIM: "\x1b[2m", 2: "\x1b[1m", SEV_INVERT: "\x1b[7m"}


def render_ansi(s, v):
    """Frame as ANSI text (rows separated by newline, no trailing newline)."""
    out = []
    for i, (txt, sev) in enumerate(render(s, v)):
        if i > 0:
            out.append("\n")
        if not v.plain:
            out.append("\x1b[0m")
            out.append(SEV_ON.get(sev, ""))
        out.append(txt)
        if not v.plain:
            out.append("\x1b[0m\x1b[K")
    return "".join(out)


def ansi_monochrome_ok(s):
    """Verify only monochrome SGR attributes are used: 0, 1, 2, 7, 22, 27."""
    i = 0
    while True:
        i = s.find("\x1b", i)
        if i < 0:
            return True
        i += 1
        if i >= len(s):
            return True
        if s[i] != "[":
            if s[i] in "]()":
                return False
            continue
        i += 1
        start = i
        while i < len(s) and not ("@" <= s[i] <= "~"):
            i += 1
        if i < len(s) and s[i] == "m":
            params = s[start:i]
            if params == "":
                continue
            for tok in params.split(";"):
                try:
                    val = int(tok) if tok else 0
                except ValueError:
                    val = 0
                if val not in (0, 1, 2, 7, 22, 27):
                    return False
    return True
