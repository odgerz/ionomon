/* physics.c - solar elevation, VLF/SID detection, WH57 lightning, meteors, sparklines */
#define _POSIX_C_SOURCE 200809L
#include "rfmon.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define RF_PI 3.14159265358979323846
#define DEG (RF_PI / 180.0)

void rf_hist_push(rf_hist *h, time_t t, double v)
{
    h->t[h->head] = t;
    h->v[h->head] = v;
    h->head = (h->head + 1) % RF_HIST_MAX;
    if (h->n < RF_HIST_MAX)
        h->n++;
}

static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a;
    double y = *(const double *)b;
    return (x > y) - (x < y);
}

double rf_median(const double *v, int n)
{
    double tmp[RF_HIST_MAX];
    if (n <= 0)
        return 0.0;
    if (n > RF_HIST_MAX)
        n = RF_HIST_MAX;
    memcpy(tmp, v, (size_t)n * sizeof(double));
    qsort(tmp, (size_t)n, sizeof(double), cmp_double);
    if (n % 2 == 1)
        return tmp[n / 2];
    return 0.5 * (tmp[n / 2 - 1] + tmp[n / 2]);
}

/* median of samples with from <= t <= to */
double rf_hist_median_window(const rf_hist *h, time_t from, time_t to)
{
    double tmp[RF_HIST_MAX];
    int n = 0;
    for (int i = 0; i < h->n; i++) {
        int idx = (h->head - h->n + i + 2 * RF_HIST_MAX) % RF_HIST_MAX;
        if (h->t[idx] >= from && h->t[idx] <= to)
            tmp[n++] = h->v[idx];
    }
    return rf_median(tmp, n);
}

static int hist_count_window(const rf_hist *h, time_t from, time_t to)
{
    int n = 0;
    for (int i = 0; i < h->n; i++) {
        int idx = (h->head - h->n + i + 2 * RF_HIST_MAX) % RF_HIST_MAX;
        if (h->t[idx] >= from && h->t[idx] <= to)
            n++;
    }
    return n;
}

/* ---------------- solar elevation (NOAA solar position algorithm) --------- */
double rf_solar_elevation(time_t t, double lat, double lon)
{
    double jd = (double)t / 86400.0 + 2440587.5;
    double jc = (jd - 2451545.0) / 36525.0;
    double l0 = fmod(280.46646 + jc * (36000.76983 + jc * 0.0003032), 360.0);
    double m = 357.52911 + jc * (35999.05029 - 0.0001537 * jc);
    double e = 0.016708634 - jc * (0.000042037 + 0.0000001267 * jc);
    double c = sin(m * DEG) * (1.914602 - jc * (0.004817 + 0.000014 * jc))
             + sin(2.0 * m * DEG) * (0.019993 - 0.000101 * jc)
             + sin(3.0 * m * DEG) * 0.000289;
    double true_long = l0 + c;
    double omega = 125.04 - 1934.136 * jc;
    double lambda = true_long - 0.00569 - 0.00478 * sin(omega * DEG);
    double eps0 = 23.0 + (26.0 + (21.448 - jc * (46.815 + jc * (0.00059 - jc * 0.001813))) / 60.0) / 60.0;
    double eps = eps0 + 0.00256 * cos(omega * DEG);
    double decl = asin(sin(eps * DEG) * sin(lambda * DEG));
    double y = tan(eps / 2.0 * DEG);
    y *= y;
    double eqtime = 4.0 * (y * sin(2.0 * l0 * DEG) - 2.0 * e * sin(m * DEG)
                  + 4.0 * e * y * sin(m * DEG) * cos(2.0 * l0 * DEG)
                  - 0.5 * y * y * sin(4.0 * l0 * DEG)
                  - 1.25 * e * e * sin(2.0 * m * DEG)) / DEG;
    double secs = fmod((double)t, 86400.0);
    if (secs < 0)
        secs += 86400.0;
    double minutes = secs / 60.0;
    double tst = fmod(minutes + eqtime + 4.0 * lon, 1440.0);
    if (tst < 0)
        tst += 1440.0;
    double ha = tst / 4.0 - 180.0;
    double cosz = sin(lat * DEG) * sin(decl) + cos(lat * DEG) * cos(decl) * cos(ha * DEG);
    if (cosz > 1.0) cosz = 1.0;
    if (cosz < -1.0) cosz = -1.0;
    double zenith = acos(cosz) / DEG;
    double elev = 90.0 - zenith;
    /* atmospheric refraction correction (NOAA) */
    double refr;
    if (elev > 85.0) {
        refr = 0.0;
    } else {
        double te = tan(elev * DEG);
        if (elev > 5.0)
            refr = 58.1 / te - 0.07 / (te * te * te) + 0.000086 / (te * te * te * te * te);
        else if (elev > -0.575)
            refr = 1735.0 + elev * (-518.2 + elev * (103.4 + elev * (-12.79 + elev * 0.711)));
        else
            refr = -20.772 / te;
        refr /= 3600.0;
    }
    return elev + refr;
}

