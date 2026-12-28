/* ingest.c - zero-dependency JSON line parsing and non-blocking file/pipe/stdin tailing */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#include "rfmon.h"

#include <ctype.h>
#include <errno.h>
#include <poll.h>
#include <math.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

/* ---------------- tiny JSON lookup (flat or nested objects, key match anywhere) --- */
static const char *skip_ws(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
        p++;
    return p;
}

/* parse a JSON string starting at the opening quote; writes decoded text */
static const char *parse_string(const char *p, char *out, size_t outsz)
{
    size_t n = 0;
    if (*p != '"')
        return NULL;
    p++;
    while (*p && *p != '"') {
        char ch = *p;
        if (ch == '\\') {
            p++;
            switch (*p) {
            case '"': ch = '"'; break;
            case '\\': ch = '\\'; break;
            case '/': ch = '/'; break;
            case 'b': ch = '\b'; break;
            case 'f': ch = '\f'; break;
            case 'n': ch = '\n'; break;
            case 'r': ch = '\r'; break;
            case 't': ch = '\t'; break;
            case 'u': {
                unsigned v = 0;
                for (int i = 0; i < 4 && isxdigit((unsigned char)p[1]); i++) {
                    p++;
                    char h = *p;
                    v = v * 16u + (unsigned)(isdigit((unsigned char)h) ? h - '0' : (tolower((unsigned char)h) - 'a' + 10));
                }
                ch = (v >= 0x20 && v < 0x7f) ? (char)v : '?';
                break;
            }
            case '\0': return NULL;
            default: ch = *p; break;
            }
        }
        if (out && n + 1 < outsz)
            out[n++] = ch;
        p++;
    }
    if (*p != '"')
        return NULL;
    if (out && outsz)
        out[n] = '\0';
    return p + 1;
}

/* skip any JSON value */

/* Find "key" : value. out receives the raw token (strings decoded). */
bool rf_json_get(const char *line, const char *key, char *out, size_t outsz, bool *is_string)
{
    const char *p = line;
    size_t klen = strlen(key);
    if (is_string)
        *is_string = false;
    while ((p = strchr(p, '"')) != NULL) {
        char kbuf[64];
        const char *after = parse_string(p, kbuf, sizeof kbuf);
        if (!after)
            return false;
        const char *q = skip_ws(after);
        if (*q == ':' && strlen(kbuf) == klen && strcmp(kbuf, key) == 0) {
            q = skip_ws(q + 1);
            if (*q == '"') {
                if (!parse_string(q, out, outsz))
                    return false;
                if (is_string)
                    *is_string = true;
                return true;
            }
            const char *e = q;
            size_t n = 0;
            while (*e && *e != ',' && *e != '}' && *e != ']' && *e != ' ' && *e != '\n' && *e != '\r' && *e != '\t')
                e++;
            if (e == q)
                return false;
            n = (size_t)(e - q);
            if (n >= outsz)
                n = outsz - 1;
            memcpy(out, q, n);
            out[n] = '\0';
            return true;
        }
        p = after;
        /* if this string was a value, fine; continue scanning */
    }
    return false;
}

bool rf_json_num(const char *line, const char *key, double *out)
{
    char buf[64];
    bool is_str = false;
    if (!rf_json_get(line, key, buf, sizeof buf, &is_str))
        return false;
    if (strcmp(buf, "true") == 0) { *out = 1.0; return true; }
    if (strcmp(buf, "false") == 0 || strcmp(buf, "null") == 0) { *out = 0.0; return strcmp(buf, "false") == 0; }
    char *end = NULL;
    double v = strtod(buf, &end);
    if (end == buf || !isfinite(v))
        return false;
    *out = v;
    return true;
}

bool rf_json_str(const char *line, const char *key, char *out, size_t outsz)
{
    bool is_str = false;
    if (!rf_json_get(line, key, out, outsz, &is_str))
        return false;
    return true;
}

/* ---------------- time parsing ---------------- */
/* Accepts epoch seconds, "YYYY-MM-DD HH:MM:SS", "YYYY-MM-DDTHH:MM:SS" with optional Z/offset.
 * rtl_433 default timestamps are local time; "Z" or explicit offset is honoured. */
