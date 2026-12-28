"""app.py - command line, curses console and main loop for ionomon."""

import locale
import math
import os
import select
import signal
import sys
import time

import ingest
import physics
import sim
import ui
from jsonlog import JsonLogger
from physics import Cfg, SEV_BOLD, SEV_DIM, SEV_INVERT, State, VERSION
from sim import SIM_BOTH, SIM_LIGHTNING, SIM_LIVE, SIM_QUIET, SIM_SID

PROG = "ionomon"

# How long the loop sleeps waiting for input between checks (seconds).
# The screen is redrawn at most once per second, or right away after a key.
POLL_SEC = 0.25


class Options:
    def __init__(self):
        self.wh57_json = None
        self.wh57_state = None
        self.events = None
        self.log_json = None
        self.sim = False
        self.have_sim_state = False
        self.sim_state = SIM_QUIET
        self.dump = False
        self.plain = False
        self.ascii = False
        self.selftest = False
        self.swpc = False
        self.from_start = False
        self.cfg = Cfg()
        self.dump_cols = 80
        self.dump_rows = 24


def usage(fp):
    fp.write(
        "%s %s - monochrome RF telemetry & event console\n"
        "usage: %s [options]\n"
        "  --wh57-json <path|->   tail rtl_433 -F json lines (file, FIFO, or stdin)\n"
        "  --wh57-state <path>    poll a WH57 JSON snapshot file\n"
        "  --events <path|->      tail JSONL events (vlf, met, swpc, wh57, sys)\n"
        "  --from-start           read tailed files from the beginning\n"
        "  --sim                  live simulation cycling through all states\n"
        "  --sim-state <s>        lock demo state: quiet | lightning | sid | both\n"
        "  --dump-frame           render one 80x24 frame and exit\n"
        "  --plain                no ANSI escapes (with --dump-frame)\n"
        "  --ascii                ASCII sparklines and trend arrows\n"
        "  --size <CxR>           frame size for --dump-frame (default 80x24)\n"
        "  --lat <deg> --lon <deg>  observer (default 45.44, -122.63 Milwaukie OR)\n"
        "  --alert-km <km>        close-strike alert radius (default 25)\n"
        "  --meteor-mhz <MHz>     meteor pilot label (default 60.309)\n"
        "  --swpc                 poll NOAA SWPC Kp + GOES X-ray every 5 min (background)\n"
        "  --log-json <path>      append confirmed events as JSON lines (daily rotation)\n"
        "  --self-test            run built-in tests\n"
        "  --help                 this help\n"
        "keys: [f] filter  [a] bell  [u] utc/pt  [v] verbose  [c] ack  [q] quit\n"
        "  --sim only: [1] close strike  [2] daytime SID + GOES M  [3] big overdense ping\n"
        % (PROG, VERSION, PROG))


class UsageError(Exception):
    pass


def parse_double(s):
    if not s:
        return None
    try:
        v = float(s)
    except ValueError:
        return None
    if not math.isfinite(v):
        return None
    # reject things float() accepts but strtod would not, like "inf" is already caught
    return v


def parse_args(argv):
    o = Options()
    i = 0
    while i < len(argv):
        a = argv[i]
        val = None

        def need():
            nonlocal i
            if i + 1 >= len(argv):
                sys.stderr.write("%s: %s needs a value\n" % (PROG, a))
                raise UsageError()
            i += 1
            return argv[i]

        if a == "--wh57-json":
            o.wh57_json = need()
        elif a == "--wh57-state":
            o.wh57_state = need()
        elif a == "--events":
            o.events = need()
        elif a == "--log-json":
            o.log_json = need()
        elif a == "--from-start":
            o.from_start = True
        elif a == "--sim":
            o.sim = True
        elif a == "--sim-state":
            val = need()
            o.have_sim_state = True
            table = {"quiet": SIM_QUIET, "lightning": SIM_LIGHTNING, "sid": SIM_SID, "both": SIM_BOTH}
            if val not in table:
                sys.stderr.write("%s: --sim-state must be quiet|lightning|sid|both\n" % PROG)
                raise UsageError()
            o.sim_state = table[val]
        elif a == "--dump-frame":
            o.dump = True
        elif a == "--plain":
            o.plain = True
        elif a == "--ascii":
            o.ascii = True
        elif a == "--self-test":
            o.selftest = True
        elif a == "--swpc":
            o.swpc = True
        elif a in ("--help", "-h"):
            usage(sys.stdout)
            sys.exit(0)
        elif a == "--version":
            print("%s %s" % (PROG, VERSION))
            sys.exit(0)
        elif a == "--lat":
            v = parse_double(need())
            if v is None or abs(v) > 90.0:
                sys.stderr.write("%s: bad --lat\n" % PROG)
                raise UsageError()
            o.cfg.lat = v
        elif a == "--lon":
            v = parse_double(need())
            if v is None or abs(v) > 180.0:
                sys.stderr.write("%s: bad --lon\n" % PROG)
                raise UsageError()
            o.cfg.lon = v
        elif a == "--alert-km":
            v = parse_double(need())
            if v is None or not (1.0 <= v <= 40.0):
                sys.stderr.write("%s: --alert-km must be 1..40\n" % PROG)
                raise UsageError()
            o.cfg.alert_km = v
        elif a == "--meteor-mhz":
            v = parse_double(need())
            if v is None or v <= 0.0 or v > 10000.0:
                sys.stderr.write("%s: bad --meteor-mhz\n" % PROG)
                raise UsageError()
            o.cfg.meteor_mhz = v
        elif a == "--size":
            val = need()
            ok = False
            if "x" in val:
                c, _, r = val.partition("x")
                if c.isdigit() and r.isdigit():
                    cc, rr = int(c), int(r)
                    if 20 <= cc <= 1000 and 4 <= rr <= 500:
                        o.dump_cols, o.dump_rows = cc, rr
                        ok = True
            if not ok:
                sys.stderr.write("%s: --size must be COLSxROWS (e.g. 80x24)\n" % PROG)
                raise UsageError()
        else:
            sys.stderr.write("%s: unknown option '%s'\n" % (PROG, a))
            usage(sys.stderr)
            raise UsageError()
        i += 1
    return o