/* ---------------- log ---------------- */
void rf_log(rf_state *s, time_t t, rf_tag tag, rf_sev sev, bool heartbeat, const char *fmt, ...)
{
    rf_event *e = &s->log[s->log_head];
    va_list ap;
    e->t = t;
    e->tag = tag;
    e->sev = sev;
    e->heartbeat = heartbeat;
    e->alert = (sev >= SEV_BOLD);
    va_start(ap, fmt);
    vsnprintf(e->text, sizeof e->text, fmt, ap);
    va_end(ap);
    s->log_head = (s->log_head + 1) % RF_LOG_MAX;
    if (s->log_n < RF_LOG_MAX)
        s->log_n++;
    if (sev == SEV_INVERT)
        s->alert_serial++;
}

void rf_state_init(rf_state *s, const rf_cfg *cfg)
{
    memset(s, 0, sizeof *s);
    s->cfg = *cfg;
    s->b[RF_NLK].name = "NLK";
    s->b[RF_NLK].khz = 24.8;
    s->b[RF_NLK].skywave = false;
    s->b[RF_NPM].name = "NPM";
    s->b[RF_NPM].khz = 21.4;
    s->b[RF_NPM].skywave = true;
    s->b[RF_NML].name = "NML";
    s->b[RF_NML].khz = 25.2;
    s->b[RF_NML].skywave = true;
    s->sid.beacon = RF_NPM;
    s->wh.today_yday = -1;
}

int rf_beacon_index(const char *name)
{
    if (!name)
        return -1;
    for (int i = 0; i < RF_NB; i++) {
        static const char *names[RF_NB] = { "NLK", "NPM", "NML" };
        if (strcasecmp(name, names[i]) == 0)
            return i;
    }
    if (strncmp(name, "24.8", 4) == 0) return RF_NLK;
    if (strncmp(name, "21.4", 4) == 0) return RF_NPM;
    if (strncmp(name, "25.2", 4) == 0) return RF_NML;
    return -1;
}

char rf_trend(const rf_beacon *b)
{
    if (!b->have || !b->have_base)
        return '=';
    if (b->delta >= 1.0)
        return 'U';
    if (b->delta <= -1.0)
        return 'D';
    return '=';
}

double rf_km_to_mi(double km)
{
    return km * 0.621371;
}

const char *rf_kp_word(double kp)
{
    if (kp < 3.0) return "quiet";
    if (kp < 4.0) return "unsettled";
    if (kp < 5.0) return "active";
    if (kp < 6.0) return "G1 storm";
    if (kp < 7.0) return "G2 storm";
    if (kp < 8.0) return "G3 storm";
    if (kp < 9.0) return "G4 storm";
    return "G5 storm";
}

/* GOES class -> numeric level where C1.0 = 1, M1.0 = 10, X1.0 = 100 */
double rf_goes_level(const char *cls)
{
    if (!cls)
        return -1.0;
    while (*cls == ' ')
        cls++;
    char c = *cls;
    if (c >= 'a' && c <= 'z')
        c = (char)(c - 'a' + 'A');
    double mult;
    switch (c) {
    case 'A': mult = 0.01; break;
    case 'B': mult = 0.1; break;
    case 'C': mult = 1.0; break;
    case 'M': mult = 10.0; break;
    case 'X': mult = 100.0; break;
    default: return -1.0;
    }
    const char *p = cls + 1;
    double mag = 1.0;
    if (*p) {
        char *end = NULL;
        mag = strtod(p, &end);
        if (end == p || !isfinite(mag) || mag < 0.0)
            return -1.0;
    }
    return mult * mag;
}

