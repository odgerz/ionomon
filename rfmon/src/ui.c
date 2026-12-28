/* ui.c - monochrome frame renderer (raw ANSI attributes only, display-width aware) */
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#include "rfmon.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAXW 1024

typedef struct {
    char txt[MAXW * 4];
    size_t len;
    int width;
    rf_sev sev;
} cell;

static const char *sev_on(rf_sev s)
{
    switch (s) {
    case SEV_DIM: return "\x1b[2m";
    case SEV_BOLD: return "\x1b[1m";
    case SEV_INVERT: return "\x1b[7m";
    case SEV_NORMAL:
    default: return "";
    }
}

/* decode one UTF-8 sequence; returns length in bytes, sets display width */
static int utf8_next(const char *p, int *w)
{
    unsigned char c = (unsigned char)*p;
    if (c < 0x80) {
        *w = (c < 0x20 || c == 0x7f) ? 0 : 1;
        return 1;
    }
    int n = (c >= 0xf0) ? 4 : (c >= 0xe0) ? 3 : (c >= 0xc0) ? 2 : 1;
    for (int i = 1; i < n; i++) {
        if (((unsigned char)p[i] & 0xc0) != 0x80) {
            *w = 1;
            return 1;
        }
    }
    *w = 1;
    return n;
}

int rf_display_width(const char *s)
{
    int w = 0;
    while (*s) {
        if (*s == '\x1b') {
            /* skip CSI sequence */
            s++;
            if (*s == '[') {
                s++;
                while (*s && !(*s >= '@' && *s <= '~'))
                    s++;
                if (*s)
                    s++;
            }
            continue;
        }
        int cw;
        int n = utf8_next(s, &cw);
        w += cw;
        s += n;
    }
    return w;
}

static void cell_reset(cell *c)
{
    c->len = 0;
    c->width = 0;
    c->txt[0] = '\0';
    c->sev = SEV_NORMAL;
}

static void cell_puts(cell *c, const char *s)
{
    while (*s) {
        int cw;
        int n = utf8_next(s, &cw);
        if (c->len + (size_t)n + 1 >= sizeof c->txt)
            break;
        memcpy(c->txt + c->len, s, (size_t)n);
        c->len += (size_t)n;
        c->width += cw;
        s += n;
    }
    c->txt[c->len] = '\0';
}

static void cell_pad(cell *c, int width)
{
    while (c->width < width && c->len + 2 < sizeof c->txt) {
        c->txt[c->len++] = ' ';
        c->width++;
    }
    c->txt[c->len] = '\0';
}

/* truncate cell to width display columns */
static void cell_clip(cell *c, int width)
{
    if (c->width <= width)
        return;
    size_t i = 0;
    int w = 0;
    while (i < c->len) {
        int cw;
        int n = utf8_next(c->txt + i, &cw);
        if (w + cw > width)
            break;
        w += cw;
        i += (size_t)n;
    }
    c->len = i;
    c->width = w;
    c->txt[i] = '\0';
}

typedef struct {
    char *out;
    size_t cap;
    size_t len;
    bool plain;
    int cols;
    int rows;
    int line;
} frame;

static void f_append(frame *f, const char *s, size_t n)
{
    if (f->len + n + 1 > f->cap)
        n = f->cap > f->len + 1 ? f->cap - f->len - 1 : 0;
    memcpy(f->out + f->len, s, n);
    f->len += n;
    f->out[f->len] = '\0';
}
static void f_str(frame *f, const char *s) { f_append(f, s, strlen(s)); }

static void emit_line(frame *f, cell *c, rf_sev sev)
{
    if (f->line >= f->rows)
        return;
    cell_clip(c, f->cols);
    if (sev == SEV_INVERT)
        cell_pad(c, f->cols);
    if (f->line > 0)
        f_str(f, "\n");
    if (!f->plain) {
        f_str(f, "\x1b[0m");
        f_str(f, sev_on(sev));
    }
    f_append(f, c->txt, c->len);
    if (!f->plain) {
        f_str(f, "\x1b[0m");
        f_str(f, "\x1b[K");
    }
    f->line++;
}

static void emit_text(frame *f, const char *s, rf_sev sev)
{
    cell c;
    cell_reset(&c);
    cell_puts(&c, s);
    emit_line(f, &c, sev);
}

