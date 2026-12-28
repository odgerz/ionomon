/* sim.c - deterministic demo states and a live cycling simulation */
#define _POSIX_C_SOURCE 200809L
#include "rfmon.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

/* simple deterministic PRNG (xorshift32) */
static uint32_t rng_state = 0x1f2e3d4cU;
static double rng_unit(void)
{
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 17;
    rng_state ^= rng_state << 5;
    return (double)(rng_state & 0xffffffU) / (double)0x1000000U;
}
static double rng_sym(void) { return rng_unit() * 2.0 - 1.0; }

static time_t local_at(time_t day_ref, int hour, int min, int sec)
{
    struct tm tmv;
    localtime_r(&day_ref, &tmv);
    tmv.tm_hour = hour;
    tmv.tm_min = min;
    tmv.tm_sec = sec;
    tmv.tm_isdst = -1;
    return mktime(&tmv);
}

/* Seed 15 minutes of steady beacon history ending at t_end. */
static void seed_baseline(rf_state *s, time_t t_end, double nlk, double npm, double nml)
{
    for (int i = 30; i >= 1; i--) {
        time_t t = t_end - i * 30;
        rf_vlf_sample(s, t, RF_NLK, nlk + 0.3 * sin((double)i * 0.7));
        rf_vlf_sample(s, t, RF_NPM, npm + 0.3 * sin((double)i * 0.5));
        rf_vlf_sample(s, t, RF_NML, nml + 0.3 * sin((double)i * 0.9));
    }
}

static void seed_sferics_base(rf_state *s, time_t t_end, double rate)
{
    for (int i = 20; i >= 1; i--)
        rf_sferics_sample(s, t_end - i * 60, rate + (double)(i % 3) - 1.0, 7.5);
}

static void seed_wh57_online(rf_state *s, time_t t, long count)
{
    rf_wh57_report(s, t, true, count, true, 255.0, true, true, true, -61.0);
}

static void clear_log(rf_state *s)
{
    s->log_n = 0;
    s->log_head = 0;
}

static void seed_quiet(rf_state *s, time_t now)
{
    time_t t0 = local_at(now, 1, 59, 0);
    if (t0 > now)
        t0 -= 86400;
    seed_baseline(s, t0 - 60, 28.4, 14.1, 11.2);
    rf_vlf_sample(s, t0 - 30, RF_NLK, 28.4);
    rf_vlf_sample(s, t0 - 30, RF_NPM, 14.1);
    rf_vlf_sample(s, t0 - 30, RF_NML, 11.2);
    seed_sferics_base(s, t0, 12.0);
    rf_sferics_sample(s, t0 - 20, 12.0, 7.8);
    rf_set_kp(s, 2.3);

    /* 6h VLF activity shape */
    static const double vshape[RF_BUCKETS] = { 1, 1, 2, 1, 2, 2, 3, 2, 1, 1, 2, 1 };
    static const double mshape[RF_BUCKETS] = { 1, 1, 1, 2, 3, 4, 6, 7, 5, 3, 2, 1 };
    for (int i = 0; i < RF_BUCKETS; i++) {
        time_t bt = t0 - (RF_BUCKETS - 1 - i) * RF_BUCKET_SEC;
        rf_spark_add(&s->sp_vlf, bt, vshape[i] * 10.0, false);
        for (int k = 0; k < (int)mshape[i]; k++)
            rf_spark_add(&s->sp_met, bt, 1.0, true);
    }
    seed_wh57_online(s, t0 - 3600, 0);
    rf_wh57_report(s, t0 - 60, true, 0, false, 0.0, true, true, true, -61.0);
    s->src_seen[2] = true;
    s->src_last[2] = t0;
    s->met.have_best = true;
    s->met.best_snr = 18.0;
    s->met.best_dur = 0.9;
    s->met.best_t = t0;
    for (int k = 0; k < 14; k++)
        rf_hist_push(&s->met.pings, t0 - 60 * (k + 1), 10.0 + (double)(k % 5));

    memset(&s->sp_vlf, 0, sizeof s->sp_vlf);
    memset(&s->sp_met, 0, sizeof s->sp_met);
    memset(&s->sp_lt, 0, sizeof s->sp_lt);
    {
        static const int vl[RF_BUCKETS] = { 0, 0, 1, 0, 1, 1, 2, 1, 0, 0, 1, 0 };
        static const int ml[RF_BUCKETS] = { 0, 0, 0, 1, 2, 3, 5, 6, 4, 2, 1, 0 };
        for (int i = 0; i < RF_BUCKETS; i++) {
            time_t bt = t0 - (RF_BUCKETS - 1 - i) * RF_BUCKET_SEC;
            rf_spark_level(&s->sp_vlf, bt, vl[i]);
            rf_spark_level(&s->sp_met, bt, ml[i]);
        }
    }
    clear_log(s);
    rf_log(s, local_at(t0, 1, 12, 19), TAG_433, SEV_DIM, true, "WH57 heartbeat batt ok   RSSI -61 dB");
    rf_log(s, local_at(t0, 1, 49, 3), TAG_VLF, SEV_NORMAL, false, "NLK 24.8k      steady    +28.4 dB (no SID)");
    rf_log(s, local_at(t0, 1, 56, 10), TAG_VLF, SEV_BOLD, false, "sferic burst   34/min    peak 7.8 kHz");
    rf_log(s, local_at(t0, 1, 58, 42), TAG_MET, SEV_BOLD, false, "ping +18.2 dB  dur 0.9s  doppler -42 Hz  (overdense)");
}