void rf_set_kp(rf_state *s, double kp)
{
    if (isfinite(kp) && kp >= 0.0 && kp <= 9.0) {
        s->kp = kp;
        s->have_kp = true;
    }
}

void rf_set_goes(rf_state *s, time_t t, const char *cls)
{
    if (rf_goes_level(cls) < 0.0)
        return;
    while (*cls == ' ')
        cls++;
    snprintf(s->goes, sizeof s->goes, "%s", cls);
    if (s->goes[0] >= 'a' && s->goes[0] <= 'z')
        s->goes[0] = (char)(s->goes[0] - 'a' + 'A');
    s->have_goes = true;
    s->goes_t = t;
}

/* ---------------- SID logic ---------------- */
static bool goes_confirms(const rf_state *s, time_t now)
{
    if (!s->have_goes)
        return false;
    if (now - s->goes_t > 30 * 60 || s->goes_t - now > 30 * 60)
        return false;
    return rf_goes_level(s->goes) >= 5.0;
}

static void sid_evaluate(rf_state *s, time_t now)
{
    double elev = rf_solar_elevation(now, s->cfg.lat, s->cfg.lon);
    bool daylight = elev > 0.0;
    int shifted = 0;
    int best = -1;
    double best_abs = -1.0;
    int sky = -1;

    for (int i = 0; i < RF_NB; i++) {
        rf_beacon *b = &s->b[i];
        if (b->shift_t != 0 && now - b->shift_t <= 300 && now >= b->shift_t - 5) {
            shifted++;
            if (fabs(b->shift_delta) > best_abs) {
                best_abs = fabs(b->shift_delta);
                best = i;
            }
        }
        if (b->skywave && b->big_t != 0 && now - b->big_t <= 300 && now >= b->big_t - 5) {
            if (sky < 0 || fabs(b->big_delta) > fabs(s->b[sky].big_delta))
                sky = i;
        }
    }

    bool trig_a = shifted >= 2;
    bool trig_b = sky >= 0 && goes_confirms(s, now);
    if (!trig_a && !trig_b)
        return;

    int pick = trig_a ? best : sky;
    double d = trig_a ? s->b[best].shift_delta : s->b[sky].big_delta;
    /* prefer a skywave beacon for display when it is one of the shifted ones */
    if (trig_a) {
        for (int i = 0; i < RF_NB; i++) {
            rf_beacon *b = &s->b[i];
            if (b->skywave && b->shift_t != 0 && now - b->shift_t <= 300 &&
                fabs(b->shift_delta) >= 2.0) {
                pick = i;
                d = b->shift_delta;
                break;
            }
        }
    }

    if (s->sid.active) {
        if (fabs(d) > fabs(s->sid.peak_delta))
            s->sid.peak_delta = d;
        return;
    }

    if (!daylight) {
        static time_t last_night_log = 0;
        if (now - last_night_log > 600 || last_night_log == 0) {
            rf_log(s, now, TAG_VLF, SEV_NORMAL, false,
                   "%s %.1fk %+.1f dB  night jump ignored (sun %.1f deg)",
                   s->b[pick].name, s->b[pick].khz, d, elev);
            last_night_log = now;
        }
        return;
    }

    s->sid.active = true;
    s->sid.onset = now;
    s->sid.beacon = pick;
    s->sid.onset_delta = d;
    s->sid.peak_delta = d;
    s->sid.calm_since = 0;
    if (trig_a)
        snprintf(s->sid.reason, sizeof s->sid.reason, "%d beacons shifted", shifted);
    else
        snprintf(s->sid.reason, sizeof s->sid.reason, "skywave + GOES %s", s->goes);

    if (s->have_goes && goes_confirms(s, now))
        rf_log(s, now, TAG_VLF, SEV_INVERT, false,
               "SID onset  %s %.1fk %+.1f dB  GOES %s  (%s)",
               s->b[pick].name, s->b[pick].khz, d, s->goes, s->sid.reason);
    else
        rf_log(s, now, TAG_VLF, SEV_INVERT, false,
               "SID onset  %s %.1fk %+.1f dB  (%s)",
               s->b[pick].name, s->b[pick].khz, d, s->sid.reason);
}