time_t rf_parse_time(const char *s, time_t fallback)
{
    if (!s || !*s)
        return fallback;
    char *end = NULL;
    if (isdigit((unsigned char)s[0]) && strlen(s) >= 9 && strlen(s) <= 11 && !strchr(s, '-')) {
        long e = strtol(s, &end, 10);
        if (end && *end == '\0')
            return (time_t)e;
    }
    struct tm tmv;
    memset(&tmv, 0, sizeof tmv);
    int Y, Mo, D, h, mi;
    double sec = 0.0;
    char sep;
    if (sscanf(s, "%d-%d-%d%c%d:%d:%lf", &Y, &Mo, &D, &sep, &h, &mi, &sec) != 7)
        return fallback;
    if (Y < 1970 || Mo < 1 || Mo > 12 || D < 1 || D > 31 || h < 0 || h > 23 || mi < 0 || mi > 59)
        return fallback;
    tmv.tm_year = Y - 1900;
    tmv.tm_mon = Mo - 1;
    tmv.tm_mday = D;
    tmv.tm_hour = h;
    tmv.tm_min = mi;
    tmv.tm_sec = (int)sec;
    tmv.tm_isdst = -1;
    const char *tz = s + 19;
    while (*tz && *tz != 'Z' && *tz != '+' && *tz != '-')
        tz++;
    if (*tz == 'Z') {
        tmv.tm_isdst = 0;
        return timegm(&tmv);
    }
    time_t local = mktime(&tmv);
    if (*tz == '+' || *tz == '-') {
        int oh = 0, om = 0;
        if (sscanf(tz + 1, "%2d:%2d", &oh, &om) >= 1 || sscanf(tz + 1, "%2d%2d", &oh, &om) >= 1) {
            long off = (long)oh * 3600 + (long)om * 60;
            if (*tz == '-')
                off = -off;
            tmv.tm_isdst = 0;
            return timegm(&tmv) - off;
        }
    }
    return local;
}

static time_t line_time(const char *line, time_t now)
{
    char buf[48];
    bool is_str = false;
    if (rf_json_get(line, "time", buf, sizeof buf, &is_str)) {
        time_t t = rf_parse_time(buf, 0);
        if (t > 0)
            return t;
    }
    if (rf_json_get(line, "t", buf, sizeof buf, &is_str)) {
        time_t t = rf_parse_time(buf, 0);
        if (t > 0)
            return t;
    }
    return now;
}

/* ---------------- WH57 ---------------- */
static bool wh57_model(const char *m)
{
    return strstr(m, "WH57") != NULL;
}

void rf_ingest_wh57_line(rf_state *s, const char *line, time_t now)
{
    char model[64];
    if (!rf_json_str(line, "model", model, sizeof model))
        return;
    if (!wh57_model(model))
        return;
    double v;
    bool have_count = rf_json_num(line, "strike_count", &v);
    long count = have_count ? (long)v : 0;
    bool have_dist = rf_json_num(line, "strike_distance", &v) || rf_json_num(line, "distance_km", &v);
    double dist = have_dist ? v : -1.0;
    double bv = 0.0;
    bool have_batt = rf_json_num(line, "battery_ok", &bv);
    bool batt = bv != 0.0;
    double rssi = 0.0;
    bool have_rssi = rf_json_num(line, "rssi", &rssi);
    time_t t = line_time(line, now);
    rf_wh57_report(s, t, have_count, count, have_dist, dist, have_batt, batt, have_rssi, rssi);
}

/* ---------------- generic events JSONL ----------------
 * {"type":"vlf","beacon":"NLK","snr_db":28.4}
 * {"type":"vlf","sferics_per_min":34,"peak_khz":7.8}
 * {"type":"met","snr_db":18.2,"dur_s":0.9,"doppler_hz":-42}
 * {"type":"met","power_db":-31.2}
 * {"type":"swpc","kp":2.3,"goes_class":"M2.4"}
 * {"type":"wh57", ...} or any rtl_433 WH57 line
 * {"type":"sys","msg":"..."}
 */