static void seed_lightning(rf_state *s, time_t now)
{
    time_t t0 = local_at(now, 2, 14, 30);
    if (t0 > now)
        t0 -= 86400;
    seed_baseline(s, t0 - 60, 28.1, 13.9, 11.0);
    rf_vlf_sample(s, t0 - 30, RF_NLK, 28.1);
    rf_vlf_sample(s, t0 - 30, RF_NPM, 13.9);
    rf_vlf_sample(s, t0 - 30, RF_NML, 11.0);
    seed_sferics_base(s, t0, 14.0);
    rf_sferics_sample(s, t0 - 10, 88.0, 8.2);
    rf_set_kp(s, 2.3);

    static const double vshape[RF_BUCKETS] = { 1, 1, 2, 1, 2, 2, 3, 2, 1, 2, 4, 7 };
    static const double lshape[RF_BUCKETS] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 3, 4 };
    static const double mshape[RF_BUCKETS] = { 1, 1, 1, 2, 3, 4, 6, 7, 5, 3, 2, 1 };
    for (int i = 0; i < RF_BUCKETS; i++) {
        time_t bt = t0 - (RF_BUCKETS - 1 - i) * RF_BUCKET_SEC;
        rf_spark_add(&s->sp_vlf, bt, vshape[i] * 10.0, false);
        if (lshape[i] > 0)
            rf_spark_add(&s->sp_lt, bt, lshape[i], true);
        for (int k = 0; k < (int)mshape[i]; k++)
            rf_spark_add(&s->sp_met, bt, 1.0, true);
    }
    seed_wh57_online(s, t0 - 3 * 3600, 0);
    rf_wh57_report(s, local_at(t0, 1, 40, 2), true, 1, true, 38.0, true, true, true, -62.0);
    rf_wh57_report(s, local_at(t0, 2, 6, 19), true, 2, true, 31.0, true, true, true, -62.0);
    rf_wh57_report(s, local_at(t0, 2, 11, 51), true, 3, true, 17.0, true, true, true, -61.0);
    rf_wh57_report(s, local_at(t0, 2, 14, 8), true, 4, true, 12.0, true, true, true, -60.0);
    s->src_seen[2] = true;
    s->met.have_best = true;
    s->met.best_snr = 18.0;
    s->met.best_dur = 0.9;
    s->met.best_t = t0;
    for (int k = 0; k < 11; k++)
        rf_hist_push(&s->met.pings, t0 - 60 * (k + 1), 10.0 + (double)(k % 5));

    memset(&s->sp_vlf, 0, sizeof s->sp_vlf);
    memset(&s->sp_met, 0, sizeof s->sp_met);
    memset(&s->sp_lt, 0, sizeof s->sp_lt);
    {
        static const int vl[RF_BUCKETS] = { 0, 0, 1, 0, 1, 1, 2, 1, 0, 1, 3, 7 };
        static const int ll[RF_BUCKETS] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 4, 7 };
        static const int ml[RF_BUCKETS] = { 0, 0, 0, 1, 2, 3, 5, 6, 4, 2, 1, 0 };
        for (int i = 0; i < RF_BUCKETS; i++) {
            time_t bt = t0 - (RF_BUCKETS - 1 - i) * RF_BUCKET_SEC;
            rf_spark_level(&s->sp_vlf, bt, vl[i]);
            rf_spark_level(&s->sp_lt, bt, ll[i]);
            rf_spark_level(&s->sp_met, bt, ml[i]);
        }
    }
    clear_log(s);
    rf_log(s, local_at(t0, 1, 40, 2), TAG_433, SEV_BOLD, false, "STRIKE  38 km (23.6 mi)  count #1  RSSI -62 dB");
    rf_log(s, local_at(t0, 2, 6, 19), TAG_433, SEV_BOLD, false, "STRIKE  31 km (19.3 mi)  count #2  RSSI -62 dB");
    rf_log(s, local_at(t0, 2, 11, 51), TAG_433, SEV_INVERT, false, "STRIKE  17 km (10.6 mi)  count #3  RSSI -61 dB");
    rf_log(s, local_at(t0, 2, 14, 7), TAG_VLF, SEV_BOLD, false, "sferic burst   94/min   peak 8.2 kHz");
    rf_log(s, local_at(t0, 2, 14, 8), TAG_433, SEV_INVERT, false, "STRIKE  12 km (7.5 mi)  count #4  RSSI -60 dB");
}