/* Drop flare-period samples that deviate >= 1 dB from the frozen quiet baseline
 * from a beacon's baseline history.  Covers samples stored before the SID was
 * confirmed (the onset sample itself, and the leading edge up to 5 min earlier,
 * which is the confirmation window). */
static void hist_prune_flare(rf_hist *h, time_t from, time_t to, double baseline)
{
    time_t kt[RF_HIST_MAX];
    double kv[RF_HIST_MAX];
    int keep = 0;
    for (int i = 0; i < h->n; i++) {
        int idx = (h->head - h->n + i + 2 * RF_HIST_MAX) % RF_HIST_MAX;
        bool flare = h->t[idx] >= from && h->t[idx] <= to &&
                     fabs(h->v[idx] - baseline) >= 1.0;
        if (!flare) {
            kt[keep] = h->t[idx];
            kv[keep] = h->v[idx];
            keep++;
        }
    }
    if (keep == h->n)
        return;
    for (int i = 0; i < keep; i++) {
        h->t[i] = kt[i];
        h->v[i] = kv[i];
    }
    h->n = keep;
    h->head = keep % RF_HIST_MAX;
}

/* Called whenever a SID stops being active (auto-clear or manual ack): scrub
 * flare-period samples so the rolling baseline stays anchored to the frozen
 * pre-flare quiet level instead of bouncing to the flare level. */
void rf_sid_release(rf_state *s, time_t now)
{
    if (!s->sid.active)
        return;
    s->sid.active = false;
    s->sid.calm_since = 0;
    time_t from = s->sid.onset - 300;
    for (int i = 0; i < RF_NB; i++) {
        rf_beacon *b = &s->b[i];
        if (b->have_base)
            hist_prune_flare(&b->hist, from, now, b->baseline);
        b->shift_t = 0;
        b->big_t = 0;
    }
}

void rf_sid_tick(rf_state *s, time_t now)
{
    if (!s->sid.active)
        return;
    bool calm = true;
    for (int i = 0; i < RF_NB; i++) {
        if (s->b[i].have && s->b[i].have_base && fabs(s->b[i].delta) >= 1.0)
            calm = false;
    }
    if (calm) {
        if (s->sid.calm_since == 0)
            s->sid.calm_since = now;
    } else {
        s->sid.calm_since = 0;
    }
    bool clear_calm = s->sid.calm_since != 0 && now - s->sid.calm_since >= 300;
    bool clear_max = now - s->sid.onset >= 45 * 60;
    if (clear_calm || clear_max) {
        long mins = (long)((now - s->sid.onset) / 60);
        rf_log(s, now, TAG_VLF, SEV_NORMAL, false, "SID ended  %s %.1fk  after %ldm (%s)",
               s->b[s->sid.beacon].name, s->b[s->sid.beacon].khz, mins,
               clear_calm ? "recovered" : "45m max");
        rf_sid_release(s, now);
    }
}

