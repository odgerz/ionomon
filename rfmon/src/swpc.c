/* swpc.c - NOAA SWPC Kp + GOES X-ray parsers and optional non-blocking --swpc poller */
#define _POSIX_C_SOURCE 200809L
#define _GNU_SOURCE
#define _DEFAULT_SOURCE
#include "rfmon.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SWPC_KP_URL "https://services.swpc.noaa.gov/products/noaa-planetary-k-index.json"
#define SWPC_XRAY_URL "https://services.swpc.noaa.gov/json/goes/primary/xrays-6-hour.json"
#define SWPC_MAX_BODY (4u * 1024u * 1024u)
#define SWPC_POLL_SEC 300

/* ---------------- flare class ---------------- */
bool rf_goes_flux_class(double flux, char *out, size_t outsz)
{
    if (!out || outsz == 0)
        return false;
    out[0] = '\0';
    if (!isfinite(flux) || flux < 0.0)
        return false;
    char letter;
    double decade;
    if (flux >= 1e-4) { letter = 'X'; decade = 1e-4; }
    else if (flux >= 1e-5) { letter = 'M'; decade = 1e-5; }
    else if (flux >= 1e-6) { letter = 'C'; decade = 1e-6; }
    else if (flux >= 1e-7) { letter = 'B'; decade = 1e-7; }
    else { letter = 'A'; decade = 1e-8; }
    double mag = flux / decade;
    /* keep the printed magnitude inside its own letter (C9.97 -> C9.9, not C10.0) */
    if (letter != 'X' && mag >= 9.95)
        mag = 9.9;
    if (letter == 'A' && mag < 0.05)
        mag = 0.0;
    snprintf(out, outsz, "%c%.1f", letter, mag);
    return true;
}

/* ---------------- small JSON helpers ---------------- */
static const char *skip_ws(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
        p++;
    return p;
}

/* Parse a JSON number (or quoted number) at p. */
static bool num_at(const char *p, double *out)
{
    p = skip_ws(p);
    if (*p == '"')
        p++;
    char *end = NULL;
    errno = 0;
    double v = strtod(p, &end);
    if (end == p || errno == ERANGE || !isfinite(v))
        return false;
    *out = v;
    return true;
}

/* Find the next occurrence of "key" used as an object key (followed by ':'). */
static const char *next_key_value(const char *p, const char *key)
{
    size_t kl = strlen(key);
    char pat[66];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    kl = strlen(pat);
    while ((p = strstr(p, pat)) != NULL) {
        const char *q = skip_ws(p + kl);
        if (*q == ':')
            return skip_ws(q + 1);
        p += kl;
    }
    return NULL;
}

/* Latest planetary Kp. Supports the current object-array feed
 *   [{"time_tag":"...","Kp":2.33,...}, ...]
 * and the legacy row feed
 *   [["time_tag","Kp","a_running","station_count"],["2026-..","2.33",..],..]
 */
bool rf_swpc_parse_kp(const char *json, double *kp)
{
    if (!json || !kp)
        return false;
    const char *p = skip_ws(json);
    if (*p != '[')
        return false;

    bool found = false;
    double last = 0.0;
    const char *v = json;
    while ((v = next_key_value(v, "Kp")) != NULL) {
        double d;
        if (num_at(v, &d) && d >= 0.0 && d <= 9.0) {
            last = d;
            found = true;
        }
    }
    if (found) {
        *kp = last;
        return true;
    }

    /* legacy: rows are ["time", Kp, ...]; skip the header row */
    p = skip_ws(p + 1);
    bool header_skipped = false;
    while (*p) {
        p = skip_ws(p);
        if (*p == ']')
            break;
        if (*p == ',') { p++; continue; }
        if (*p != '[')
            return found;
        p = skip_ws(p + 1);
        /* first element: string or number */
        if (*p == '"') {
            p++;
            while (*p && *p != '"') {
                if (*p == '\\' && p[1]) p++;
                p++;
            }
            if (*p == '"') p++;
        } else {
            while (*p && *p != ',' && *p != ']') p++;
        }
        p = skip_ws(p);
        if (*p == ',') {
            p++;
            double d;
            bool ok = num_at(p, &d);
            if (!header_skipped) {
                header_skipped = true;
                /* header's second cell is the string "Kp": num_at fails on it */
                if (ok && d >= 0.0 && d <= 9.0) { last = d; found = true; }
            } else if (ok && d >= 0.0 && d <= 9.0) {
                last = d;
                found = true;
            }
        }
        /* advance to end of this row */
        while (*p && *p != ']') p++;
        if (*p == ']') p++;
    }
    if (found)
        *kp = last;
    return found;
}