void rf_ingest_event_line(rf_state *s, const char *line, time_t now)
{
    char type[32] = "";
    char model[64];
    time_t t = line_time(line, now);
    double v;
    if (!rf_json_str(line, "type", type, sizeof type)) {
        if (rf_json_str(line, "model", model, sizeof model) && wh57_model(model))
            rf_ingest_wh57_line(s, line, now);
        return;
    }
    if (strcasecmp(type, "wh57") == 0 || strcasecmp(type, "lightning") == 0) {
        if (rf_json_str(line, "model", model, sizeof model) && !wh57_model(model))
            return;
        double cv;
        bool have_count = rf_json_num(line, "strike_count", &cv);
        long count = have_count ? (long)cv : 0;
        bool have_dist = rf_json_num(line, "strike_distance", &v) || rf_json_num(line, "distance_km", &v);
        double dist = have_dist ? v : -1.0;
        double bv = 0.0;
        bool have_batt = rf_json_num(line, "battery_ok", &bv);
        double rssi = 0.0;
        bool have_rssi = rf_json_num(line, "rssi", &rssi);
        rf_wh57_report(s, t, have_count, count, have_dist, dist, have_batt, bv != 0.0, have_rssi, rssi);
        return;
    }
    if (strcasecmp(type, "vlf") == 0) {
        char beacon[32];
        if (rf_json_str(line, "beacon", beacon, sizeof beacon) || rf_json_str(line, "station", beacon, sizeof beacon)) {
            int bi = rf_beacon_index(beacon);
            if (bi >= 0 && (rf_json_num(line, "snr_db", &v) || rf_json_num(line, "snr", &v)))
                rf_vlf_sample(s, t, bi, v);
        }
        if (rf_json_num(line, "sferics_per_min", &v) || rf_json_num(line, "sferics", &v)) {
            double pk = 0.0;
            if (!rf_json_num(line, "peak_khz", &pk))
                pk = 0.0;
            rf_sferics_sample(s, t, v, pk);
        }
        return;
    }
    if (strcasecmp(type, "met") == 0 || strcasecmp(type, "meteor") == 0) {
        if (rf_json_num(line, "dur_s", &v) || rf_json_num(line, "duration_s", &v) || rf_json_num(line, "dur", &v)) {
            double dur = v;
            double snr;
            if (rf_json_num(line, "snr_db", &snr) || rf_json_num(line, "snr", &snr)) {
                double dop = 0.0;
                bool hd = rf_json_num(line, "doppler_hz", &dop) || rf_json_num(line, "doppler", &dop);
                rf_meteor_ping(s, t, snr, dur, hd, dop);
            }
            return;
        }
        if (rf_json_num(line, "power_db", &v) || rf_json_num(line, "power", &v))
            rf_meteor_power(s, t, v);
        return;
    }
    if (strcasecmp(type, "swpc") == 0 || strcasecmp(type, "space") == 0) {
        if (rf_json_num(line, "kp", &v))
            rf_set_kp(s, v);
        char cls[16];
        if (rf_json_str(line, "goes_class", cls, sizeof cls) || rf_json_str(line, "goes", cls, sizeof cls))
            rf_set_goes(s, t, cls);
        return;
    }
    if (strcasecmp(type, "sys") == 0) {
        char msg[160];
        if (rf_json_str(line, "msg", msg, sizeof msg))
            rf_log(s, t, TAG_SYS, SEV_NORMAL, false, "%s", msg);
        return;
    }
}

/* ---------------- tail ---------------- */
struct rf_tail {
    char path[512];
    int fd;
    bool is_stdin;
    bool snapshot;
    bool from_start;
    dev_t dev;
    ino_t ino;
    off_t snap_size;
    time_t snap_mtime;
    char buf[65536];
    size_t len;
    bool dropping; /* current line too long: discard until newline */
    bool snap_loaded;
    long snap_mtim_nsec;
};

static int open_path(rf_tail *tl)
{
    int flags = O_RDONLY | O_CLOEXEC | O_NONBLOCK;
    int fd = open(tl->path, flags);
    if (fd < 0)
        return -1;
    struct stat st;
    if (fstat(fd, &st) == 0) {
        tl->dev = st.st_dev;
        tl->ino = st.st_ino;
        if (S_ISREG(st.st_mode) && !tl->from_start && !tl->snapshot)
            lseek(fd, 0, SEEK_END);
        (void)st;
    }
    return fd;
}

rf_tail *rf_tail_open(const char *path, bool from_start, bool snapshot)
{
    rf_tail *tl = calloc(1, sizeof *tl);
    if (!tl)
        return NULL;
    tl->from_start = from_start;
    tl->snapshot = snapshot;
    tl->fd = -1;
    if (strcmp(path, "-") == 0) {
        tl->is_stdin = true;
        tl->fd = STDIN_FILENO;
        snprintf(tl->path, sizeof tl->path, "-");
        return tl;
    }
    snprintf(tl->path, sizeof tl->path, "%s", path);
    tl->fd = open_path(tl);
    return tl;
}

void rf_tail_close(rf_tail *tl)
{
    if (!tl)
        return;
    if (tl->fd >= 0 && !tl->is_stdin)
        close(tl->fd);
    free(tl);
}

