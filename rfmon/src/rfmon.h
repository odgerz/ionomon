/* rfmon - monochrome green-on-black RF telemetry & event console.
 * Pure C11 + POSIX. No ncurses, no external libraries beyond libm.
 */
#ifndef RFMON_H
#define RFMON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#define RFMON_VERSION "1.0.0"

#define RF_NB 3
enum { RF_NLK = 0, RF_NPM = 1, RF_NML = 2 };

#define RF_LOG_MAX 512
#define RF_HIST_MAX 1024
#define RF_BUCKETS 12
#define RF_BUCKET_SEC 1800

/* ---------- configuration ---------- */
typedef struct {
    double lat;
    double lon;
    double alert_km;
    double meteor_mhz;
} rf_cfg;

/* ---------- event log ---------- */
typedef enum { SEV_DIM = 0, SEV_NORMAL = 1, SEV_BOLD = 2, SEV_INVERT = 3 } rf_sev;
typedef enum { TAG_MET = 0, TAG_VLF = 1, TAG_433 = 2, TAG_SYS = 3 } rf_tag;

typedef struct {
    time_t t;
    rf_tag tag;
    rf_sev sev;
    bool heartbeat; /* dim rtl_433 health line, hidden unless verbose */
    bool alert;     /* counts as an alert for the [f] ALERTS filter */
    char text[176];
} rf_event;

/* ---------- rolling history ---------- */
typedef struct {
    time_t t[RF_HIST_MAX];
    double v[RF_HIST_MAX];
    int n;
    int head;
} rf_hist;

/* ---------- VLF beacon ---------- */
typedef struct {
    const char *name;
    double khz;
    bool skywave;
    bool have;
    double snr;
    double baseline;
    double delta;
    bool have_base;
    bool tx_off;
    time_t last_sample;
    time_t shift_t;     /* last time |delta| >= 2.0 (and not tx-off) */
    double shift_delta;
    time_t big_t;       /* last time skywave delta >= 2.5 */
    double big_delta;
    rf_hist hist;
} rf_beacon;

/* ---------- SID state ---------- */
typedef struct {
    bool active;
    time_t onset;
    int beacon;        /* beacon shown in banner */
    double onset_delta;
    double peak_delta;
    time_t calm_since; /* when all |delta| fell below 1.0 dB, 0 if not calm */
    char reason[64];
} rf_sid;

/* ---------- WH57 lightning ---------- */
typedef struct {
    bool have_count;
    long prev_count;
    bool have_sensor;
    bool battery_ok;
    bool have_batt;
    double rssi;
    bool have_rssi;
    bool have_strike;
    double last_km;
    time_t last_t;
    int today;
    int today_yday;
    int today_year;
    bool alert;
    time_t alert_t;       /* last close strike */
    time_t alert_until;   /* auto-clear time */
    double alert_km;
    long alert_count;
    long strikes_total;
} rf_wh57;

/* ---------- meteor ---------- */
typedef struct {
    rf_hist pings;     /* t = time, v = snr */
    rf_hist durs;
    bool have_best;
    double best_snr;
    double best_dur;
    time_t best_t;
    /* raw power detector */
    rf_hist floor_hist;
    bool in_ping;
    time_t ping_start;
    double ping_peak;
    time_t last_above;
} rf_met;

/* ---------- sferics ---------- */
typedef struct {
    bool have;
    double rate;
    double peak_khz;
    rf_hist base;
    time_t last_burst_log;
} rf_sfer;

/* ---------- 6h buckets ---------- */
typedef struct {
    double v[RF_BUCKETS];
    long idx[RF_BUCKETS]; /* bucket index = t / 1800 */
    bool used[RF_BUCKETS];
} rf_spark;

typedef struct {
    rf_cfg cfg;
    rf_beacon b[RF_NB];
    rf_sid sid;
    rf_wh57 wh;
    rf_met met;
    rf_sfer sf;
    rf_spark sp_vlf;
    rf_spark sp_lt;
    rf_spark sp_met;
    bool have_kp;
    double kp;
    bool have_goes;
    char goes[12];
    time_t goes_t;
    bool src_seen[3];   /* VLF, 433, MET */
    time_t src_last[3];
    rf_event log[RF_LOG_MAX];
    int log_n;
    int log_head;
    unsigned long alert_serial; /* bumped on every inverted alert */
} rf_state;