void rf_vlf_sample(rf_state *s, time_t t, int bi, double snr)
{
    if (bi < 0 || bi >= RF_NB || !isfinite(snr))
        return;
    rf_beacon *b = &s->b[bi];
    s->src_seen[0] = true;
    s->src_last[0] = t;

    /* baseline: median of the preceding 15 minutes, excluding the last 60 s */
    /* While a SID is active, hold the pre-flare baseline so a long (25-40 min)
     * M-class flare is not absorbed into the rolling 15-min median and the SID
     * is not auto-cleared early while the signal is still elevated. */
    int nbase = hist_count_window(&b->hist, t - 15 * 60, t - 60);
    if (!(s->sid.active && b->have_base)) {
        if (nbase >= 3) {
            b->baseline = rf_hist_median_window(&b->hist, t - 15 * 60, t - 60);
            b->have_base = true;
        } else if (!b->have_base && b->hist.n >= 3) {
            b->baseline = rf_hist_median_window(&b->hist, t - 15 * 60, t);
            b->have_base = true;
        }
    }
    /* Do not record elevated flare samples into the baseline history while a SID
     * is active: the baseline is frozen, and if flare samples were stored, the
     * rolling median would jump to the flare level as soon as the SID clears
     * and read the recovered quiet signal as a phantom negative SID.
     * Quiet samples (|delta| < 1 dB, the recovery/calm band) are still kept. */
    if (!(s->sid.active && b->have_base && fabs(snr - b->baseline) >= 1.0))
        rf_hist_push(&b->hist, t, snr);
    b->snr = snr;
    b->have = true;
    b->last_sample = t;
    b->delta = b->have_base ? snr - b->baseline : 0.0;

    bool was_off = b->tx_off;
    b->tx_off = b->have_base && b->delta <= -15.0;
    if (b->tx_off && !was_off) {
        rf_log(s, t, TAG_VLF, SEV_BOLD, false, "%s %.1fk  %.1f dB cliff  transmitter off? (not SID)",
               b->name, b->khz, b->delta);
        b->shift_t = 0;
        b->big_t = 0;
    } else if (!b->tx_off && was_off) {
        rf_log(s, t, TAG_VLF, SEV_NORMAL, false, "%s %.1fk  back on air  %+.1f dB", b->name, b->khz, snr);
    }

    if (b->have_base && !b->tx_off) {
        if (fabs(b->delta) >= 2.0) {
            b->shift_t = t;
            b->shift_delta = b->delta;
        }
        /* fabs(): a skywave dip counts by magnitude too, same as a rise */
        if (b->skywave && fabs(b->delta) >= 2.5) {
            b->big_t = t;
            b->big_delta = b->delta;
        }
        if (b->delta >= 2.0 && fabs(b->shift_delta - b->delta) < 0.05) {
            /* rising notice once per shift episode */
        }
    }
    rf_spark_add(&s->sp_vlf, t, fabs(b->delta), false);
    sid_evaluate(s, t);
    rf_sid_tick(s, t);
}

void rf_sferics_sample(rf_state *s, time_t t, double per_min, double peak_khz)
{
    if (!isfinite(per_min) || per_min < 0.0)
        return;
    s->src_seen[0] = true;
    s->src_last[0] = t;
    double base = 0.0;
    int nb = hist_count_window(&s->sf.base, t - 30 * 60, t - 60);
    if (nb >= 3)
        base = rf_hist_median_window(&s->sf.base, t - 30 * 60, t - 60);
    rf_hist_push(&s->sf.base, t, per_min);
    s->sf.have = true;
    s->sf.rate = per_min;
    s->sf.peak_khz = peak_khz;
    rf_spark_add(&s->sp_vlf, t, per_min, false);

    if (nb >= 3 && per_min >= 30.0 && per_min >= 2.5 * (base > 1.0 ? base : 1.0)) {
        if (t - s->sf.last_burst_log >= 120 || s->sf.last_burst_log == 0) {
            if (isfinite(peak_khz) && peak_khz > 0.0)
                rf_log(s, t, TAG_VLF, SEV_BOLD, false, "sferic burst   %.0f/min    peak %.1f kHz",
                       per_min, peak_khz);
            else
                rf_log(s, t, TAG_VLF, SEV_BOLD, false, "sferic burst   %.0f/min", per_min);
            s->sf.last_burst_log = t;
        }
    }
}

/* ---------------- WH57 lightning ---------------- */
static void day_rollover(rf_wh57 *w, time_t t)
{
    struct tm tmv;
    localtime_r(&t, &tmv);
    if (w->today_yday != tmv.tm_yday || w->today_year != tmv.tm_year) {
        w->today = 0;
        w->today_yday = tmv.tm_yday;
        w->today_year = tmv.tm_year;
    }
}

void rf_lightning_tick(rf_state *s, time_t now)
{
    if (s->wh.alert && now >= s->wh.alert_until)
        s->wh.alert = false;
    day_rollover(&s->wh, now);
}