static void seed_sid(rf_state *s, time_t now, bool with_lightning)
{
    /* daytime SID: 12:14 PT */
    time_t t0 = local_at(now, 12, 14, 0);
    if (t0 > now)
        t0 -= 86400;
    time_t onset = t0 - 4 * 60;
    seed_baseline(s, onset - 60, 28.3, 14.0, 11.1);
    rf_set_goes(s, onset - 120, "M2.4");
    rf_set_kp(s, 3.0);
    /* SID onset 4 min before t0: NPM +4.6, NML +2.6 (two-beacon confirmation) */
    rf_vlf_sample(s, onset, RF_NLK, 28.6);
    rf_vlf_sample(s, onset, RF_NPM, 18.6);
    rf_vlf_sample(s, onset, RF_NML, 13.7);
    for (int i = 1; i <= 8; i++) {
        time_t t = onset + i * 30;
        double peak = i <= 3 ? 5.1 : 5.1 - 0.5 * (double)(i - 3);
        rf_vlf_sample(s, t, RF_NLK, 29.5);
        rf_vlf_sample(s, t, RF_NPM, 14.0 + peak);
        rf_vlf_sample(s, t, RF_NML, 14.1);
    }
    seed_sferics_base(s, t0, 9.0);
    rf_sferics_sample(s, t0 - 5, 9.0, 7.1);

    static const double mshape[RF_BUCKETS] = { 2, 3, 2, 2, 3, 4, 3, 2, 2, 3, 2, 2 };
    for (int i = 0; i < RF_BUCKETS; i++) {
        time_t bt = t0 - (RF_BUCKETS - 1 - i) * RF_BUCKET_SEC;
        for (int k = 0; k < (int)mshape[i]; k++)
            rf_spark_add(&s->sp_met, bt, 1.0, true);
    }
    seed_wh57_online(s, t0 - 5 * 3600, with_lightning ? 0 : 0);
    if (with_lightning) {
        rf_wh57_report(s, t0 - 9 * 60, true, 1, true, 29.0, true, true, true, -61.0);
        rf_wh57_report(s, t0 - 134, true, 2, true, 12.0, true, true, true, -60.0);
    } else {
        rf_wh57_report(s, t0 - 600, true, 0, true, 255.0, true, true, true, -61.0);
    }
    s->src_seen[2] = true;
    s->met.have_best = true;
    s->met.best_snr = 15.4;
    s->met.best_dur = 0.6;
    s->met.best_t = t0;
    for (int k = 0; k < 9; k++)
        rf_hist_push(&s->met.pings, t0 - 300 * (k + 1), 9.0 + (double)(k % 4));

    /* make sure the SID alert is active for the demo even if gates differed */
    if (!s->sid.active) {
        s->sid.active = true;
        s->sid.onset = onset;
        s->sid.beacon = RF_NPM;
        s->sid.onset_delta = 4.6;
        s->sid.onset = onset;
    s->sid.beacon = RF_NPM;
    s->sid.onset_delta = 4.6;
    s->sid.peak_delta = 5.1;
    }
    s->sid.onset = onset;
    s->sid.beacon = RF_NPM;
    s->sid.onset_delta = 4.6;
    s->sid.peak_delta = 5.1;

    clear_log(s);
    rf_log(s, onset - 15 * 60, TAG_MET, SEV_BOLD, false, "ping +15.4 dB  dur 0.6s  doppler +18 Hz  (underdense)");
    rf_log(s, onset - 90, TAG_VLF, SEV_BOLD, false, "NPM 21.4k      rising    %+.1f dB", s->b[RF_NPM].delta > 2.0 ? 2.4 : 2.4);
    rf_log(s, onset, TAG_VLF, SEV_INVERT, false, "SID onset  NPM 21.4k +4.6 dB  GOES M2.4");
    if (with_lightning) {
        rf_log(s, t0 - 9 * 60, TAG_433, SEV_BOLD, false, "STRIKE  29 km (18.0 mi)  count #1  RSSI -61 dB");
        rf_log(s, t0 - 134, TAG_433, SEV_INVERT, false, "STRIKE  12 km (7.5 mi)  count #2  RSSI -60 dB");
    }
    rf_log(s, t0 - 30, TAG_VLF, SEV_NORMAL, false, "GOES X-ray     M2.4      flare confirmed");
}