/* Latest GOES long-channel (0.1-0.8 nm) X-ray flux in W/m^2 from
 *   [{"time_tag":"...","flux":1.2e-06,...,"energy":"0.1-0.8nm"}, ...]
 * Records are chronological; the last 0.1-0.8nm record wins. If the feed has
 * no "energy" fields at all, the last "flux" is used.
 */
bool rf_swpc_parse_xray(const char *json, double *flux)
{
    if (!json || !flux)
        return false;
    const char *p = skip_ws(json);
    if (*p != '[')
        return false;

    bool any_energy = strstr(json, "\"energy\"") != NULL;
    bool found = false;
    double last = 0.0;
    const char *obj = json;
    while ((obj = strchr(obj, '{')) != NULL) {
        const char *end = strchr(obj, '}');
        if (!end)
            break;
        size_t len = (size_t)(end - obj) + 1;
        if (len < 4096) {
            char buf[4096];
            memcpy(buf, obj, len);
            buf[len] = '\0';
            bool want = true;
            if (any_energy) {
                const char *e = next_key_value(buf, "energy");
                want = e && *e == '"' && strncmp(e + 1, "0.1-0.8nm", 9) == 0;
            }
            if (want) {
                const char *f = next_key_value(buf, "flux");
                double d;
                if (f && num_at(f, &d) && d >= 0.0) {
                    last = d;
                    found = true;
                }
            }
        }
        obj = end + 1;
    }
    if (found)
        *flux = last;
    return found;
}

/* ---------------- HTTP via curl (fork/exec, no shell) ---------------- */
static const char *env_or(const char *name, const char *dflt)
{
    const char *v = getenv(name);
    return (v && *v) ? v : dflt;
}

/* Fetch url into a malloc'd NUL-terminated buffer. Returns NULL on failure.
 * Gives up early if *stop becomes non-zero. */
static char *fetch_url(const char *url, const _Atomic int *stop)
{
    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC) != 0)
        return NULL;
    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return NULL;
    }
    if (pid == 0) {
        int devnull = open("/dev/null", O_WRONLY);
        dup2(pfd[1], STDOUT_FILENO);
        if (devnull >= 0)
            dup2(devnull, STDERR_FILENO);
        execlp("curl", "curl", "-fsS", "--max-time", "5", "--", url, (char *)NULL);
        _exit(127);
    }
    close(pfd[1]);
    fcntl(pfd[0], F_SETFL, fcntl(pfd[0], F_GETFL) | O_NONBLOCK);

    size_t cap = 65536, len = 0;
    char *buf = malloc(cap);
    bool ok = buf != NULL;
    bool eof = false;
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    while (ok && !eof) {
        if (stop && atomic_load(stop)) { ok = false; break; }
        struct timespec tn;
        clock_gettime(CLOCK_MONOTONIC, &tn);
        if (tn.tv_sec - t0.tv_sec > 12) { ok = false; break; } /* hard cap beyond curl's own 5 s */
        struct pollfd pf = { pfd[0], POLLIN, 0 };
        int pr = poll(&pf, 1, 200);
        if (pr < 0 && errno != EINTR) { ok = false; break; }
        if (pr <= 0) continue;
        for (;;) {
            if (len + 1 >= cap) {
                if (cap >= SWPC_MAX_BODY) { ok = false; break; }
                size_t nc = cap * 2;
                char *nb = realloc(buf, nc);
                if (!nb) { ok = false; break; }
                buf = nb;
                cap = nc;
            }
            ssize_t r = read(pfd[0], buf + len, cap - len - 1);
            if (r > 0) { len += (size_t)r; continue; }
            if (r == 0) { eof = true; break; }
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            ok = false;
            break;
        }
    }
    close(pfd[0]);

    int status = 0;
    if (!ok || !eof)
        kill(pid, SIGKILL);
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
        ;
    if (!ok || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        free(buf);
        return NULL;
    }
    buf[len] = '\0';
    return buf;
}