static void emit_divider(frame *f)
{
    cell c;
    cell_reset(&c);
    for (int i = 0; i < f->cols; i++)
        cell_puts(&c, "-");
    emit_line(f, &c, SEV_NORMAL);
}

/* Pacific time without depending on the process TZ */
static time_t pacific_offset(time_t t)
{
    /* US DST: second Sunday March 2:00 local -> first Sunday November 2:00 local.
     * Work in UTC: DST starts 2nd Sun Mar 10:00 UTC, ends 1st Sun Nov 09:00 UTC. */
    struct tm u;
    gmtime_r(&t, &u);
    int year = u.tm_year + 1900;
    struct tm m;
    memset(&m, 0, sizeof m);
    m.tm_year = year - 1900;
    m.tm_mon = 2;
    m.tm_mday = 1;
    time_t mar1 = timegm(&m);
    struct tm m1;
    gmtime_r(&mar1, &m1);
    int first_sun_mar = 1 + (7 - m1.tm_wday) % 7;
    int second_sun_mar = first_sun_mar + 7;
    m.tm_mon = 2;
    m.tm_mday = second_sun_mar;
    m.tm_hour = 10;
    time_t dst_start = timegm(&m);
    m.tm_mon = 10;
    m.tm_mday = 1;
    m.tm_hour = 0;
    time_t nov1 = timegm(&m);
    struct tm n1;
    gmtime_r(&nov1, &n1);
    int first_sun_nov = 1 + (7 - n1.tm_wday) % 7;
    m.tm_mday = first_sun_nov;
    m.tm_hour = 9;
    time_t dst_end = timegm(&m);
    return (t >= dst_start && t < dst_end) ? -7 * 3600 : -8 * 3600;
}