void rf_sim_seed(rf_state *s, sim_mode mode, time_t now)
{
    switch (mode) {
    case SIM_LIGHTNING: seed_lightning(s, now); break;
    case SIM_SID: seed_sid(s, now, false); break;
    case SIM_BOTH: seed_sid(s, now, true); break;
    case SIM_QUIET:
    case SIM_LIVE:
    default: seed_quiet(s, now); break;
    }
}

/* Live simulation: called once per second. Cycles through a story. */
void rf_sim_step(rf_state *s, time_t now, unsigned long tick)
{
    unsigned long phase = tick % 900; /* 15 minute story loop */

    /* steady beacon samples every 5 s with small noise */
    if (tick % 5 == 0) {
        double sid_bump = 0.0;
        if (phase >= 600 && phase < 840) {
            double x = (double)(phase - 600) / 240.0;
            sid_bump = sin(x * 3.14159265);
        }
        rf_vlf_sample(s, now, RF_NLK, 28.4 + 0.4 * rng_sym() + 1.0 * sid_bump);
        rf_vlf_sample(s, now, RF_NPM, 14.1 + 0.4 * rng_sym() + 4.8 * sid_bump);
        rf_vlf_sample(s, now, RF_NML, 11.2 + 0.4 * rng_sym() + 3.2 * sid_bump);
    }
    if (tick % 10 == 0) {
        double rate = 10.0 + 4.0 * rng_unit();
        if (phase >= 240 && phase < 300)
            rate = 60.0 + 40.0 * rng_unit();
        rf_sferics_sample(s, now, rate, 7.0 + 2.0 * rng_unit());
    }
    if (tick % 60 == 30) {
        long c = s->wh.have_count ? s->wh.prev_count : 0;
        rf_wh57_report(s, now, true, c, false, 0.0, true, true, true, -61.0 + rng_sym());
    }
    /* meteor pings */
    if (rng_unit() < 0.08) {
        double dur = 0.1 + rng_unit() * 2.4;
        double snr = 6.0 + rng_unit() * 16.0;
        rf_meteor_ping(s, now, snr, dur, true, rng_sym() * 80.0);
    }
    /* lightning approach */
    if (phase == 330 || phase == 380 || phase == 420 || phase == 450) {
        static const double dist[4] = { 36.0, 28.0, 17.0, 12.0 };
        int k = phase == 330 ? 0 : phase == 380 ? 1 : phase == 420 ? 2 : 3;
        long c = (s->wh.have_count ? s->wh.prev_count : 0) + 1;
        rf_wh57_report(s, now, true, c, true, dist[k], true, true, true, -60.0 - (double)k);
    }
    if (phase == 590)
        rf_set_goes(s, now, "M2.4");
    if (phase == 0 && tick > 0)
        rf_set_goes(s, now, "B2.1");
    rf_sid_tick(s, now);
    rf_lightning_tick(s, now);
}