int rf_tail_fd(const rf_tail *tl)
{
    return tl ? tl->fd : -1;
}

bool rf_tail_is_stdin(const rf_tail *tl)
{
    return tl && tl->is_stdin;
}

static int deliver(rf_tail *tl, rf_line_cb cb, void *ud)
{
    int lines = 0;
    size_t start = 0;
    for (size_t i = 0; i < tl->len; i++) {
        if (tl->buf[i] == '\n') {
            if (!tl->dropping) {
                tl->buf[i] = '\0';
                if (i > start) {
                    cb(ud, tl->buf + start);
                    lines++;
                }
            }
            tl->dropping = false;
            start = i + 1;
        }
    }
    if (start > 0) {
        memmove(tl->buf, tl->buf + start, tl->len - start);
        tl->len -= start;
    }
    if (tl->len >= sizeof tl->buf - 1) {
        /* overlong line without newline: drop it */
        tl->len = 0;
        tl->dropping = true;
    }
    return lines;
}

int rf_tail_poll(rf_tail *tl, rf_line_cb cb, void *ud)
{
    if (!tl)
        return 0;
    int lines = 0;
    if (tl->snapshot) {
        struct stat st;
        if (stat(tl->path, &st) != 0)
            return 0;
        if (tl->snap_loaded && st.st_mtime == tl->snap_mtime && st.st_mtim.tv_nsec == tl->snap_mtim_nsec &&
            st.st_size == tl->snap_size && tl->ino == st.st_ino)
            return 0;
        if (tl->fd >= 0)
            close(tl->fd);
        tl->fd = open(tl->path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        if (tl->fd < 0)
            return 0;
        tl->snap_mtime = st.st_mtime;
        tl->snap_size = st.st_size;
        tl->ino = st.st_ino;
        tl->snap_mtim_nsec = st.st_mtim.tv_nsec;
        tl->snap_loaded = true;
        tl->len = 0;
        /* read whole snapshot */
        for (;;) {
            ssize_t n = read(tl->fd, tl->buf + tl->len, sizeof tl->buf - 1 - tl->len);
            if (n > 0) {
                tl->len += (size_t)n;
                if (tl->len >= sizeof tl->buf - 1)
                    break;
                continue;
            }
            break;
        }
        if (tl->len > 0 && tl->buf[tl->len - 1] != '\n' && tl->len < sizeof tl->buf - 1)
            tl->buf[tl->len++] = '\n';
        return deliver(tl, cb, ud);
    }

    if (tl->fd < 0) {
        tl->fd = open_path(tl);
        if (tl->fd < 0)
            return 0;
    } else if (!tl->is_stdin) {
        /* rotation detection for regular files */
        struct stat pst, fst;
        if (fstat(tl->fd, &fst) == 0 && S_ISREG(fst.st_mode)) {
            if (stat(tl->path, &pst) == 0 && (pst.st_ino != fst.st_ino || pst.st_dev != fst.st_dev)) {
                close(tl->fd);
                tl->from_start = true;
                tl->fd = open_path(tl);
                tl->from_start = false;
                tl->len = 0;
                if (tl->fd < 0)
                    return 0;
            } else {
                off_t pos = lseek(tl->fd, 0, SEEK_CUR);
                if (pos > fst.st_size) { /* truncated */
                    lseek(tl->fd, 0, SEEK_SET);
                    tl->len = 0;
                }
            }
        }
    }

    for (int iter = 0; iter < 64; iter++) {
        if (tl->len >= sizeof tl->buf - 1)
            break;
        if (tl->is_stdin) {
            /* never mutate stdin flags: only read when poll() says data (or EOF) is ready */
            struct pollfd pfd;
            pfd.fd = tl->fd;
            pfd.events = POLLIN;
            pfd.revents = 0;
            int pr = poll(&pfd, 1, 0);
            if (pr <= 0)
                break;
        }
        ssize_t n = read(tl->fd, tl->buf + tl->len, sizeof tl->buf - 1 - tl->len);
        if (n > 0) {
            tl->len += (size_t)n;
            lines += deliver(tl, cb, ud);
            continue;
        }
        if (n == 0) {
            /* EOF: pipe writer closed -> reopen later; regular file waits for appends */
            struct stat fst;
            if (!tl->is_stdin && fstat(tl->fd, &fst) == 0 && S_ISFIFO(fst.st_mode)) {
                close(tl->fd);
                tl->fd = -1;
            }
            break;
        }
        if (errno == EINTR)
            continue;
        break; /* EAGAIN or error */
    }
    return lines;
}
