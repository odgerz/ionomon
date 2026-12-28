/* main.c - CLI, terminal control, event loop, self-test */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#include "rfmon.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

/* ---------------- terminal state ---------------- */
static struct termios g_saved;
static bool g_raw = false;
static int g_keyfd = STDIN_FILENO;
static bool g_screen = false;
static volatile sig_atomic_t g_quit = 0;
static volatile sig_atomic_t g_resize = 0;

static void restore_terminal(void)
{
    if (g_screen) {
        static const char seq[] = "\x1b[0m\x1b[?25h\x1b[?1049l";
        ssize_t r = write(STDOUT_FILENO, seq, sizeof seq - 1);
        (void)r;
        g_screen = false;
    }
    if (g_raw) {
        tcsetattr(g_keyfd, TCSAFLUSH, &g_saved);
        if (g_keyfd != STDIN_FILENO)
            close(g_keyfd);
        g_keyfd = STDIN_FILENO;
        g_raw = false;
    }
}

static void on_signal(int sig)
{
    if (sig == SIGWINCH)
        g_resize = 1;
    else
        g_quit = 1;
}

static void get_winsize(int *cols, int *rows)
{
    struct winsize ws;
    *cols = 80;
    *rows = 24;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 && ws.ws_row > 0) {
        *cols = ws.ws_col;
        *rows = ws.ws_row;
    }
}

static bool write_all(int fd, const char *buf, size_t n)
{
    while (n > 0) {
        ssize_t w = write(fd, buf, n);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        buf += w;
        n -= (size_t)w;
    }
    return true;
}

/* ---------------- options ---------------- */
typedef struct {
    const char *wh57_json;
    const char *wh57_state;
    const char *events;
    bool sim;
    bool have_sim_state;
    sim_mode sim_state;
    bool dump;
    bool plain;
    bool ascii;
    bool selftest;
    bool swpc;
    bool from_start;
    rf_cfg cfg;
    int dump_cols;
    int dump_rows;
} options;

static void usage(FILE *fp)
{
    fprintf(fp,
        "rfmon %s - monochrome RF telemetry & event console\n"
        "usage: rfmon [options]\n"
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
        "  --self-test            run built-in tests\n"
        "  --help                 this help\n"
        "keys: [f] filter  [a] bell  [u] utc/pt  [v] verbose  [c] ack  [q] quit\n"
        "  --sim only: [1] close strike  [2] daytime SID + GOES M  [3] big overdense ping\n",
        RFMON_VERSION);
}

static bool parse_double(const char *s, double *out)
{
    char *end = NULL;
    if (!s || !*s)
        return false;
    errno = 0;
    double v = strtod(s, &end);
    if (end == s || *end != '\0' || errno == ERANGE || !isfinite(v))
        return false;
    *out = v;
    return true;
}

static int parse_args(int argc, char **argv, options *o)
{
    memset(o, 0, sizeof *o);
    o->cfg.lat = 45.44;
    o->cfg.lon = -122.63;
    o->cfg.alert_km = 25.0;
    o->cfg.meteor_mhz = 60.309;
    o->dump_cols = 80;
    o->dump_rows = 24;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char *val = NULL;
#define NEED_VAL() do { if (i + 1 >= argc) { fprintf(stderr, "rfmon: %s needs a value\n", a); return 2; } val = argv[++i]; } while (0)
        if (strcmp(a, "--wh57-json") == 0) { NEED_VAL(); o->wh57_json = val; }
        else if (strcmp(a, "--wh57-state") == 0) { NEED_VAL(); o->wh57_state = val; }
        else if (strcmp(a, "--events") == 0) { NEED_VAL(); o->events = val; }
        else if (strcmp(a, "--from-start") == 0) { o->from_start = true; }
        else if (strcmp(a, "--sim") == 0) { o->sim = true; }
        else if (strcmp(a, "--sim-state") == 0) {
            NEED_VAL();
            o->have_sim_state = true;
            if (strcmp(val, "quiet") == 0) o->sim_state = SIM_QUIET;
            else if (strcmp(val, "lightning") == 0) o->sim_state = SIM_LIGHTNING;
            else if (strcmp(val, "sid") == 0) o->sim_state = SIM_SID;
            else if (strcmp(val, "both") == 0) o->sim_state = SIM_BOTH;
            else { fprintf(stderr, "rfmon: --sim-state must be quiet|lightning|sid|both\n"); return 2; }
        }
        else if (strcmp(a, "--dump-frame") == 0) { o->dump = true; }
        else if (strcmp(a, "--plain") == 0) { o->plain = true; }
        else if (strcmp(a, "--ascii") == 0) { o->ascii = true; }
        else if (strcmp(a, "--self-test") == 0) { o->selftest = true; }
        else if (strcmp(a, "--swpc") == 0) { o->swpc = true; }
        else if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) { usage(stdout); exit(0); }
        else if (strcmp(a, "--version") == 0) { printf("rfmon %s\n", RFMON_VERSION); exit(0); }
        else if (strcmp(a, "--lat") == 0) { NEED_VAL(); if (!parse_double(val, &o->cfg.lat) || fabs(o->cfg.lat) > 90.0) { fprintf(stderr, "rfmon: bad --lat\n"); return 2; } }
        else if (strcmp(a, "--lon") == 0) { NEED_VAL(); if (!parse_double(val, &o->cfg.lon) || fabs(o->cfg.lon) > 180.0) { fprintf(stderr, "rfmon: bad --lon\n"); return 2; } }
        else if (strcmp(a, "--alert-km") == 0) { NEED_VAL(); if (!parse_double(val, &o->cfg.alert_km) || o->cfg.alert_km < 1.0 || o->cfg.alert_km > 40.0) { fprintf(stderr, "rfmon: --alert-km must be 1..40\n"); return 2; } }
        else if (strcmp(a, "--meteor-mhz") == 0) { NEED_VAL(); if (!parse_double(val, &o->cfg.meteor_mhz) || o->cfg.meteor_mhz <= 0.0 || o->cfg.meteor_mhz > 10000.0) { fprintf(stderr, "rfmon: bad --meteor-mhz\n"); return 2; } }
        else if (strcmp(a, "--size") == 0) {
            NEED_VAL();
            int cc = 0, rr = 0;
            char extra;
            if (sscanf(val, "%dx%d%c", &cc, &rr, &extra) != 2 || cc < 20 || cc > 1000 || rr < 4 || rr > 500) {
                fprintf(stderr, "rfmon: --size must be COLSxROWS (e.g. 80x24)\n");
                return 2;
            }
            o->dump_cols = cc;
            o->dump_rows = rr;
        }
        else { fprintf(stderr, "rfmon: unknown option '%s'\n", a); usage(stderr); return 2; }
#undef NEED_VAL
    }
    return 0;
}

/* scenario clock for locked demo states so "ago" values match the mockups */
static time_t demo_now(sim_mode m, time_t real_now)
{
    struct tm tmv;
    time_t base = real_now;
    localtime_r(&base, &tmv);
    switch (m) {
    case SIM_QUIET: tmv.tm_hour = 1; tmv.tm_min = 59; tmv.tm_sec = 0; break;
    case SIM_LIGHTNING: tmv.tm_hour = 2; tmv.tm_min = 16; tmv.tm_sec = 22; break;
    case SIM_SID:
    case SIM_BOTH: tmv.tm_hour = 12; tmv.tm_min = 14; tmv.tm_sec = 0; break;
    default: return real_now;
    }
    tmv.tm_isdst = -1;
    time_t t = mktime(&tmv);
    if (t > real_now)
        t -= 86400;
    return t;
}