/* ---------------- poller thread ---------------- */
struct rf_swpc {
    pthread_t th;
    bool started;
    _Atomic int stop;
    pthread_mutex_t mu;
    bool pend_kp, pend_goes, pend_log;
    double kp;
    char goes[12];
    char logmsg[120];
    bool was_offline;
    bool ever_ok;
};

static void publish_log(rf_swpc *w, const char *msg)
{
    pthread_mutex_lock(&w->mu);
    snprintf(w->logmsg, sizeof w->logmsg, "%s", msg);
    w->pend_log = true;
    pthread_mutex_unlock(&w->mu);
}

static void poll_once(rf_swpc *w)
{
    bool kp_ok = false, xr_ok = false;
    double kp = 0.0, flux = 0.0;
    char cls[12] = "";

    char *body = fetch_url(env_or("RFMON_SWPC_KP_URL", SWPC_KP_URL), &w->stop);
    if (body) {
        kp_ok = rf_swpc_parse_kp(body, &kp);
        free(body);
    }
    if (atomic_load(&w->stop))
        return;
    body = fetch_url(env_or("RFMON_SWPC_XRAY_URL", SWPC_XRAY_URL), &w->stop);
    if (body) {
        xr_ok = rf_swpc_parse_xray(body, &flux) && rf_goes_flux_class(flux, cls, sizeof cls);
        free(body);
    }
    if (atomic_load(&w->stop))
        return;

    pthread_mutex_lock(&w->mu);
    if (kp_ok) { w->kp = kp; w->pend_kp = true; }
    if (xr_ok) { snprintf(w->goes, sizeof w->goes, "%s", cls); w->pend_goes = true; }
    pthread_mutex_unlock(&w->mu);

    if (kp_ok || xr_ok) {
        if (w->was_offline || !w->ever_ok) {
            char msg[120];
            snprintf(msg, sizeof msg, "SWPC online    Kp %s  GOES %s",
                     kp_ok ? "ok" : "--", xr_ok ? cls : "--");
            publish_log(w, msg);
        }
        w->was_offline = !(kp_ok && xr_ok);
        w->ever_ok = true;
    } else if (!w->was_offline) {
        publish_log(w, w->ever_ok ? "SWPC offline   keeping last Kp / GOES"
                                  : "SWPC offline   Kp / GOES unavailable");
        w->was_offline = true;
    }
}

static void *swpc_thread(void *arg)
{
    rf_swpc *w = arg;
    while (!atomic_load(&w->stop)) {
        poll_once(w);
        for (int i = 0; i < SWPC_POLL_SEC * 5 && !atomic_load(&w->stop); i++) {
            struct timespec ts = { 0, 200 * 1000 * 1000 };
            nanosleep(&ts, NULL);
        }
    }
    return NULL;
}

rf_swpc *rf_swpc_start(void)
{
    rf_swpc *w = calloc(1, sizeof *w);
    if (!w)
        return NULL;
    pthread_mutex_init(&w->mu, NULL);
    atomic_init(&w->stop, 0);
    if (pthread_create(&w->th, NULL, swpc_thread, w) != 0) {
        pthread_mutex_destroy(&w->mu);
        free(w);
        return NULL;
    }
    w->started = true;
    return w;
}

void rf_swpc_apply(rf_swpc *w, rf_state *s, time_t now)
{
    if (!w)
        return;
    pthread_mutex_lock(&w->mu);
    bool pk = w->pend_kp, pg = w->pend_goes, pl = w->pend_log;
    double kp = w->kp;
    char goes[12];
    char msg[120];
    snprintf(goes, sizeof goes, "%s", w->goes);
    snprintf(msg, sizeof msg, "%s", w->logmsg);
    w->pend_kp = w->pend_goes = w->pend_log = false;
    pthread_mutex_unlock(&w->mu);
    if (pk)
        rf_set_kp(s, kp);
    if (pg)
        rf_set_goes(s, now, goes);
    if (pl)
        rf_log(s, now, TAG_SYS, SEV_NORMAL, false, "%s", msg);
}

void rf_swpc_stop(rf_swpc *w)
{
    if (!w)
        return;
    atomic_store(&w->stop, 1);
    if (w->started)
        pthread_join(w->th, NULL);
    pthread_mutex_destroy(&w->mu);
    free(w);
}