def demo_now(m, real_now):
    """Scenario clock for locked demo states so "ago" values match the mockups."""
    if m not in (SIM_QUIET, SIM_LIGHTNING, SIM_SID, SIM_BOTH):
        return real_now
    h, mi, se = {SIM_QUIET: (1, 59, 0), SIM_LIGHTNING: (2, 16, 22)}.get(m, (12, 14, 0))
    lt = time.localtime(real_now)
    t = int(time.mktime((lt.tm_year, lt.tm_mon, lt.tm_mday, h, mi, se, 0, 0, -1)))
    if t > real_now:
        t -= 86400
    return t


def attach_logger(o, s):
    if o.log_json:
        s.jlog = JsonLogger(o.log_json)


# ---------------- interactive console (curses) ----------------
_quit = False


def _on_term(signum, frame):
    global _quit
    _quit = True


def _setup_stdin_for_curses():
    """If stdin carries data (--events - / --wh57-json -), keep that pipe as the
    data fd and point fd 0 at the controlling terminal so curses reads keys
    from there.  Returns the data fd, or None if stdin is the keyboard."""
    if os.isatty(0):
        return None
    data_fd = os.dup(0)
    try:
        tty = os.open("/dev/tty", os.O_RDWR | os.O_CLOEXEC)
    except OSError:
        return data_fd
    os.dup2(tty, 0)
    os.close(tty)
    return data_fd