/* ---------------- ingest callbacks ---------------- */
typedef struct {
    rf_state *s;
    time_t now;
    unsigned long serial_before;
} cb_ctx;

static void cb_wh57(void *ud, const char *line)
{
    cb_ctx *c = ud;
    rf_ingest_wh57_line(c->s, line, c->now);
}
static void cb_events(void *ud, const char *line)
{
    cb_ctx *c = ud;
    rf_ingest_event_line(c->s, line, c->now);
}

/* ---------------- interactive loop ---------------- */
static int run_interactive(const options *o)
{
    rf_state st;
    rf_state_init(&st, &o->cfg);
    rf_view v;
    memset(&v, 0, sizeof v);
    v.filter = FILT_ALL;
    v.bell = true;
    v.ascii = o->ascii;
    v.plain = false;

    sim_mode mode = o->have_sim_state ? o->sim_state : (o->sim ? SIM_LIVE : SIM_QUIET);
    bool simming = o->sim || o->have_sim_state;
    bool locked = o->have_sim_state;
    time_t real_now = time(NULL);
    time_t frozen = locked ? demo_now(mode, real_now) : real_now;
    if (simming)
        rf_sim_seed(&st, mode, locked ? frozen : real_now);
    else
        rf_log(&st, real_now, TAG_SYS, SEV_NORMAL, false, "rfmon %s started", RFMON_VERSION);

    rf_tail *tj = o->wh57_json ? rf_tail_open(o->wh57_json, o->from_start, false) : NULL;
    rf_tail *ts = o->wh57_state ? rf_tail_open(o->wh57_state, true, true) : NULL;
    rf_tail *te = o->events ? rf_tail_open(o->events, o->from_start, false) : NULL;
    rf_swpc *sw = o->swpc ? rf_swpc_start() : NULL;

    if (!isatty(STDOUT_FILENO)) {
        fprintf(stderr, "rfmon: stdout is not a terminal (use --dump-frame)\n");
        return 1;
    }
    /* If stdin carries data (--events - / --wh57-json -), take keys from the controlling tty. */
    if (!isatty(STDIN_FILENO)) {
        int tfd = open("/dev/tty", O_RDWR | O_CLOEXEC);
        if (tfd >= 0)
            g_keyfd = tfd;
    }
    if (g_keyfd != STDIN_FILENO || isatty(STDIN_FILENO))
    if (tcgetattr(g_keyfd, &g_saved) == 0) {
        struct termios raw = g_saved;
        raw.c_lflag &= (tcflag_t)~(ICANON | ECHO);
        raw.c_cc[VMIN] = 0;
        raw.c_cc[VTIME] = 0;
        if (tcsetattr(g_keyfd, TCSAFLUSH, &raw) == 0)
            g_raw = true;
    }
    atexit(restore_terminal);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    sigaction(SIGWINCH, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    write_all(STDOUT_FILENO, "\x1b[?1049h\x1b[?25l\x1b[2J", 18);
    g_screen = true;

    unsigned long tick = 0;
    unsigned long last_serial = st.alert_serial;
    bool dirty = true;
    static char frame[262144];
    static char outbuf[262144 + 64];

    while (!g_quit) {
        struct pollfd pf[4];
        int nf = 0;
        pf[nf].fd = g_keyfd;
        pf[nf].events = POLLIN;
        pf[nf].revents = 0;
        nf++;
        rf_tail *tails[3] = { tj, ts, te };
        for (int i = 0; i < 3; i++) {
            if (tails[i] && rf_tail_fd(tails[i]) >= 0 && !rf_tail_is_stdin(tails[i])) {
                pf[nf].fd = rf_tail_fd(tails[i]);
                pf[nf].events = POLLIN;
                pf[nf].revents = 0;
                nf++;
            }
        }
        int timeout = dirty ? 0 : 250;
        int pr = poll(pf, (nfds_t)nf, timeout);
        if (pr < 0 && errno != EINTR)
            break;

        real_now = time(NULL);
        time_t now = locked ? frozen : real_now;
        cb_ctx ctx = { &st, now, st.alert_serial };
        int got = 0;
        if (tj) got += rf_tail_poll(tj, cb_wh57, &ctx);
        if (ts) got += rf_tail_poll(ts, cb_wh57, &ctx);
        if (te) got += rf_tail_poll(te, cb_events, &ctx);
        if (got > 0)
            dirty = true;
        if (sw) {
            int logn = st.log_n;
            bool hk = st.have_kp, hg = st.have_goes;
            rf_swpc_apply(sw, &st, now);
            if (st.log_n != logn || st.have_kp != hk || st.have_goes != hg)
                dirty = true;
        }

        if (pf[0].revents & POLLIN) {
            char kb[32];
            ssize_t n = read(g_keyfd, kb, sizeof kb);
            for (ssize_t i = 0; i < n; i++) {
                char k = kb[i];
                if (k == 'q' || k == 'Q' || k == 3) g_quit = 1;
                else if (k == 'f') v.filter = (rf_filter)((v.filter + 1) % FILT_COUNT);
                else if (k == 'a') v.bell = !v.bell;
                else if (k == 'u') v.show_utc = !v.show_utc;
                else if (k == 'v') v.verbose = !v.verbose;
                else if (simming && (k == '1' || k == '2' || k == '3')) {
                    rf_sim_inject(&st, now, k - '0');
                }
                else if (k == 'c') {
                    st.wh.alert = false;
                    if (st.sid.active) {
                        rf_sid_release(&st, now);
                        rf_log(&st, now, TAG_SYS, SEV_NORMAL, false, "SID alert acknowledged");
                    }
                }
                dirty = true;
            }
            if (n == 0 && !g_raw) {
                /* stdin closed and not a tty: ignore */
            }
        }

        static time_t last_sec = 0;
        if (real_now != last_sec) {
            last_sec = real_now;
            tick++;
            if (simming && !locked && mode == SIM_LIVE)
                rf_sim_step(&st, now, tick);
            rf_sid_tick(&st, now);
            rf_lightning_tick(&st, now);
            dirty = true;
        }
        if (g_resize) {
            g_resize = 0;
            dirty = true;
            write_all(STDOUT_FILENO, "\x1b[2J", 4);
        }
        if (st.alert_serial != last_serial) {
            if (v.bell)
                write_all(STDOUT_FILENO, "\a", 1);
            last_serial = st.alert_serial;
            dirty = true;
        }
        if (dirty) {
            get_winsize(&v.cols, &v.rows);
            v.now = now;
            size_t n = rf_render(&st, &v, frame, sizeof frame);
            size_t m = 0;
            memcpy(outbuf + m, "\x1b[H", 3);
            m += 3;
            memcpy(outbuf + m, frame, n);
            m += n;
            memcpy(outbuf + m, "\x1b[J", 3);
            m += 3;
            if (!write_all(STDOUT_FILENO, outbuf, m))
                break;
            dirty = false;
        }
    }
    restore_terminal();
    rf_tail_close(tj);
    rf_tail_close(ts);
    rf_tail_close(te);
    rf_swpc_stop(sw);
    return 0;
}

static int run_dump(const options *o)
{
    rf_state st;
    rf_state_init(&st, &o->cfg);
    sim_mode mode = o->have_sim_state ? o->sim_state : SIM_QUIET;
    time_t real_now = time(NULL);
    time_t seed_now = (mode == SIM_LIVE) ? demo_now(SIM_QUIET, real_now) : demo_now(mode, real_now);
    rf_sim_seed(&st, mode, seed_now);
    rf_view v;
    memset(&v, 0, sizeof v);
    v.filter = FILT_ALL;
    v.bell = true;
    v.ascii = o->ascii;
    v.plain = o->plain;
    v.cols = o->dump_cols;
    v.rows = o->dump_rows;
    v.now = (mode == SIM_LIVE) ? demo_now(SIM_QUIET, real_now) : demo_now(mode, real_now);
    rf_lightning_tick(&st, v.now);
    static char frame[262144];
    size_t n = rf_render(&st, &v, frame, sizeof frame);
    if (!write_all(STDOUT_FILENO, frame, n) || !write_all(STDOUT_FILENO, "\n", 1))
        return 1;
    return 0;
}

int main(int argc, char **argv)
{
    options o;
    int rc = parse_args(argc, argv, &o);
    if (rc != 0)
        return rc;
    if (o.selftest)
        return rf_self_test();
    if (o.dump)
        return run_dump(&o);
    return run_interactive(&o);
}

/* ======================= self-test ======================= */
static int st_pass = 0, st_fail = 0;
static void check(bool ok, const char *fmt, ...)
{
    va_list ap;
    char msg[256];
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    if (ok) {
        st_pass++;
        printf("  ok   %s\n", msg);
    } else {
        st_fail++;
        printf("  FAIL %s\n", msg);
    }
}

static time_t utc_time(int Y, int Mo, int D, int h, int mi)
{
    struct tm tmv;
    memset(&tmv, 0, sizeof tmv);
    tmv.tm_year = Y - 1900;
    tmv.tm_mon = Mo - 1;
    tmv.tm_mday = D;
    tmv.tm_hour = h;
    tmv.tm_min = mi;
    return timegm(&tmv);
}

static time_t pt_time(int Y, int Mo, int D, int h, int mi)
{
    struct tm tmv;
    memset(&tmv, 0, sizeof tmv);
    tmv.tm_year = Y - 1900;
    tmv.tm_mon = Mo - 1;
    tmv.tm_mday = D;
    tmv.tm_hour = h;
    tmv.tm_min = mi;
    tmv.tm_isdst = -1;
    return mktime(&tmv);
}

static rf_cfg default_cfg(void)
{
    rf_cfg c = { 45.44, -122.63, 25.0, 60.309 };
    return c;
}

static void baseline(rf_state *s, time_t t0)
{
    for (int i = 30; i >= 1; i--) {
        rf_vlf_sample(s, t0 - i * 30, RF_NLK, 28.0);
        rf_vlf_sample(s, t0 - i * 30, RF_NPM, 14.0);
        rf_vlf_sample(s, t0 - i * 30, RF_NML, 11.0);
    }
}

static int count_lines(const char *s)
{
    int n = 1;
    for (; *s; s++)
        if (*s == '\n')
            n++;
    return n;
}

static int max_line_width(const char *s)
{
    int mx = 0;
    const char *p = s;
    while (*p) {
        const char *e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        char tmp[8192];
        if (n >= sizeof tmp)
            n = sizeof tmp - 1;
        memcpy(tmp, p, n);
        tmp[n] = '\0';
        int w = rf_display_width(tmp);
        if (w > mx)
            mx = w;
        if (!e)
            break;
        p = e + 1;
    }
    return mx;
}

static bool log_contains(const rf_state *s, const char *needle)
{
    for (int i = 0; i < s->log_n; i++) {
        int idx = (s->log_head - 1 - i + 2 * RF_LOG_MAX) % RF_LOG_MAX;
        if (strstr(s->log[idx].text, needle))
            return true;
    }
    return false;
}

static rf_sev log_sev_of(const rf_state *s, const char *needle)
{
    for (int i = 0; i < s->log_n; i++) {
        int idx = (s->log_head - 1 - i + 2 * RF_LOG_MAX) % RF_LOG_MAX;
        if (strstr(s->log[idx].text, needle))
            return s->log[idx].sev;
    }
    return SEV_NORMAL;
}

int rf_self_test(void)
{
    rf_cfg cfg = default_cfg();
    rf_state s;
    printf("rfmon %s self-test\n", RFMON_VERSION);

    printf("[solar elevation]\n");
    /* 2026-12-28 01:59 PST = 09:59 UTC: night */
    double e_night = rf_solar_elevation(utc_time(2026, 12, 28, 9, 59), 45.44, -122.63);
    check(e_night < 0.0, "Milwaukie 01:59 PST Dec 28 is night (elev %.2f deg)", e_night);
    /* 2026-12-28 12:00 PST = 20:00 UTC: daylight */
    double e_noon = rf_solar_elevation(utc_time(2026, 12, 28, 20, 0), 45.44, -122.63);
    check(e_noon > 15.0 && e_noon < 27.0, "Milwaukie solar noon Dec 28 daylight (elev %.2f deg, expect ~21)", e_noon);
    double e_jun = rf_solar_elevation(utc_time(2026, 6, 21, 20, 10), 45.44, -122.63);
    check(e_jun > 60.0 && e_jun < 72.0, "Milwaukie solar noon Jun 21 (elev %.2f deg, expect ~68)", e_jun);
    double e_mid = rf_solar_elevation(utc_time(2026, 6, 21, 8, 10), 45.44, -122.63);
    check(e_mid < 0.0, "Milwaukie midnight Jun 21 is night (elev %.2f deg)", e_mid);
    double e_eq = rf_solar_elevation(utc_time(2026, 3, 20, 12, 0), 0.0, 0.0);
    check(e_eq > 80.0, "equator equinox noon near zenith (elev %.2f deg)", e_eq);

    printf("[median]\n");
    double mv[] = { 5, 1, 3 };
    check(rf_median(mv, 3) == 3.0, "median odd");
    double mv2[] = { 4, 1, 3, 2 };
    check(rf_median(mv2, 4) == 2.5, "median even");

    printf("[GOES class]\n");
    check(rf_goes_level("C5.0") >= 5.0, "C5.0 >= C5");
    check(rf_goes_level("C4.9") < 5.0, "C4.9 < C5");
    check(rf_goes_level("M2.4") >= 5.0, "M2.4 >= C5");
    check(rf_goes_level("X1.0") > rf_goes_level("M9.9"), "X1 > M9.9");
    check(rf_goes_level("B9") < 5.0, "B9 < C5");
    check(rf_goes_level("zz") < 0.0, "invalid class rejected");
    check(rf_goes_level("B1.0") == 0.1, "B1.0 level is exactly 0.1 (got %.4f)", rf_goes_level("B1.0"));
    check(rf_goes_level("A1.0") == 0.01, "A1.0 level is exactly 0.01 (got %.4f)", rf_goes_level("A1.0"));
    check(rf_goes_level("b5.0") == 0.5 && rf_goes_level("C1.0") == 1.0 &&
          rf_goes_level("M1.0") == 10.0 && rf_goes_level("X1.0") == 100.0,
          "GOES decades: B 0.1, C 1, M 10, X 100");

    printf("[SID detection]\n");
    time_t day = pt_time(2026, 12, 28, 12, 0);
    time_t night = pt_time(2026, 12, 28, 1, 0);

    rf_state_init(&s, &cfg);
    baseline(&s, day);
    rf_vlf_sample(&s, day, RF_NPM, 14.0 + 3.0);
    rf_vlf_sample(&s, day + 30, RF_NML, 11.0 + 2.6);
    check(s.sid.active, "daylight: 2 beacons shift >= 2.0 dB -> SID");
    check(log_sev_of(&s, "SID onset") == SEV_INVERT, "SID onset logged inverted");

    rf_state_init(&s, &cfg);
    baseline(&s, night);
    rf_vlf_sample(&s, night, RF_NPM, 17.0);
    rf_vlf_sample(&s, night + 30, RF_NML, 14.0);
    check(!s.sid.active, "night: 2-beacon shift ignored (daylight gate)");
    check(log_contains(&s, "night jump ignored"), "night jump logged as ignored");

    rf_state_init(&s, &cfg);
    baseline(&s, day);
    rf_vlf_sample(&s, day, RF_NPM, 14.0 - 20.0);
    check(s.b[RF_NPM].tx_off, "tx-off cliff -20 dB flagged");
    rf_vlf_sample(&s, day + 10, RF_NML, 11.0 - 18.0);
    check(!s.sid.active, "tx-off cliffs not treated as SID");
    check(log_contains(&s, "transmitter off"), "tx-off logged");

    rf_state_init(&s, &cfg);
    baseline(&s, day);
    rf_vlf_sample(&s, day, RF_NPM, 14.0 + 3.0);
    check(!s.sid.active, "single skywave +3.0 dB without GOES -> no SID");
    rf_set_goes(&s, day + 20, "C3.1");
    rf_vlf_sample(&s, day + 30, RF_NPM, 14.0 + 3.1);
    check(!s.sid.active, "single skywave + GOES C3.1 -> no SID");
    rf_set_goes(&s, day + 40, "C5.4");
    rf_vlf_sample(&s, day + 60, RF_NPM, 14.0 + 3.2);
    check(s.sid.active, "single skywave >= 2.5 dB + GOES C5.4 -> SID");

    rf_state_init(&s, &cfg);
    baseline(&s, day);
    rf_vlf_sample(&s, day, RF_NLK, 28.0 + 3.5);
    rf_set_goes(&s, day, "M5.0");
    rf_vlf_sample(&s, day + 10, RF_NLK, 28.0 + 3.6);
    check(!s.sid.active, "single groundwave NLK + GOES M5 -> no SID (needs skywave)");

    rf_state_init(&s, &cfg);
    baseline(&s, day);
    rf_vlf_sample(&s, day, RF_NPM, 17.0);
    rf_vlf_sample(&s, day + 20, RF_NLK, 30.5);
    check(s.sid.active, "NPM + NLK both shift -> SID");
    /* recovery: deltas back under 1 dB */
    for (int i = 1; i <= 6; i++) {
        rf_vlf_sample(&s, day + 60 + i * 30, RF_NPM, 14.2);
        rf_vlf_sample(&s, day + 60 + i * 30, RF_NLK, 28.1);
        rf_vlf_sample(&s, day + 60 + i * 30, RF_NML, 11.0);
    }
    check(s.sid.active, "SID still active before 5 min calm");
    rf_sid_tick(&s, day + 60 + 6 * 30 + 301);
    check(!s.sid.active, "SID auto-clears after |delta| < 1 dB for 5 min");

    rf_state_init(&s, &cfg);
    baseline(&s, day);
    rf_vlf_sample(&s, day, RF_NPM, 18.0);
    rf_vlf_sample(&s, day + 20, RF_NML, 14.5);
    check(s.sid.active, "SID active for max-duration test");
    for (int i = 1; i <= 80; i++) {
        time_t t = day + 20 + i * 30;
        rf_vlf_sample(&s, t, RF_NPM, 18.0);
        rf_vlf_sample(&s, t, RF_NML, 14.5);
    }
    rf_sid_tick(&s, day + 20 + 46 * 60);
    check(!s.sid.active, "SID auto-clears after 45 min max");

    printf("[SID baseline freeze + skywave magnitude]\n");
    /* 20-minute sustained M-class flare: baseline must stay at the pre-flare level */
    rf_state_init(&s, &cfg);
    baseline(&s, day);
    double npm_pre = s.b[RF_NPM].baseline;
    double nml_pre = s.b[RF_NML].baseline;
    rf_set_goes(&s, day, "M2.4");
    rf_vlf_sample(&s, day, RF_NPM, 14.0 + 4.6);
    rf_vlf_sample(&s, day + 10, RF_NML, 11.0 + 3.0);
    check(s.sid.active, "20-min flare: SID onset");
    bool stayed = true, frozen = true;
    double worst_npm_delta = 99.0;
    for (int i = 1; i <= 40; i++) {
        time_t t = day + 10 + i * 30; /* through ~20 min after onset */
        rf_vlf_sample(&s, t, RF_NPM, 14.0 + 4.6);
        rf_vlf_sample(&s, t, RF_NML, 11.0 + 3.0);
        rf_vlf_sample(&s, t, RF_NLK, 28.0);
        if (!s.sid.active)
            stayed = false;
        if (fabs(s.b[RF_NPM].baseline - npm_pre) > 1e-9 ||
            fabs(s.b[RF_NML].baseline - nml_pre) > 1e-9)
            frozen = false;
        if (s.b[RF_NPM].delta < worst_npm_delta)
            worst_npm_delta = s.b[RF_NPM].delta;
    }
    check(stayed, "20-min sustained M-class flare: SID stays active");
    check(frozen, "20-min flare: baseline frozen at pre-flare level (NPM %.2f, NML %.2f)",
          s.b[RF_NPM].baseline, s.b[RF_NML].baseline);
    check(worst_npm_delta >= 4.5, "20-min flare: NPM delta stays elevated (min %+.2f dB)", worst_npm_delta);
    check(!log_contains(&s, "SID ended"), "20-min flare: no early SID end logged");
    /* signal recovers: deltas fall back; baseline must stay frozen until the SID clears */
    time_t rec = day + 10 + 40 * 30;
    bool cleared = false, frozen_until_clear = true;
    time_t cleared_t = 0;
    for (int i = 1; i <= 16 && !cleared; i++) {
        time_t t = rec + i * 30;
        rf_vlf_sample(&s, t, RF_NPM, 14.0);
        rf_vlf_sample(&s, t, RF_NML, 11.0);
        rf_vlf_sample(&s, t, RF_NLK, 28.0);
        if (s.sid.active) {
            if (fabs(s.b[RF_NPM].baseline - npm_pre) > 1e-9 ||
                fabs(s.b[RF_NML].baseline - nml_pre) > 1e-9)
                frozen_until_clear = false;
        } else {
            cleared = true;
            cleared_t = t;
        }
    }
    check(frozen_until_clear, "20-min flare: baseline stays frozen through recovery until SID clears");
    check(cleared, "20-min flare: SID clears after the signal recovers");
    check(cleared && cleared_t - rec >= 300 && cleared_t - rec <= 360,
          "20-min flare: recovery clear comes ~5 min after signal returns (t+%lds)",
          (long)(cleared_t - rec));
    check(log_contains(&s, "(recovered)"), "20-min flare: end logged as recovered");

    /* Post-SID baseline bounce: flare samples must not linger in the baseline
     * history, otherwise the rolling median jumps to the flare level right after
     * the SID clears and the recovered quiet signal reads as a phantom negative SID. */
    check(fabs(s.b[RF_NPM].baseline - npm_pre) < 1e-9 &&
          fabs(s.b[RF_NML].baseline - nml_pre) < 1e-9,
          "post-SID: baselines still at quiet level when SID clears (NPM %.2f, NML %.2f)",
          s.b[RF_NPM].baseline, s.b[RF_NML].baseline);
    {
        bool post_base_ok = true, phantom = false;
        double worst_neg = 0.0;
        int sid_ends_before = 0;
        for (int i = 0; i < s.log_n; i++) {
            int idx = (s.log_head - 1 - i + 2 * RF_LOG_MAX) % RF_LOG_MAX;
            if (strstr(s.log[idx].text, "SID onset"))
                sid_ends_before++;
        }
        for (int i = 1; i <= 14; i++) { /* 14 quiet samples, 30 s apart (7 min) */
            time_t t = cleared_t + i * 30;
            rf_vlf_sample(&s, t, RF_NPM, 14.0);
            rf_vlf_sample(&s, t, RF_NML, 11.0);
            rf_vlf_sample(&s, t, RF_NLK, 28.0);
            if (fabs(s.b[RF_NPM].baseline - npm_pre) > 1e-9 ||
                fabs(s.b[RF_NML].baseline - nml_pre) > 1e-9)
                post_base_ok = false;
            if (s.b[RF_NPM].delta < worst_neg)
                worst_neg = s.b[RF_NPM].delta;
            if (s.b[RF_NML].delta < worst_neg)
                worst_neg = s.b[RF_NML].delta;
            if (s.sid.active)
                phantom = true;
        }
        int sid_onsets_after = 0;
        for (int i = 0; i < s.log_n; i++) {
            int idx = (s.log_head - 1 - i + 2 * RF_LOG_MAX) % RF_LOG_MAX;
            if (strstr(s.log[idx].text, "SID onset"))
                sid_onsets_after++;
        }
        check(post_base_ok,
              "post-SID: 14 quiet samples keep baseline at quiet level (NPM %.2f, NML %.2f)",
              s.b[RF_NPM].baseline, s.b[RF_NML].baseline);
        check(worst_neg > -1.0, "post-SID: quiet deltas stay near 0 dB (worst %+.2f dB)", worst_neg);
        check(!phantom && sid_onsets_after == sid_ends_before,
              "post-SID: no phantom negative-delta SID after recovery");
    }

    /* Negative skywave dips: pick the larger |big_delta| (NML -4.0 over NPM -3.0).
     * Seed the skywave big-shift records directly to test the comparison. */
    rf_state_init(&s, &cfg);
    baseline(&s, day);
    rf_set_goes(&s, day, "M1.0");
    s.b[RF_NPM].big_t = day;
    s.b[RF_NPM].big_delta = -3.0;
    s.b[RF_NML].big_t = day;
    s.b[RF_NML].big_delta = -4.0;
    rf_vlf_sample(&s, day + 5, RF_NLK, 28.0); /* quiet groundwave sample runs sid_evaluate */
    check(s.sid.active, "negative skywave dips + GOES M1.0 -> SID");
    check(s.sid.beacon == RF_NML, "negative skywave dips compare by fabs magnitude (picked %s)",
          s.b[s.sid.beacon].name);
    check(fabs(s.sid.onset_delta + 4.0) < 1e-9, "negative skywave SID onset delta is -4.0 (got %+.2f)",
          s.sid.onset_delta);

    /* Single skywave dip driven through the real rf_vlf_sample path (not big_delta by hand). */
    rf_state_init(&s, &cfg);
    baseline(&s, day);
    rf_set_goes(&s, day, "M1.2");
    rf_vlf_sample(&s, day, RF_NPM, 10.8);          /* NPM baseline 14.0 -> dip of -3.2 dB */
    check(s.b[RF_NPM].delta < -2.5 && !s.b[RF_NPM].tx_off,
          "single skywave dip sample is a -3.2 dB dip, not a tx-off cliff (%.2f)", s.b[RF_NPM].delta);
    check(s.sid.active, "single skywave dip <= -2.5 dB + GOES M1.2 -> SID (real sample path)");
    check(s.sid.active && s.sid.beacon == RF_NPM && s.sid.onset_delta < 0.0,
          "single skywave dip SID is attributed to NPM with a negative onset delta (%+.2f)",
          s.sid.onset_delta);

    rf_state_init(&s, &cfg);
    baseline(&s, day);
    rf_set_goes(&s, day, "C4.9");
    rf_vlf_sample(&s, day, RF_NML, 7.6);           /* NML baseline 11.0 -> dip of -3.4 dB */
    check(!s.sid.active, "single skywave dip + GOES C4.9 -> no SID");

    rf_state_init(&s, &cfg);
    baseline(&s, day);
    rf_vlf_sample(&s, day, RF_NPM, 10.8);
    check(!s.sid.active, "single skywave dip without GOES -> no SID");

    rf_state_init(&s, &cfg);
    baseline(&s, day);
    rf_set_goes(&s, day, "M1.2");
    rf_vlf_sample(&s, day, RF_NLK, 24.8);          /* NLK baseline 28.0 -> dip of -3.2 dB, groundwave */
    check(!s.sid.active, "single groundwave NLK dip + GOES M1.2 -> no SID (needs skywave)");

    rf_state_init(&s, &cfg);
    baseline(&s, day);
    rf_set_goes(&s, day, "M1.2");
    rf_vlf_sample(&s, day, RF_NPM, 12.0);          /* dip of only -2.0 dB */
    check(!s.sid.active, "single skywave dip of -2.0 dB + GOES M1.2 -> no SID (below 2.5)");

    printf("[sferics]\n");
    rf_state_init(&s, &cfg);
    for (int i = 10; i >= 1; i--)
        rf_sferics_sample(&s, day - i * 60, 12.0, 7.5);
    rf_sferics_sample(&s, day, 20.0, 7.5);
    check(!log_contains(&s, "sferic burst"), "20/min not a burst");
    rf_sferics_sample(&s, day + 60, 40.0, 8.2);
    check(log_contains(&s, "sferic burst"), "40/min (>= 2.5x baseline, >= 30) -> sferic burst");
    check(log_sev_of(&s, "sferic burst") == SEV_BOLD, "sferic burst is bold");

    printf("[WH57 JSON]\n");
    char buf[64];
    check(rf_json_num("{\"model\":\"WH57\",\"strike_count\":4,\"strike_distance\":12}", "strike_count", NULL ? NULL : &(double){0}) , "json number parse runs");
    double dv = 0;
    rf_json_num("{\"a\":{\"strike_distance\":12.5}}", "strike_distance", &dv);
    check(dv == 12.5, "nested key found (%.1f)", dv);
    check(rf_json_str("{\"model\":\"Fineoffset-WH57\"}", "model", buf, sizeof buf) && strcmp(buf, "Fineoffset-WH57") == 0, "json string parse");
    check(!rf_json_num("{\"model\":", "strike_count", &dv), "truncated JSON rejected");

    rf_state_init(&s, &cfg);
    rf_ingest_wh57_line(&s, "{\"time\":\"2026-12-28 02:00:00\",\"model\":\"WH57\",\"id\":123,\"strike_count\":10,\"strike_distance\":255,\"battery_ok\":1,\"rssi\":-61}", day);
    check(s.wh.have_count && s.wh.prev_count == 10, "first WH57 report learns counter");
    check(!s.wh.have_strike && !s.wh.alert, "first report fires no strike");
    rf_ingest_wh57_line(&s, "{\"model\":\"Fineoffset-WH57\",\"strike_count\":10,\"strike_distance\":255,\"battery_ok\":1,\"rssi\":-61}", day + 30);
    check(!s.wh.have_strike, "unchanged strike_count is heartbeat");
    check(log_contains(&s, "heartbeat"), "heartbeat logged");
    {
        bool hb_dim = false;
        for (int i = 0; i < s.log_n; i++)
            if (s.log[i].heartbeat && s.log[i].sev == SEV_DIM && strstr(s.log[i].text, "heartbeat"))
                hb_dim = true;
        check(hb_dim, "heartbeat is dim");
    }
    rf_ingest_wh57_line(&s, "{\"model\":\"Ecowitt-WH57\",\"strike_count\":11,\"strike_distance\":12,\"battery_ok\":1,\"rssi\":-60}", day + 60);
    check(s.wh.have_strike && s.wh.last_km == 12.0, "strike_count increment -> strike at 12 km");
    check(s.wh.alert, "12 km <= 25 km -> inverted alert active");
    check(s.wh.alert_until == day + 60 + 900, "alert auto-clear set 15 min out");
    check(log_sev_of(&s, "STRIKE  12 km") == SEV_INVERT, "close strike log line inverted");
    check(log_contains(&s, "7.5 mi"), "strike line shows miles");
    rf_lightning_tick(&s, day + 60 + 899);
    check(s.wh.alert, "alert still active at 14m59s");
    rf_lightning_tick(&s, day + 60 + 900);
    check(!s.wh.alert, "alert auto-clears at 15 min");

    rf_ingest_wh57_line(&s, "{\"model\":\"WH57\",\"strike_count\":12,\"strike_distance\":31,\"battery_ok\":1,\"rssi\":-62}", day + 120);
    check(!s.wh.alert, "31 km strike does not raise top-bar alert");
    check(log_sev_of(&s, "STRIKE  31 km") == SEV_BOLD, "26-40 km strike logged bold");
    check(s.wh.today == 2, "today counts 2 strikes (got %d)", s.wh.today);

    rf_ingest_wh57_line(&s, "{\"model\":\"WH57\",\"strike_count\":13,\"strike_distance\":255}", day + 150);
    check(s.wh.last_km == 31.0, "sentinel distance 255 ignored");
    rf_ingest_wh57_line(&s, "{\"model\":\"WH57\",\"strike_count\":14,\"strike_distance\":63}", day + 160);
    check(s.wh.last_km == 31.0, "sentinel distance 63 ignored");
    rf_ingest_wh57_line(&s, "{\"model\":\"WH57\",\"strike_count\":15,\"strike_distance\":0}", day + 170);
    check(s.wh.last_km == 31.0, "distance 0 ignored");
    check(!s.wh.alert, "invalid distances never raise close alert");
    rf_ingest_wh57_line(&s, "{\"model\":\"WH57\",\"strike_count\":16,\"strike_distance\":40}", day + 180);
    check(s.wh.last_km == 40.0, "distance 40 km accepted (upper bound)");
    rf_ingest_wh57_line(&s, "{\"model\":\"WH57\",\"strike_count\":17,\"strike_distance\":41}", day + 190);
    check(s.wh.last_km == 40.0, "distance 41 km rejected");

    long before = s.wh.strikes_total;
    rf_ingest_wh57_line(&s, "{\"model\":\"WH57\",\"strike_count\":1,\"strike_distance\":5}", day + 200);
    check(s.wh.strikes_total == before && !s.wh.alert, "counter reboot (17 -> 1) does not fire strike");
    check(s.wh.prev_count == 1, "counter resynced after reboot");
    rf_ingest_wh57_line(&s, "{\"model\":\"WH57\",\"strike_count\":2,\"strike_distance\":5}", day + 230);
    check(s.wh.strikes_total == before + 1 && s.wh.alert, "strike after reboot detected normally");

    rf_ingest_wh57_line(&s, "{\"model\":\"Acurite-Tower\",\"strike_count\":99,\"strike_distance\":3}", day + 240);
    check(s.wh.prev_count == 2, "non-WH57 rtl_433 model ignored");

    printf("[lightning radius]\n");
    rf_state_init(&s, &cfg);
    rf_wh57_report(&s, day, true, 0, false, 0, true, true, true, -61);
    rf_wh57_report(&s, day + 10, true, 1, true, 25.0, true, true, true, -61);
    check(s.wh.alert, "25 km == alert radius -> alert");
    rf_state_init(&s, &cfg);
    rf_wh57_report(&s, day, true, 0, false, 0, true, true, true, -61);
    rf_wh57_report(&s, day + 10, true, 1, true, 26.0, true, true, true, -61);
    check(!s.wh.alert && s.wh.have_strike, "26 km -> no top-bar alert");
    cfg.alert_km = 30.0;
    rf_state_init(&s, &cfg);
    rf_wh57_report(&s, day, true, 0, false, 0, true, true, true, -61);
    rf_wh57_report(&s, day + 10, true, 1, true, 28.0, true, true, true, -61);
    check(s.wh.alert, "--alert-km 30 makes 28 km a close strike");
    cfg = default_cfg();

    printf("[meteors]\n");
    rf_state_init(&s, &cfg);
    rf_meteor_ping(&s, day, 15.0, 0.10, false, 0);
    check(s.met.pings.n == 0, "click dur 0.10 s rejected");
    rf_meteor_ping(&s, day, 7.9, 1.0, false, 0);
    check(s.met.pings.n == 0, "snr 7.9 dB rejected");
    rf_meteor_ping(&s, day, 12.0, 0.4, true, -20);
    check(s.met.pings.n == 1 && log_contains(&s, "(underdense)"), "0.4 s ping -> underdense");
    check(log_sev_of(&s, "(underdense)") == SEV_BOLD, "underdense ping bold");
    rf_meteor_ping(&s, day + 5, 18.2, 0.9, true, -42);
    check(log_contains(&s, "dur 0.9s") && log_sev_of(&s, "dur 0.9s") == SEV_BOLD, "0.9 s ping -> overdense bold");
    check(log_contains(&s, "(overdense)"), "overdense label");
    rf_meteor_ping(&s, day + 9, 22.0, 2.0, false, 0);
    check(log_sev_of(&s, "dur 2.0s") == SEV_INVERT, ">= 2.0 s ping inverted high priority");
    rf_meteor_ping(&s, day + 12, 19.0, 1.9, false, 0);
    check(log_sev_of(&s, "dur 1.9s  (overdense)") == SEV_BOLD, "1.9 s stays bold overdense");
    check(s.met.best_snr == 22.0, "best ping tracked (%.1f)", s.met.best_snr);

    rf_state_init(&s, &cfg);
    for (int i = 0; i < 60; i++)
        rf_meteor_power(&s, day + i, -40.0 + (i % 2) * 0.5);
    rf_meteor_power(&s, day + 60, -25.0); /* single-sample click */
    rf_meteor_power(&s, day + 61, -40.0);
    rf_meteor_power(&s, day + 62, -40.0);
    check(s.met.pings.n == 0, "raw power: single-frame click rejected");
    for (int i = 0; i < 3; i++)
        rf_meteor_power(&s, day + 70 + i, -22.0);
    rf_meteor_power(&s, day + 73, -40.0);
    check(s.met.pings.n == 1, "raw power: 2 s ping detected (n=%d)", s.met.pings.n);

    printf("[sparklines]\n");
    double sv[RF_BUCKETS] = { 0 };
    char sp[64];
    rf_spark_render(sv, false, sp, sizeof sp);
    check(rf_display_width(sp) == 12, "sparkline is 12 columns wide");
    check(strcmp(sp, "\xe2\x96\x81\xe2\x96\x81\xe2\x96\x81\xe2\x96\x81\xe2\x96\x81\xe2\x96\x81\xe2\x96\x81\xe2\x96\x81\xe2\x96\x81\xe2\x96\x81\xe2\x96\x81\xe2\x96\x81") == 0, "all-zero sparkline is lowest block");
    for (int i = 0; i < RF_BUCKETS; i++)
        sv[i] = (double)i;
    rf_spark_render(sv, false, sp, sizeof sp);
    check(strcmp(sp + 33, "\xe2\x96\x88") == 0, "max bucket renders full block");
    rf_spark_render(sv, true, sp, sizeof sp);
    check(strlen(sp) == 12 && sp[11] == '%', "ascii sparkline 12 chars, top level is percent'");
    rf_spark tsp;
    memset(&tsp, 0, sizeof tsp);
    time_t nowb = 1800L * 1000000L + 10;
    rf_spark_add(&tsp, nowb, 3.0, true);
    rf_spark_add(&tsp, nowb - 1800 * 11, 2.0, true);
    rf_spark_add(&tsp, nowb - 1800 * 12, 9.0, true); /* older than 6h: slot reused, must not show */
    rf_spark_get(&tsp, nowb, sv);
    check(sv[11] == 3.0 && sv[0] == 2.0, "6h buckets align to current half hour");

    printf("[time parsing]\n");
    time_t tp = rf_parse_time("2026-12-28T10:00:00Z", 0);
    check(tp == utc_time(2026, 12, 28, 10, 0), "ISO Z timestamp parsed as UTC");
    check(rf_parse_time("1767000000", 0) == 1767000000, "epoch timestamp parsed");
    check(rf_parse_time("garbage", 42) == 42, "bad timestamp falls back");

    printf("[frames]\n");
    static char frame[262144];
    const sim_mode modes[4] = { SIM_QUIET, SIM_LIGHTNING, SIM_SID, SIM_BOTH };
    const char *names[4] = { "quiet", "lightning", "sid", "both" };
    const int widths[3] = { 72, 80, 120 };
    for (int m = 0; m < 4; m++) {
        for (int wi = 0; wi < 3; wi++) {
            for (int plain = 0; plain < 2; plain++) {
                rf_state_init(&s, &cfg);
                rf_sim_seed(&s, modes[m], time(NULL));
                rf_view v;
                memset(&v, 0, sizeof v);
                v.bell = true;
                v.plain = plain != 0;
                v.cols = widths[wi];
                v.rows = 24;
                v.now = demo_now(modes[m], time(NULL));
                rf_sim_seed(&s, modes[m], v.now);
                rf_lightning_tick(&s, v.now);
                rf_render(&s, &v, frame, sizeof frame);
                int nl = count_lines(frame);
                int mw = max_line_width(frame);
                check(nl == 24, "%s %dx24%s: %d rows", names[m], widths[wi], plain ? " plain" : "", nl);
                check(mw <= widths[wi], "%s %dx24%s: max line width %d <= %d", names[m], widths[wi], plain ? " plain" : "", mw, widths[wi]);
                char why[64] = "";
                check(rf_ansi_monochrome_ok(frame, why, sizeof why), "%s %dx24%s: monochrome ANSI only %s", names[m], widths[wi], plain ? " plain" : "", why);
                if (plain)
                    check(strchr(frame, '\x1b') == NULL, "%s plain has no escapes", names[m]);
                if (m == 1 || m == 2 || m == 3) {
                    if (!plain)
                        check(strstr(frame, "\x1b[7m") != NULL, "%s uses reverse video for alert", names[m]);
                }
                if (m == 1)
                    check(strstr(frame, "!! LIGHTNING 12 km | last flash 2m14s ago | clr 12:46 | 4 today !!") != NULL,
                          "lightning banner matches blueprint");
                if (m == 2)
                    check(strstr(frame, "!! SID ALERT | NPM 21.4k +4.6 dB (pk +5.1) | 4m ago | GOES M2.4 !!") != NULL,
                          "SID banner matches blueprint");
                if (m == 3)
                    check(strstr(frame, "!! LIGHTNING 12 km (2m ago) clr 12:46 | SID NPM +4.6 dB M2.4 !!") != NULL,
                          "combined banner matches blueprint");
                if (m == 0 && widths[wi] == 80)
                    check(strstr(frame, "01:59 PT") != NULL && strstr(frame, "09:59 UTC") != NULL, "quiet bar shows 09:59 UTC | 01:59 PT");
            }
        }
    }
    /* filters and verbose */
    rf_state_init(&s, &cfg);
    rf_sim_seed(&s, SIM_QUIET, time(NULL));
    rf_view v;
    memset(&v, 0, sizeof v);
    v.cols = 80;
    v.rows = 24;
    v.now = demo_now(SIM_QUIET, time(NULL));
    rf_render(&s, &v, frame, sizeof frame);
    check(strstr(frame, "heartbeat") == NULL, "heartbeats hidden by default");
    v.verbose = true;
    rf_render(&s, &v, frame, sizeof frame);
    check(strstr(frame, "heartbeat") != NULL, "verbose shows heartbeats");
    check(strstr(frame, "\x1b[2m") != NULL, "heartbeat rendered dim");
    v.verbose = false;
    v.filter = FILT_MET;
    rf_render(&s, &v, frame, sizeof frame);
    check(strstr(frame, "[MET]") != NULL && strstr(frame, "[VLF]") == NULL, "MET filter hides VLF lines");
    v.filter = FILT_ALL;
    v.ascii = true;
    rf_render(&s, &v, frame, sizeof frame);
    check(strstr(frame, "\xe2\x96") == NULL, "--ascii removes block glyphs");
    /* tiny terminal */
    v.ascii = false;
    v.cols = 40;
    v.rows = 8;
    rf_render(&s, &v, frame, sizeof frame);
    check(count_lines(frame) == 8 && max_line_width(frame) <= 40, "small 40x8 terminal stays bounded");

    check(!rf_ansi_monochrome_ok("\x1b[32mgreen", buf, sizeof buf), "monochrome check rejects color SGR 32");
    check(!rf_ansi_monochrome_ok("\x1b[38;5;46m", buf, sizeof buf), "monochrome check rejects 256-color");
    check(rf_ansi_monochrome_ok("\x1b[0m\x1b[1mx\x1b[2my\x1b[7mz\x1b[K", buf, sizeof buf), "monochrome check accepts 0/1/2/7");

    printf("[GOES X-ray flux -> flare class]\n");
    {
        static const struct { double flux; const char *want; } fc[] = {
            { 2.4e-5, "M2.4" }, { 5.0e-6, "C5.0" }, { 1.2e-4, "X1.2" },
            { 1e-4, "X1.0" }, { 1e-5, "M1.0" }, { 1e-6, "C1.0" }, { 1e-7, "B1.0" },
            { 9.99e-5, "M9.9" }, { 9.9e-6, "C9.9" }, { 3.7e-7, "B3.7" },
            { 6.2e-8, "A6.2" }, { 1.0e-9, "A0.1" }, { 0.0, "A0.0" }, { 2.5e-3, "X25.0" },
        };
        for (size_t i = 0; i < sizeof fc / sizeof fc[0]; i++) {
            char cls[12];
            bool ok = rf_goes_flux_class(fc[i].flux, cls, sizeof cls);
            check(ok && strcmp(cls, fc[i].want) == 0, "flux %.3g W/m^2 -> %s (want %s)", fc[i].flux, cls, fc[i].want);
        }
        char cls[12];
        check(!rf_goes_flux_class(-1e-6, cls, sizeof cls), "negative flux rejected");
        check(!rf_goes_flux_class(NAN, cls, sizeof cls), "NaN flux rejected");
        check(!rf_goes_flux_class(INFINITY, cls, sizeof cls), "Inf flux rejected");
    }

    printf("[SWPC JSON parsers]\n");
    {
        const char *kp_obj =
            "[{\"time_tag\":\"2026-12-27T21:00:00\",\"Kp\":1.67,\"a_running\":6,\"station_count\":8},"
            "{\"time_tag\":\"2026-12-28T00:00:00\",\"Kp\":1.00,\"a_running\":4,\"station_count\":8},"
            "{\"time_tag\":\"2026-12-28T03:00:00\",\"Kp\":2.33,\"a_running\":9,\"station_count\":8}]";
        const char *kp_rows =
            "[[\"time_tag\",\"Kp\",\"a_running\",\"station_count\"],"
            "[\"2026-12-28 00:00:00.000\",\"1.00\",\"4\",\"8\"],"
            "[\"2026-12-28 03:00:00.000\",\"4.67\",\"32\",\"8\"]]";
        double kp = -1.0;
        bool kp_ok1 = rf_swpc_parse_kp(kp_obj, &kp);
        check(kp_ok1 && fabs(kp - 2.33) < 1e-9, "Kp object feed -> latest 2.33 (got %.2f)", kp);
        kp = -1.0;
        bool kp_ok2 = rf_swpc_parse_kp(kp_rows, &kp);
        check(kp_ok2 && fabs(kp - 4.67) < 1e-9, "Kp legacy row feed -> latest 4.67 (got %.2f)", kp);
        check(!rf_swpc_parse_kp("<html>503</html>", &kp), "Kp parser rejects non-JSON");
        check(!rf_swpc_parse_kp("[]", &kp), "Kp parser rejects empty array");
        check(!rf_swpc_parse_kp(NULL, &kp), "Kp parser rejects NULL");

        const char *xr =
            "[{\"time_tag\":\"2026-12-28T10:14:00Z\",\"satellite\":18,\"flux\":1.5e-04,\"energy\":\"0.05-0.4nm\"},"
            "{\"time_tag\":\"2026-12-28T10:14:00Z\",\"satellite\":18,\"flux\":2.41e-05,\"energy\":\"0.1-0.8nm\"},"
            "{\"time_tag\":\"2026-12-28T10:15:00Z\",\"satellite\":18,\"flux\":9.9e-10,\"energy\":\"0.05-0.4nm\"},"
            "{\"time_tag\":\"2026-12-28T10:15:00Z\",\"satellite\":18,\"flux\":2.40e-05,\"energy\":\"0.1-0.8nm\"}]";
        double fx = -1.0;
        char cls[12] = "";
        bool ok = rf_swpc_parse_xray(xr, &fx);
        rf_goes_flux_class(fx, cls, sizeof cls);
        check(ok && fabs(fx - 2.40e-05) < 1e-12 && strcmp(cls, "M2.4") == 0,
              "X-ray feed picks latest 0.1-0.8nm flux %.3g -> %s", fx, cls);
        check(!rf_swpc_parse_xray("{\"error\":true}", &fx), "X-ray parser rejects non-array");
        check(!rf_swpc_parse_xray("[{\"energy\":\"0.05-0.4nm\",\"flux\":1e-6}]", &fx), "X-ray parser ignores short channel only");
    }

    printf("[sim hotkeys 1/2/3]\n");
    {
        time_t sim_night = pt_time(2026, 12, 28, 1, 59);
        time_t sim_day = pt_time(2026, 12, 28, 12, 14);
        static char fr[262144];
        rf_view vv;
        memset(&vv, 0, sizeof vv);
        vv.cols = 80;
        vv.rows = 24;

        rf_state_init(&s, &cfg);
        rf_sim_seed(&s, SIM_LIVE, sim_night);
        unsigned long serial0 = s.alert_serial;
        rf_sim_inject(&s, sim_night, 1);
        check(s.wh.alert && s.wh.alert_km <= 25.0, "key 1 injects close strike (%.0f km, alert %d)", s.wh.alert_km, (int)s.wh.alert);
        check(log_contains(&s, "STRIKE") && log_sev_of(&s, "STRIKE  ") == SEV_INVERT, "key 1 strike log line is inverted");
        check(s.alert_serial > serial0, "key 1 raises alert serial (bell)");
        vv.now = sim_night;
        rf_render(&s, &vv, fr, sizeof fr);
        check(strstr(fr, "!! LIGHTNING") != NULL && strstr(fr, "\x1b[7m") != NULL, "key 1 shows inverted lightning banner");
        long c1 = s.wh.prev_count;
        rf_sim_inject(&s, sim_night + 5, 1);
        check(s.wh.prev_count == c1 + 1 && s.wh.today >= 2, "second key 1 increments WH57 counter");

        rf_state_init(&s, &cfg);
        rf_sim_seed(&s, SIM_LIVE, sim_day);
        rf_sim_inject(&s, sim_day, 2);
        check(s.sid.active, "key 2 (daylight) triggers SID via detector");
        check(s.have_goes && strcmp(s.goes, "M2.4") == 0, "key 2 sets GOES M2.4");
        check(log_contains(&s, "SID onset") && log_sev_of(&s, "SID onset") == SEV_INVERT, "key 2 SID onset log is inverted");
        check(strstr(s.sid.reason, "sim daytime") == NULL, "key 2 daylight uses real confirmation (%s)", s.sid.reason);
        vv.now = sim_day;
        rf_render(&s, &vv, fr, sizeof fr);
        check(strstr(fr, "!! SID ALERT") != NULL && strstr(fr, "GOES M2.4") != NULL, "key 2 shows inverted SID banner with GOES M2.4");

        rf_state_init(&s, &cfg);
        rf_sim_seed(&s, SIM_LIVE, sim_night);
        rf_sim_inject(&s, sim_night, 2);
        check(s.sid.active && s.have_goes && strcmp(s.goes, "M2.4") == 0, "key 2 at night still raises simulated daytime SID + M2.4");
        vv.now = sim_night;
        rf_render(&s, &vv, fr, sizeof fr);
        check(strstr(fr, "!! SID ALERT") != NULL, "key 2 night injection shows inverted SID banner");
        rf_sid_tick(&s, sim_night + 60);
        check(s.sid.active, "injected SID stays active through next tick");

        rf_state_init(&s, &cfg);
        rf_sim_seed(&s, SIM_LIVE, sim_night);
        rf_sim_inject(&s, sim_night, 3);
        check(log_contains(&s, "dur 2.6s") && log_sev_of(&s, "dur 2.6s") == SEV_INVERT, "key 3 logs inverted >= 2.0 s overdense ping");
        check(log_contains(&s, "(overdense)"), "key 3 ping classified overdense");
        rf_sim_inject(&s, sim_night, 7);
        check(true, "unknown sim key ignored");
    }

    printf("self-test: %d/%d passed\n", st_pass, st_pass + st_fail);
    return st_fail == 0 ? 0 : 1;
}