void rf_wh57_report(rf_state *s, time_t t, bool have_count, long count,
                    bool have_dist, double dist, bool have_batt, bool batt,
                    bool have_rssi, double rssi)
{
    rf_wh57 *w = &s->wh;
    s->src_seen[1] = true;
    s->src_last[1] = t;
    if (have_batt) {
        w->battery_ok = batt;
        w->have_batt = true;
    }
    if (have_rssi && isfinite(rssi)) {
        w->rssi = rssi;
        w->have_rssi = true;
    }
    w->have_sensor = true;
    day_rollover(w, t);

    bool valid_dist = have_dist && isfinite(dist) && dist >= 1.0 && dist <= 40.0;

    if (!have_count) {
        return;
    }
    if (!w->have_count) {
        /* first report: learn the counter, never fire a strike */
        w->have_count = true;
        w->prev_count = count;
        rf_log(s, t, TAG_433, SEV_DIM, true, "WH57 online    count %ld  batt %s",
               count, w->have_batt ? (w->battery_ok ? "ok" : "LOW") : "?");
        return;
    }
    if (count == w->prev_count) {
        if (w->have_rssi)
            rf_log(s, t, TAG_433, SEV_DIM, true, "WH57 heartbeat batt %s   RSSI %.0f dB",
                   w->have_batt ? (w->battery_ok ? "ok" : "LOW") : "?", w->rssi);
        else
            rf_log(s, t, TAG_433, SEV_DIM, true, "WH57 heartbeat batt %s",
                   w->have_batt ? (w->battery_ok ? "ok" : "LOW") : "?");
        return;
    }
    if (count < w->prev_count) {
        /* sensor reboot / counter reset: resync without a false strike storm */
        rf_log(s, t, TAG_433, SEV_NORMAL, false, "WH57 counter reset %ld -> %ld (resync)",
               w->prev_count, count);
        w->prev_count = count;
        return;
    }

    long inc = count - w->prev_count;
    w->prev_count = count;
    w->strikes_total += inc;
    w->today += (int)(inc > 1000 ? 1 : inc);
    rf_spark_add(&s->sp_lt, t, (double)(inc > 1000 ? 1 : inc), true);

    if (!valid_dist) {
        rf_log(s, t, TAG_433, SEV_NORMAL, false, "STRIKE  dist n/a  count #%ld", count);
        /* sentinel / out-of-range distance: count the strike, keep last valid distance */
        if (!w->have_strike) {
            w->have_strike = true;
            w->last_km = -1.0;
        }
        w->last_t = t;
        return;
    }
    w->have_strike = true;
    w->last_t = t;
    w->last_km = dist;

    if (dist <= s->cfg.alert_km) {
        w->alert = true;
        w->alert_t = t;
        w->alert_until = t + 15 * 60;
        w->alert_km = dist;
        w->alert_count = count;
        if (w->have_rssi)
            rf_log(s, t, TAG_433, SEV_INVERT, false, "STRIKE  %.0f km (%.1f mi)  count #%ld  RSSI %.0f dB",
                   dist, rf_km_to_mi(dist), count, w->rssi);
        else
            rf_log(s, t, TAG_433, SEV_INVERT, false, "STRIKE  %.0f km (%.1f mi)  count #%ld",
                   dist, rf_km_to_mi(dist), count);
    } else {
        if (w->have_rssi)
            rf_log(s, t, TAG_433, SEV_BOLD, false, "STRIKE  %.0f km (%.1f mi)  count #%ld  RSSI %.0f dB",
                   dist, rf_km_to_mi(dist), count, w->rssi);
        else
            rf_log(s, t, TAG_433, SEV_BOLD, false, "STRIKE  %.0f km (%.1f mi)  count #%ld",
                   dist, rf_km_to_mi(dist), count);
    }
}

/* ---------------- meteors ---------------- */
static void meteor_record(rf_state *s, time_t t, double snr, double dur, bool have_dop, double dop)
{
    const char *kind = dur < 0.8 ? "underdense" : "overdense";
    rf_sev sev = dur >= 2.0 ? SEV_INVERT : SEV_BOLD;
    if (have_dop)
        rf_log(s, t, TAG_MET, sev, false, "ping %+.1f dB  dur %.1fs  doppler %+.0f Hz  (%s)",
               snr, dur, dop, kind);
    else
        rf_log(s, t, TAG_MET, sev, false, "ping %+.1f dB  dur %.1fs  (%s)", snr, dur, kind);
    rf_hist_push(&s->met.pings, t, snr);
    rf_hist_push(&s->met.durs, t, dur);
    rf_spark_add(&s->sp_met, t, 1.0, true);
    if (!s->met.have_best || snr > s->met.best_snr || t - s->met.best_t > 6 * 3600) {
        s->met.have_best = true;
        s->met.best_snr = snr;
        s->met.best_dur = dur;
        s->met.best_t = t;
    }
}