static void fmt_clock(time_t t, bool utc, bool secs, char *out, size_t n)
{
    struct tm tmv;
    time_t adj = utc ? t : t + pacific_offset(t);
    gmtime_r(&adj, &tmv);
    if (secs)
        snprintf(out, n, "%02d:%02d:%02d", tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    else
        snprintf(out, n, "%02d:%02d", tmv.tm_hour, tmv.tm_min);
}


static void fmt_ago(long s, char *out, size_t n)
{
    if (s < 0)
        s = 0;
    if (s < 60)
        snprintf(out, n, "%lds", s);
    else if (s < 3600)
        snprintf(out, n, "%ldm%02lds", s / 60, s % 60);
    else
        snprintf(out, n, "%ldh%02ldm", s / 3600, (s % 3600) / 60);
}

static void fmt_ago_short(long s, char *out, size_t n)
{
    if (s < 0)
        s = 0;
    if (s < 60)
        snprintf(out, n, "%lds ago", s);
    else if (s < 3600)
        snprintf(out, n, "%ldm ago", s / 60);
    else
        snprintf(out, n, "%ldh ago", s / 3600);
}

static const char *trend_glyph(char tr, bool ascii)
{
    if (tr == 'U')
        return ascii ? "^" : "\xe2\x96\xb2";
    if (tr == 'D')
        return ascii ? "v" : "\xe2\x96\xbc";
    return "=";
}

static const char *src_status(const rf_state *s, int i, time_t now)
{
    if (!s->src_seen[i])
        return "--";
    if (now - s->src_last[i] > 30 * 60)
        return "stale";
    return "ok";
}

static void top_bar(const rf_state *s, const rf_view *v, cell *c, rf_sev *sev)
{
    char buf[256];
    char utc[16], pt[16], ago[32], clr[32];
    bool lt = s->wh.alert;
    bool sid = s->sid.active;
    cell_reset(c);
    *sev = SEV_NORMAL;
    if (lt) {
        if (sid) {
            fmt_ago_short(v->now - s->wh.alert_t, ago, sizeof ago);
            ago[strlen(ago) - 4] = '\0'; /* drop " ago" */
        } else {
            fmt_ago(v->now - s->wh.alert_t, ago, sizeof ago);
        }
        long rem = (long)(s->wh.alert_until - v->now);
        if (rem < 0) rem = 0;
        snprintf(clr, sizeof clr, "%ld:%02ld", rem / 60, rem % 60);
        if (sid) {
            const rf_beacon *b = &s->b[s->sid.beacon];
            if (s->have_goes)
                snprintf(buf, sizeof buf, " !! LIGHTNING %.0f km (%s ago) clr %s | SID %s %+.1f dB %s !!",
                         s->wh.alert_km, ago, clr, b->name, s->sid.onset_delta, s->goes);
            else
                snprintf(buf, sizeof buf, " !! LIGHTNING %.0f km (%s ago) clr %s | SID %s %+.1f dB !!",
                         s->wh.alert_km, ago, clr, b->name, s->sid.onset_delta);
        } else {
            snprintf(buf, sizeof buf, " !! LIGHTNING %.0f km | last flash %s ago | clr %s | %d today !!",
                     s->wh.alert_km, ago, clr, s->wh.today);
        }
        *sev = SEV_INVERT;
    } else if (sid) {
        const rf_beacon *b = &s->b[s->sid.beacon];
        fmt_ago_short(v->now - s->sid.onset, ago, sizeof ago);
        if (s->have_goes)
            snprintf(buf, sizeof buf, " !! SID ALERT | %s %.1fk %+.1f dB (pk %+.1f) | %s | GOES %s !!",
                     b->name, b->khz, s->sid.onset_delta, s->sid.peak_delta, ago, s->goes);
        else
            snprintf(buf, sizeof buf, " !! SID ALERT | %s %.1fk %+.1f dB (pk %+.1f) | %s !!",
                     b->name, b->khz, s->sid.onset_delta, s->sid.peak_delta, ago);
        *sev = SEV_INVERT;
    } else {
        fmt_clock(v->now, true, false, utc, sizeof utc);
        fmt_clock(v->now, false, false, pt, sizeof pt);
        char kp[32];
        if (s->have_kp)
            snprintf(kp, sizeof kp, "Kp %.1f (%s)", s->kp, rf_kp_word(s->kp));
        else
            snprintf(kp, sizeof kp, "Kp --");
        snprintf(buf, sizeof buf, " %s UTC | %s PT | %s | VLF [%s]  433 [%s]  MET [%s]",
                 utc, pt, kp, src_status(s, 0, v->now), src_status(s, 1, v->now), src_status(s, 2, v->now));
    }
    cell_puts(c, buf);
}

static void panel(const rf_state *s, const rf_view *v, frame *f)
{
    int cols = f->cols;
    int cw = (cols - 7) / 3;
    if (cw < 8)
        cw = 8;
    char col[3][5][128];
    char spark[64];
    double vals[RF_BUCKETS];

    memset(col, 0, sizeof col);
    snprintf(col[0][0], sizeof col[0][0], "VLF (96k)");
    for (int k = 0; k < 2; k++) {
        const rf_beacon *b = &s->b[k];
        if (b->have)
            snprintf(col[0][k + 1], sizeof col[0][k + 1], "%s %.1fk: %+.1f dB %s%s", b->name, b->khz,
                     b->have_base ? b->snr : b->snr, trend_glyph(rf_trend(b), v->ascii),
                     b->tx_off ? " off" : "");
        else
            snprintf(col[0][k + 1], sizeof col[0][k + 1], "%s %.1fk:   -- dB", b->name, b->khz);
    }
    if (s->sf.have)
        snprintf(col[0][3], sizeof col[0][3], "sferics:   %.0f / min", s->sf.rate);
    else
        snprintf(col[0][3], sizeof col[0][3], "sferics:   -- / min");
    rf_spark_get(&s->sp_vlf, v->now, vals);
    rf_spark_render(vals, v->ascii, spark, sizeof spark);
    snprintf(col[0][4], sizeof col[0][4], "6h: %s", spark);

    snprintf(col[1][0], sizeof col[1][0], "LIGHTNING (WH57)");
    if (s->wh.have_strike && s->wh.last_km >= 1.0) {
        char ago[32];
        fmt_ago_short(v->now - s->wh.last_t, ago, sizeof ago);
        snprintf(col[1][1], sizeof col[1][1], "last: %.0f km (%s)", s->wh.last_km, ago);
    } else if (s->wh.have_strike) {
        snprintf(col[1][1], sizeof col[1][1], "last: dist n/a");
    } else {
        snprintf(col[1][1], sizeof col[1][1], "last: quiet");
    }
    snprintf(col[1][2], sizeof col[1][2], "today: %d strike%s", s->wh.today, s->wh.today == 1 ? "" : "s");
    if (s->wh.have_sensor) {
        if (s->wh.have_rssi)
            snprintf(col[1][3], sizeof col[1][3], "batt: %s  RSSI %.0fdB",
                     s->wh.have_batt ? (s->wh.battery_ok ? "ok" : "LOW") : "?", s->wh.rssi);
        else
            snprintf(col[1][3], sizeof col[1][3], "batt: %s",
                     s->wh.have_batt ? (s->wh.battery_ok ? "ok" : "LOW") : "?");
    } else {
        snprintf(col[1][3], sizeof col[1][3], "batt: --  (WH57 ETA)");
    }
    rf_spark_get(&s->sp_lt, v->now, vals);
    rf_spark_render(vals, v->ascii, spark, sizeof spark);
    snprintf(col[1][4], sizeof col[1][4], "6h: %s", spark);

    snprintf(col[2][0], sizeof col[2][0], "METEOR (%.3f MHz)", s->cfg.meteor_mhz);
    int pings_hr = 0;
    for (int i = 0; i < s->met.pings.n; i++) {
        int idx = (s->met.pings.head - s->met.pings.n + i + 2 * RF_HIST_MAX) % RF_HIST_MAX;
        if (v->now - s->met.pings.t[idx] <= 3600 && s->met.pings.t[idx] <= v->now + 5)
            pings_hr++;
    }
    if (s->src_seen[2])
        snprintf(col[2][1], sizeof col[2][1], "rate:  %d pings/hr", pings_hr);
    else
        snprintf(col[2][1], sizeof col[2][1], "rate:  -- pings/hr");
    if (s->met.have_best && v->now - s->met.best_t <= 6 * 3600)
        snprintf(col[2][2], sizeof col[2][2], "best: %+.0f dB (%.1fs)", s->met.best_snr, s->met.best_dur);
    else
        snprintf(col[2][2], sizeof col[2][2], "best: --");
    rf_spark_get(&s->sp_met, v->now, vals);
    rf_spark_render(vals, v->ascii, spark, sizeof spark);
    snprintf(col[2][3], sizeof col[2][3], "6h: %s", spark);
    col[2][4][0] = '\0';

    for (int r = 0; r < 5; r++) {
        cell line;
        cell_reset(&line);
        cell_puts(&line, " ");
        for (int k = 0; k < 3; k++) {
            cell cc;
            cell_reset(&cc);
            cell_puts(&cc, col[k][r]);
            cell_clip(&cc, cw);
            if (k < 2)
                cell_pad(&cc, cw);
            cell_puts(&line, cc.txt);
            if (k < 2)
                cell_puts(&line, " | ");
        }
        emit_line(f, &line, r == 0 ? SEV_NORMAL : SEV_NORMAL);
    }
}

static const char *tag_name(rf_tag t)
{
    switch (t) {
    case TAG_MET: return "MET";
    case TAG_VLF: return "VLF";
    case TAG_433: return "433";
    case TAG_SYS:
    default: return "SYS";
    }
}

static bool event_visible(const rf_event *e, const rf_view *v)
{
    if (e->heartbeat && !v->verbose)
        return false;
    switch (v->filter) {
    case FILT_ALERTS: return e->alert;
    case FILT_VLF: return e->tag == TAG_VLF;
    case FILT_433: return e->tag == TAG_433;
    case FILT_MET: return e->tag == TAG_MET;
    case FILT_ALL:
    default: return true;
    }
}

static void event_log(const rf_state *s, const rf_view *v, frame *f, int last_line)
{
    int shown = 0;
    int order[RF_LOG_MAX];
    int nord = 0;
    /* newest first (by timestamp; ties keep insertion order, newest inserted first) */
    for (int i = 0; i < s->log_n; i++)
        order[nord++] = (s->log_head - 1 - i + 2 * RF_LOG_MAX) % RF_LOG_MAX;
    for (int i = 1; i < nord; i++) {
        int key = order[i];
        int j = i - 1;
        while (j >= 0 && s->log[order[j]].t < s->log[key].t) {
            order[j + 1] = order[j];
            j--;
        }
        order[j + 1] = key;
    }
    for (int i = 0; i < nord && f->line < last_line; i++) {
        int idx = order[i];
        const rf_event *e = &s->log[idx];
        if (!event_visible(e, v))
            continue;
        char ts[16];
        fmt_clock(e->t, v->show_utc, true, ts, sizeof ts);
        cell c;
        cell_reset(&c);
        char head[48];
        snprintf(head, sizeof head, " %s [%s] ", ts, tag_name(e->tag));
        cell_puts(&c, head);
        cell_puts(&c, e->text);
        emit_line(f, &c, e->sev);
        shown++;
    }
    if (shown == 0 && f->line < last_line) {
        static const char *const fn[FILT_COUNT] = { "ALL", "ALERTS", "VLF", "433", "MET" };
        char msg[96];
        snprintf(msg, sizeof msg, " (no events%s%s)", v->filter == FILT_ALL ? "" : " for filter ",
                 v->filter == FILT_ALL ? "" : fn[v->filter]);
        emit_text(f, msg, SEV_DIM);
    }
    while (f->line < last_line)
        emit_text(f, "", SEV_NORMAL);
}

size_t rf_render(const rf_state *s, const rf_view *v, char *out, size_t outsz)
{
    frame f;
    f.out = out;
    f.cap = outsz;
    f.len = 0;
    f.plain = v->plain;
    f.cols = v->cols;
    f.rows = v->rows;
    f.line = 0;
    if (outsz == 0)
        return 0;
    out[0] = '\0';
    if (f.cols > MAXW)
        f.cols = MAXW;
    if (f.cols < 20)
        f.cols = 20;
    if (f.rows < 4)
        f.rows = 4;

    cell top;
    rf_sev sev;
    top_bar(s, v, &top, &sev);
    emit_line(&f, &top, sev);

    if (f.rows >= 10) {
        emit_divider(&f);
        panel(s, v, &f);
        emit_divider(&f);
        event_log(s, v, &f, f.rows - 2);
        emit_divider(&f);
    } else {
        /* very short terminal: log only */
        event_log(s, v, &f, f.rows - 1);
    }
    static const char *const fn[FILT_COUNT] = { "ALL", "ALERTS", "VLF", "433", "MET" };
    char keys[200];
    if (f.cols >= 70)
        snprintf(keys, sizeof keys, " [f] filter  [a] bell: %s  [u] utc/pt  [v] verbose  [c] ack  [q] quit",
                 v->bell ? "on" : "off");
    else
        snprintf(keys, sizeof keys, " [f]%s [a]bell:%s [u]%s [v]%s [c]ack [q]quit",
                 fn[v->filter], v->bell ? "on" : "off", v->show_utc ? "utc" : "pt", v->verbose ? "on" : "off");
    if (v->filter != FILT_ALL && f.cols >= 70) {
        char fk[200];
        snprintf(fk, sizeof fk, " [f] filter:%s  [a] bell: %s  [u] utc/pt  [v] verbose  [c] ack  [q] quit",
                 fn[v->filter], v->bell ? "on" : "off");
        if ((int)strlen(fk) <= f.cols)
            snprintf(keys, sizeof keys, "%s", fk);
    }
    emit_text(&f, keys, SEV_NORMAL);
    while (f.line < f.rows)
        emit_text(&f, "", SEV_NORMAL);
    return f.len;
}

/* Verify only monochrome SGR attributes are used: 0, 1, 2, 7, 22, 27. */
bool rf_ansi_monochrome_ok(const char *s, char *why, size_t whysz)
{
    while ((s = strchr(s, '\x1b')) != NULL) {
        s++;
        if (*s != '[') {
            if (*s == ']' || *s == '(' || *s == ')') {
                snprintf(why, whysz, "non-CSI escape");
                return false;
            }
            continue;
        }
        s++;
        const char *start = s;
        while (*s && !(*s >= '@' && *s <= '~'))
            s++;
        if (*s == 'm') {
            char params[64];
            size_t n = (size_t)(s - start);
            if (n >= sizeof params)
                n = sizeof params - 1;
            memcpy(params, start, n);
            params[n] = '\0';
            char *save = NULL;
            char *tok = strtok_r(params, ";", &save);
            if (!tok && n == 0)
                continue; /* ESC[m == reset */
            while (tok) {
                int val = atoi(tok);
                if (!(val == 0 || val == 1 || val == 2 || val == 7 || val == 22 || val == 27)) {
                    snprintf(why, whysz, "SGR %d not monochrome", val);
                    return false;
                }
                tok = strtok_r(NULL, ";", &save);
            }
        }
    }
    return true;
}