def run_interactive(o):
    import curses

    global _quit
    st = State(o.cfg)
    attach_logger(o, st)
    v = ui.View()
    v.ascii = o.ascii

    mode = o.sim_state if o.have_sim_state else (SIM_LIVE if o.sim else SIM_QUIET)
    simming = o.sim or o.have_sim_state
    locked = o.have_sim_state
    real_now = int(time.time())
    frozen = demo_now(mode, real_now) if locked else real_now
    if simming:
        sim.sim_seed(st, mode, frozen if locked else real_now)
    else:
        physics.log(st, real_now, physics.TAG_SYS, physics.SEV_NORMAL, False, "%s %s started" % (PROG, VERSION))

    data_fd = None
    if not sys.stdout.isatty():
        sys.stderr.write("%s: stdout is not a terminal (use --dump-frame)\n" % PROG)
        return 1
    if (o.events == "-" or o.wh57_json == "-"):
        data_fd = _setup_stdin_for_curses()

    tj = ingest.Tail(o.wh57_json, o.from_start, False) if o.wh57_json else None
    ts = ingest.Tail(o.wh57_state, True, True) if o.wh57_state else None
    te = ingest.Tail(o.events, o.from_start, False) if o.events else None
    if data_fd is not None:
        for tl in (tj, te):
            if tl is not None and tl.is_stdin:
                tl.fd = data_fd
    sw = None
    if o.swpc:
        import swpc as swpc_mod
        sw = swpc_mod.Swpc()

    locale.setlocale(locale.LC_ALL, "")
    for sig in (signal.SIGTERM, signal.SIGHUP):
        signal.signal(sig, _on_term)
    signal.signal(signal.SIGPIPE, signal.SIG_IGN)

    interrupted = False
    scr = curses.initscr()
    try:
        curses.noecho()
        curses.cbreak()
        scr.keypad(True)
        try:
            curses.curs_set(0)
        except curses.error:
            pass
        scr.timeout(0)
        attrs = {
            SEV_DIM: curses.A_DIM,
            SEV_BOLD: curses.A_BOLD,
            SEV_INVERT: curses.A_REVERSE,
        }
        tick = 0
        last_serial = st.alert_serial
        last_sec = None
        dirty = True
        while not _quit:
            real_now = int(time.time())
            now = frozen if locked else real_now
            got = 0
            if tj:
                got += tj.poll(lambda line: ingest.ingest_wh57_line(st, line, now))
            if ts:
                got += ts.poll(lambda line: ingest.ingest_wh57_line(st, line, now))
            if te:
                got += te.poll(lambda line: ingest.ingest_event_line(st, line, now))
            if got > 0:
                dirty = True
            if sw is not None and sw.apply(st, now):
                dirty = True

            # keys (non-blocking)
            while True:
                try:
                    k = scr.get_wch()
                except curses.error:
                    break
                if k == curses.KEY_RESIZE:
                    dirty = True
                    scr.clear()
                    continue
                if isinstance(k, str):
                    ch = k
                else:
                    continue
                if ch in ("q", "Q", "\x03"):
                    _quit = True
                elif ch == "f":
                    v.filter = (v.filter + 1) % ui.FILT_COUNT
                elif ch == "a":
                    v.bell = not v.bell
                elif ch == "u":
                    v.show_utc = not v.show_utc
                elif ch == "v":
                    v.verbose = not v.verbose
                elif simming and ch in ("1", "2", "3"):
                    sim.sim_inject(st, now, int(ch))
                elif ch == "c":
                    st.wh.alert = False
                    if st.sid.active:
                        physics.sid_release(st, now)
                        physics.log(st, now, physics.TAG_SYS, physics.SEV_NORMAL, False, "SID alert acknowledged")
                dirty = True
            if _quit:
                break

            if real_now != last_sec:
                last_sec = real_now
                tick += 1
                if simming and not locked and mode == SIM_LIVE:
                    sim.sim_step(st, now, tick)
                physics.sid_tick(st, now)
                physics.lightning_tick(st, now)
                dirty = True
            if st.alert_serial != last_serial:
                if v.bell:
                    curses.beep()
                last_serial = st.alert_serial
                dirty = True

            if dirty:
                rows, cols = scr.getmaxyx()
                v.cols, v.rows = cols, rows
                v.now = now
                lines = ui.render(st, v)
                scr.erase()
                for y, (txt, sev) in enumerate(lines):
                    if y >= rows:
                        break
                    attr = attrs.get(sev, curses.A_NORMAL)
                    # never write the bottom-right cell: that would scroll the screen
                    limit = cols - 1 if y == rows - 1 else cols
                    try:
                        scr.addnstr(y, 0, txt, max(0, limit), attr)
                        if sev == SEV_INVERT and ui.display_width(txt) < limit:
                            scr.addnstr(y, ui.display_width(txt), " " * (limit - ui.display_width(txt)),
                                        max(0, limit - ui.display_width(txt)), attr)
                    except curses.error:
                        pass
                scr.refresh()
                dirty = False

            # sleep until input arrives or the poll interval ends (no busy loop)
            fds = []
            try:
                fds.append(sys.stdin.fileno())
            except (OSError, ValueError):
                pass
            for tl in (tj, ts, te):
                if tl is not None and tl.fileno() is not None and not tl.is_stdin:
                    fds.append(tl.fileno())
            try:
                r, _, _ = select.select(fds, [], [], POLL_SEC)
            except (OSError, ValueError):
                time.sleep(POLL_SEC)
                continue
            if r and fds and fds[0] in r:
                # a key is waiting; the next get_wch loop picks it up.
                # If stdin closed, avoid spinning.
                pass
    except KeyboardInterrupt:
        interrupted = True
    finally:
        try:
            curses.curs_set(1)
        except curses.error:
            pass
        curses.nocbreak()
        curses.echo()
        curses.endwin()
        for tl in (tj, ts, te):
            if tl is not None:
                tl.close()
        if sw is not None:
            sw.close()
    return 130 if interrupted else 0


def run_dump(o):
    st = State(o.cfg)
    attach_logger(o, st)
    mode = o.sim_state if o.have_sim_state else SIM_QUIET
    real_now = int(time.time())
    seed_now = demo_now(SIM_QUIET, real_now) if mode == SIM_LIVE else demo_now(mode, real_now)
    sim.sim_seed(st, mode, seed_now)
    v = ui.View()
    v.ascii = o.ascii
    v.plain = o.plain
    v.cols = o.dump_cols
    v.rows = o.dump_rows
    v.now = seed_now
    physics.lightning_tick(st, v.now)
    sys.stdout.write(ui.render_ansi(st, v) + "\n")
    return 0


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    try:
        o = parse_args(argv)
    except UsageError:
        return 2
    if o.selftest:
        import selftest
        return selftest.run()
    if o.dump:
        return run_dump(o)
    return run_interactive(o)