void rf_meteor_ping(rf_state *s, time_t t, double snr, double dur, bool have_dop, double dop)
{
    if (!isfinite(snr) || !isfinite(dur))
        return;
    s->src_seen[2] = true;
    s->src_last[2] = t;
    if (dur < 0.15 || snr < 8.0)
        return; /* single-frame click / too weak */
    meteor_record(s, t, snr, dur, have_dop, dop);
}

/* raw narrowband power sample (dB). Ping = >= 8 dB over rolling median floor for >= 0.15 s */
void rf_meteor_power(rf_state *s, time_t t, double power_db)
{
    if (!isfinite(power_db))
        return;
    rf_met *m = &s->met;
    s->src_seen[2] = true;
    s->src_last[2] = t;
    int nf = hist_count_window(&m->floor_hist, t - 600, t - 5);
    double floor_db = nf >= 3 ? rf_hist_median_window(&m->floor_hist, t - 600, t - 5) : power_db;
    double snr = power_db - floor_db;
    if (snr < 6.0)
        rf_hist_push(&m->floor_hist, t, power_db);

    if (snr >= 8.0) {
        if (!m->in_ping) {
            m->in_ping = true;
            m->ping_start = t;
            m->ping_peak = snr;
        } else if (snr > m->ping_peak) {
            m->ping_peak = snr;
        }
        m->last_above = t;
    } else if (m->in_ping && snr < 6.0) {
        double dur = (double)(m->last_above - m->ping_start);
        m->in_ping = false;
        if (dur >= 0.15 && m->ping_peak >= 8.0)
            meteor_record(s, m->ping_start, m->ping_peak, dur, false, 0.0);
    }
}

/* ---------------- sparklines ---------------- */
/* store a display level 0..7 directly (demo seeding) */
void rf_spark_level(rf_spark *sp, time_t t, int level)
{
    rf_spark_add(sp, t, (double)level, false);
}

void rf_spark_add(rf_spark *sp, time_t t, double v, bool accumulate)
{
    long idx = (long)(t / RF_BUCKET_SEC);
    int slot = (int)(((idx % RF_BUCKETS) + RF_BUCKETS) % RF_BUCKETS);
    if (sp->used[slot] && sp->idx[slot] > idx)
        return; /* older than what this slot already holds */
    if (!sp->used[slot] || sp->idx[slot] != idx) {
        sp->used[slot] = true;
        sp->idx[slot] = idx;
        sp->v[slot] = 0.0;
    }
    if (accumulate)
        sp->v[slot] += v;
    else if (v > sp->v[slot])
        sp->v[slot] = v;
}

void rf_spark_get(const rf_spark *sp, time_t now, double out[RF_BUCKETS])
{
    long cur = (long)(now / RF_BUCKET_SEC);
    for (int i = 0; i < RF_BUCKETS; i++) {
        long idx = cur - (RF_BUCKETS - 1 - i);
        int slot = (int)(((idx % RF_BUCKETS) + RF_BUCKETS) % RF_BUCKETS);
        out[i] = (sp->used[slot] && sp->idx[slot] == idx) ? sp->v[slot] : 0.0;
    }
}

void rf_spark_render(const double v[RF_BUCKETS], bool ascii, char *out, size_t outsz)
{
    static const char *const uni[8] = {
        "\xe2\x96\x81", "\xe2\x96\x82", "\xe2\x96\x83", "\xe2\x96\x84",
        "\xe2\x96\x85", "\xe2\x96\x86", "\xe2\x96\x87", "\xe2\x96\x88"
    };
    static const char asc[9] = ".:-=+*#%";
    double mx = 0.0;
    size_t pos = 0;
    for (int i = 0; i < RF_BUCKETS; i++)
        if (v[i] > mx)
            mx = v[i];
    out[0] = '\0';
    for (int i = 0; i < RF_BUCKETS; i++) {
        int lvl = 0;
        if (mx > 0.0 && v[i] > 0.0) {
            lvl = mx <= 7.0 ? (int)lround(v[i]) : (int)lround(v[i] / mx * 7.0);
            if (lvl < 0) lvl = 0;
            if (lvl > 7) lvl = 7;
        }
        if (ascii) {
            if (pos + 1 < outsz)
                out[pos++] = asc[lvl];
        } else {
            if (pos + 3 < outsz) {
                memcpy(out + pos, uni[lvl], 3);
                pos += 3;
            }
        }
    }
    out[pos] = '\0';
}