/* ---------------- interactive --sim hotkeys ---------------- */
static void ensure_baseline(rf_state *s, time_t now)
{
    static const double base[RF_NB] = { 28.4, 14.1, 11.2 };
    for (int b = 0; b < RF_NB; b++) {
        if (s->b[b].have_base)
            continue;
        for (int i = 30; i >= 1; i--)
            rf_vlf_sample(s, now - 90 - i * 30, b, base[b]);
    }
}

static void inject_strike(rf_state *s, time_t now)
{
    if (!s->wh.have_count)
        rf_wh57_report(s, now - 1, true, 0, false, 0.0, true, true, true, -61.0);
    long c = s->wh.prev_count + 1;
    double km = s->cfg.alert_km < 12.0 ? s->cfg.alert_km : 12.0;
    if (km < 1.0)
        km = 1.0;
    rf_wh57_report(s, now, true, c, true, km, true, true, true, -60.0);
    rf_sferics_sample(s, now, 88.0, 8.2);
}

static void inject_sid(rf_state *s, time_t now)
{
    ensure_baseline(s, now);
    rf_set_goes(s, now, "M2.4");
    bool was_active = s->sid.active;
    double npm_base = s->b[RF_NPM].have_base ? s->b[RF_NPM].baseline : 14.1;
    double nml_base = s->b[RF_NML].have_base ? s->b[RF_NML].baseline : 11.2;
    double nlk_base = s->b[RF_NLK].have_base ? s->b[RF_NLK].baseline : 28.4;
    bool daylight = rf_solar_elevation(now, s->cfg.lat, s->cfg.lon) > 0.0;
    if (daylight) {
        rf_vlf_sample(s, now, RF_NLK, nlk_base + 0.3);
        rf_vlf_sample(s, now, RF_NML, nml_base + 2.6);
        rf_vlf_sample(s, now, RF_NPM, npm_base + 4.6); /* evaluates SID */
    } else {
        /* Night: show the simulated daytime jump on the beacon columns without
         * feeding the daylight-gated detector (which would log "night jump ignored"). */
        static const int idx[RF_NB] = { RF_NLK, RF_NML, RF_NPM };
        const double val[RF_NB] = { nlk_base + 0.3, nml_base + 2.6, npm_base + 4.6 };
        for (int i = 0; i < RF_NB; i++) {
            rf_beacon *b = &s->b[idx[i]];
            rf_hist_push(&b->hist, now, val[i]);
            b->snr = val[i];
            b->have = true;
            b->last_sample = now;
            b->delta = b->have_base ? val[i] - b->baseline : 0.0;
            b->tx_off = false;
            if (b->have_base && fabs(b->delta) >= 2.0) {
                b->shift_t = now;
                b->shift_delta = b->delta;
            }
            if (b->skywave && b->have_base && b->delta >= 2.5) {
                b->big_t = now;
                b->big_delta = b->delta;
            }
        }
        s->src_seen[0] = true;
        s->src_last[0] = now;
    }

    if (!s->sid.active) {
        /* Real sky is dark: the daylight gate correctly ignored the jump.
         * This is an explicit test injection of a daytime SID, so raise it. */
        double d = s->b[RF_NPM].have_base ? s->b[RF_NPM].delta : 4.6;
        s->sid.active = true;
        s->sid.onset = now;
        s->sid.beacon = RF_NPM;
        s->sid.onset_delta = d;
        s->sid.peak_delta = d;
        s->sid.calm_since = 0;
        snprintf(s->sid.reason, sizeof s->sid.reason, "sim daytime SID");
        rf_log(s, now, TAG_VLF, SEV_INVERT, false,
               "SID onset  NPM 21.4k %+.1f dB  GOES M2.4  (sim daytime)", d);
    } else if (was_active) {
        /* already showing: refresh so the banner and bell fire again */
        s->sid.onset = now;
        s->sid.calm_since = 0;
        rf_log(s, now, TAG_VLF, SEV_INVERT, false,
               "SID onset  NPM 21.4k %+.1f dB  GOES M2.4  (sim re-inject)", s->sid.onset_delta);
    }
}

static void inject_meteor(rf_state *s, time_t now)
{
    rf_meteor_ping(s, now, 24.6, 2.6, true, -35.0);
}

void rf_sim_inject(rf_state *s, time_t now, int key)
{
    switch (key) {
    case 1: inject_strike(s, now); break;
    case 2: inject_sid(s, now); break;
    case 3: inject_meteor(s, now); break;
    default: break;
    }
}