/* physics.c */
void rf_state_init(rf_state *s, const rf_cfg *cfg);
double rf_solar_elevation(time_t t, double lat, double lon);
double rf_median(const double *v, int n);
double rf_hist_median_window(const rf_hist *h, time_t from, time_t to);
void rf_hist_push(rf_hist *h, time_t t, double v);
void rf_log(rf_state *s, time_t t, rf_tag tag, rf_sev sev, bool heartbeat, const char *fmt, ...)
    __attribute__((format(printf, 6, 7)));
void rf_vlf_sample(rf_state *s, time_t t, int beacon, double snr);
void rf_sferics_sample(rf_state *s, time_t t, double per_min, double peak_khz);
void rf_set_kp(rf_state *s, double kp);
void rf_set_goes(rf_state *s, time_t t, const char *cls);
double rf_goes_level(const char *cls); /* C1.0 = 1.0, M1 = 10, X1 = 100; <0 invalid */
void rf_sid_tick(rf_state *s, time_t now);
void rf_sid_release(rf_state *s, time_t now); /* clear SID + prune flare samples from baselines */
void rf_wh57_report(rf_state *s, time_t t, bool have_count, long count,
                    bool have_dist, double dist, bool have_batt, bool batt,
                    bool have_rssi, double rssi);
void rf_lightning_tick(rf_state *s, time_t now);
void rf_meteor_ping(rf_state *s, time_t t, double snr, double dur, bool have_dop, double dop);
void rf_meteor_power(rf_state *s, time_t t, double power_db);
int rf_beacon_index(const char *name);
char rf_trend(const rf_beacon *b);
void rf_spark_level(rf_spark *sp, time_t t, int level);
void rf_spark_add(rf_spark *sp, time_t t, double v, bool accumulate);
void rf_spark_get(const rf_spark *sp, time_t now, double out[RF_BUCKETS]);
void rf_spark_render(const double v[RF_BUCKETS], bool ascii, char *out, size_t outsz);
double rf_km_to_mi(double km);
const char *rf_kp_word(double kp);

/* ingest.c */
typedef struct rf_tail rf_tail;
rf_tail *rf_tail_open(const char *path, bool from_start, bool snapshot);
void rf_tail_close(rf_tail *tl);
int rf_tail_fd(const rf_tail *tl);
/* returns number of complete lines delivered; calls cb per line */
typedef void (*rf_line_cb)(void *ud, const char *line);
int rf_tail_poll(rf_tail *tl, rf_line_cb cb, void *ud);
bool rf_tail_is_stdin(const rf_tail *tl);

bool rf_json_get(const char *line, const char *key, char *out, size_t outsz, bool *is_string);
bool rf_json_num(const char *line, const char *key, double *out);
bool rf_json_str(const char *line, const char *key, char *out, size_t outsz);
time_t rf_parse_time(const char *s, time_t fallback);
void rf_ingest_wh57_line(rf_state *s, const char *line, time_t now);
void rf_ingest_event_line(rf_state *s, const char *line, time_t now);

/* sim.c */
typedef enum { SIM_LIVE = 0, SIM_QUIET, SIM_LIGHTNING, SIM_SID, SIM_BOTH } sim_mode;
void rf_sim_seed(rf_state *s, sim_mode mode, time_t now);
void rf_sim_step(rf_state *s, time_t now, unsigned long tick);

/* sim.c: interactive --sim hotkeys. 1 = close WH57 strike, 2 = daytime SID + GOES M, 3 = >= 2 s overdense ping */
void rf_sim_inject(rf_state *s, time_t now, int key);

/* swpc.c */
bool rf_goes_flux_class(double flux, char *out, size_t outsz);
bool rf_swpc_parse_kp(const char *json, double *kp);
bool rf_swpc_parse_xray(const char *json, double *flux);
typedef struct rf_swpc rf_swpc;
rf_swpc *rf_swpc_start(void);
void rf_swpc_apply(rf_swpc *w, rf_state *s, time_t now);
void rf_swpc_stop(rf_swpc *w);

/* ui.c */
typedef enum { FILT_ALL = 0, FILT_ALERTS, FILT_VLF, FILT_433, FILT_MET, FILT_COUNT } rf_filter;
typedef struct {
    rf_filter filter;
    bool bell;
    bool show_utc;
    bool verbose;
    bool ascii;
    bool plain;   /* no ANSI at all */
    int cols;
    int rows;
    time_t now;
} rf_view;

/* Renders rows lines separated by '\n' (no trailing newline). Returns bytes written. */
size_t rf_render(const rf_state *s, const rf_view *v, char *out, size_t outsz);
int rf_display_width(const char *s);
bool rf_ansi_monochrome_ok(const char *s, char *why, size_t whysz);

/* main.c */
int rf_self_test(void);

#endif
