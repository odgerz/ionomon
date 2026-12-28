"""sim.py - deterministic demo states and the live cycling simulation.

--sim-state quiet|lightning|sid|both seeds one frozen scene that matches the
design mockups.  --sim seeds the quiet scene and then tells a 15-minute story
once per second: quiet, sferics, meteors, a lightning approach, a daytime SID.
Keys 1/2/3 inject a close strike, a daytime SID and a big overdense ping.
"""

import math
import time

from physics import (BUCKETS, BUCKET_SEC, RF_NB, RF_NLK, RF_NPM, RF_NML,
                     SEV_BOLD, SEV_DIM, SEV_INVERT, SEV_NORMAL, TAG_433, TAG_MET, TAG_VLF,
                     Hist, Spark, json_sid, log, meteor_ping, set_goes, set_kp,
                     sferics_sample, sid_tick, lightning_tick, solar_elevation,
                     spark_add, spark_level, vlf_sample, wh57_report)

SIM_LIVE, SIM_QUIET, SIM_LIGHTNING, SIM_SID, SIM_BOTH = range(5)


class Rng:
    """simple deterministic PRNG (xorshift32), same sequence as the C version"""

    def __init__(self):
        self.state = 0x1F2E3D4C

    def unit(self):
        x = self.state
        x ^= (x << 13) & 0xFFFFFFFF
        x ^= x >> 17
        x ^= (x << 5) & 0xFFFFFFFF
        self.state = x & 0xFFFFFFFF
        return (x & 0xFFFFFF) / float(0x1000000)

    def sym(self):
        return self.unit() * 2.0 - 1.0


_rng = Rng()


def local_at(day_ref, hour, minute, sec):
    lt = time.localtime(day_ref)
    try:
        return int(time.mktime((lt.tm_year, lt.tm_mon, lt.tm_mday, hour, minute, sec, 0, 0, -1)))
    except (OverflowError, ValueError):
        return day_ref


def seed_baseline(s, t_end, nlk, npm, nml):
    """Seed 15 minutes of steady beacon history ending at t_end."""
    for i in range(30, 0, -1):
        t = t_end - i * 30
        vlf_sample(s, t, RF_NLK, nlk + 0.3 * math.sin(i * 0.7))
        vlf_sample(s, t, RF_NPM, npm + 0.3 * math.sin(i * 0.5))
        vlf_sample(s, t, RF_NML, nml + 0.3 * math.sin(i * 0.9))


def seed_sferics_base(s, t_end, rate):
    for i in range(20, 0, -1):
        sferics_sample(s, t_end - i * 60, rate + (i % 3) - 1.0, 7.5)


def seed_wh57_online(s, t, count):
    wh57_report(s, t, True, count, True, 255.0, True, True, True, -61.0)


def clear_log(s):
    s.log.clear()


def _levels(s, t0, vl, ll, ml):
    s.sp_vlf = Spark()
    s.sp_met = Spark()
    s.sp_lt = Spark()
    for i in range(BUCKETS):
        bt = t0 - (BUCKETS - 1 - i) * BUCKET_SEC
        if vl is not None:
            spark_level(s.sp_vlf, bt, vl[i])
        if ll is not None and ll[i] > 0:
            spark_level(s.sp_lt, bt, ll[i])
        if ml is not None:
            spark_level(s.sp_met, bt, ml[i])


def seed_quiet(s, now):
    t0 = local_at(now, 1, 59, 0)
    if t0 > now:
        t0 -= 86400
    seed_baseline(s, t0 - 60, 28.4, 14.1, 11.2)
    vlf_sample(s, t0 - 30, RF_NLK, 28.4)
    vlf_sample(s, t0 - 30, RF_NPM, 14.1)
    vlf_sample(s, t0 - 30, RF_NML, 11.2)
    seed_sferics_base(s, t0, 12.0)
    sferics_sample(s, t0 - 20, 12.0, 7.8)
    set_kp(s, 2.3)

    seed_wh57_online(s, t0 - 3600, 0)
    wh57_report(s, t0 - 60, True, 0, False, 0.0, True, True, True, -61.0)
    s.src_seen[2] = True
    s.src_last[2] = t0
    s.met.have_best = True
    s.met.best_snr = 18.0
    s.met.best_dur = 0.9
    s.met.best_t = t0
    for k in range(14):
        s.met.pings.push(t0 - 60 * (k + 1), 10.0 + (k % 5))

    _levels(s, t0,
            [0, 0, 1, 0, 1, 1, 2, 1, 0, 0, 1, 0],
            None,
            [0, 0, 0, 1, 2, 3, 5, 6, 4, 2, 1, 0])
    clear_log(s)
    log(s, local_at(t0, 1, 12, 19), TAG_433, SEV_DIM, True, "WH57 heartbeat batt ok   RSSI -61 dB")
    log(s, local_at(t0, 1, 49, 3), TAG_VLF, SEV_NORMAL, False, "NLK 24.8k      steady    +28.4 dB (no SID)")
    log(s, local_at(t0, 1, 56, 10), TAG_VLF, SEV_BOLD, False, "sferic burst   34/min    peak 7.8 kHz")
    log(s, local_at(t0, 1, 58, 42), TAG_MET, SEV_BOLD, False, "ping +18.2 dB  dur 0.9s  doppler -42 Hz  (overdense)")


def seed_lightning(s, now):
    t0 = local_at(now, 2, 14, 30)
    if t0 > now:
        t0 -= 86400
    seed_baseline(s, t0 - 60, 28.1, 13.9, 11.0)
    vlf_sample(s, t0 - 30, RF_NLK, 28.1)
    vlf_sample(s, t0 - 30, RF_NPM, 13.9)
    vlf_sample(s, t0 - 30, RF_NML, 11.0)
    seed_sferics_base(s, t0, 14.0)
    sferics_sample(s, t0 - 10, 88.0, 8.2)
    set_kp(s, 2.3)

    seed_wh57_online(s, t0 - 3 * 3600, 0)
    wh57_report(s, local_at(t0, 1, 40, 2), True, 1, True, 38.0, True, True, True, -62.0)
    wh57_report(s, local_at(t0, 2, 6, 19), True, 2, True, 31.0, True, True, True, -62.0)
    wh57_report(s, local_at(t0, 2, 11, 51), True, 3, True, 17.0, True, True, True, -61.0)
    wh57_report(s, local_at(t0, 2, 14, 8), True, 4, True, 12.0, True, True, True, -60.0)
    s.src_seen[2] = True
    s.met.have_best = True
    s.met.best_snr = 18.0
    s.met.best_dur = 0.9
    s.met.best_t = t0
    for k in range(11):
        s.met.pings.push(t0 - 60 * (k + 1), 10.0 + (k % 5))

    _levels(s, t0,
            [0, 0, 1, 0, 1, 1, 2, 1, 0, 1, 3, 7],
            [0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 4, 7],
            [0, 0, 0, 1, 2, 3, 5, 6, 4, 2, 1, 0])
    clear_log(s)
    log(s, local_at(t0, 1, 40, 2), TAG_433, SEV_BOLD, False, "STRIKE  38 km (23.6 mi)  count #1  RSSI -62 dB")
    log(s, local_at(t0, 2, 6, 19), TAG_433, SEV_BOLD, False, "STRIKE  31 km (19.3 mi)  count #2  RSSI -62 dB")
    log(s, local_at(t0, 2, 11, 51), TAG_433, SEV_INVERT, False, "STRIKE  17 km (10.6 mi)  count #3  RSSI -61 dB")
    log(s, local_at(t0, 2, 14, 7), TAG_VLF, SEV_BOLD, False, "sferic burst   94/min   peak 8.2 kHz")
    log(s, local_at(t0, 2, 14, 8), TAG_433, SEV_INVERT, False, "STRIKE  12 km (7.5 mi)  count #4  RSSI -60 dB")


def seed_sid(s, now, with_lightning):
    """daytime SID: 12:14 PT"""
    t0 = local_at(now, 12, 14, 0)
    if t0 > now:
        t0 -= 86400
    onset = t0 - 4 * 60
    seed_baseline(s, onset - 60, 28.3, 14.0, 11.1)
    set_goes(s, onset - 120, "M2.4")
    set_kp(s, 3.0)
    # SID onset 4 min before t0: NPM +4.6, NML +2.6 (two-beacon confirmation)
    vlf_sample(s, onset, RF_NLK, 28.6)
    vlf_sample(s, onset, RF_NPM, 18.6)
    vlf_sample(s, onset, RF_NML, 13.7)
    for i in range(1, 9):
        t = onset + i * 30
        peak = 5.1 if i <= 3 else 5.1 - 0.5 * (i - 3)
        vlf_sample(s, t, RF_NLK, 29.5)
        vlf_sample(s, t, RF_NPM, 14.0 + peak)
        vlf_sample(s, t, RF_NML, 14.1)
    seed_sferics_base(s, t0, 9.0)
    sferics_sample(s, t0 - 5, 9.0, 7.1)

    seed_wh57_online(s, t0 - 5 * 3600, 0)
    if with_lightning:
        wh57_report(s, t0 - 9 * 60, True, 1, True, 29.0, True, True, True, -61.0)
        wh57_report(s, t0 - 134, True, 2, True, 12.0, True, True, True, -60.0)
    else:
        wh57_report(s, t0 - 600, True, 0, True, 255.0, True, True, True, -61.0)
    s.src_seen[2] = True
    s.met.have_best = True
    s.met.best_snr = 15.4
    s.met.best_dur = 0.6
    s.met.best_t = t0
    for k in range(9):
        s.met.pings.push(t0 - 300 * (k + 1), 9.0 + (k % 4))

    s.sp_met = Spark()
    mshape = [2, 3, 2, 2, 3, 4, 3, 2, 2, 3, 2, 2]
    for i in range(BUCKETS):
        bt = t0 - (BUCKETS - 1 - i) * BUCKET_SEC
        for _ in range(mshape[i]):
            spark_add(s.sp_met, bt, 1.0, True)

    # make sure the SID alert is active for the demo even if gates differed
    s.sid.active = True
    s.sid.onset = onset
    s.sid.beacon = RF_NPM
    s.sid.onset_delta = 4.6
    s.sid.peak_delta = 5.1

    clear_log(s)
    log(s, onset - 15 * 60, TAG_MET, SEV_BOLD, False, "ping +15.4 dB  dur 0.6s  doppler +18 Hz  (underdense)")
    log(s, onset - 90, TAG_VLF, SEV_BOLD, False, "NPM 21.4k      rising    %+.1f dB" % 2.4)
    log(s, onset, TAG_VLF, SEV_INVERT, False, "SID onset  NPM 21.4k +4.6 dB  GOES M2.4")
    if with_lightning:
        log(s, t0 - 9 * 60, TAG_433, SEV_BOLD, False, "STRIKE  29 km (18.0 mi)  count #1  RSSI -61 dB")
        log(s, t0 - 134, TAG_433, SEV_INVERT, False, "STRIKE  12 km (7.5 mi)  count #2  RSSI -60 dB")
    log(s, t0 - 30, TAG_VLF, SEV_NORMAL, False, "GOES X-ray     M2.4      flare confirmed")


def sim_seed(s, mode, now):
    if mode == SIM_LIGHTNING:
        seed_lightning(s, now)
    elif mode == SIM_SID:
        seed_sid(s, now, False)
    elif mode == SIM_BOTH:
        seed_sid(s, now, True)
    else:
        seed_quiet(s, now)


def sim_step(s, now, tick):
    """Live simulation: called once per second.  Cycles through a story."""
    phase = tick % 900   # 15 minute story loop

    # steady beacon samples every 5 s with small noise
    if tick % 5 == 0:
        sid_bump = 0.0
        if 600 <= phase < 840:
            x = (phase - 600) / 240.0
            sid_bump = math.sin(x * 3.14159265)
        vlf_sample(s, now, RF_NLK, 28.4 + 0.4 * _rng.sym() + 1.0 * sid_bump)
        vlf_sample(s, now, RF_NPM, 14.1 + 0.4 * _rng.sym() + 4.8 * sid_bump)
        vlf_sample(s, now, RF_NML, 11.2 + 0.4 * _rng.sym() + 3.2 * sid_bump)
    if tick % 10 == 0:
        rate = 10.0 + 4.0 * _rng.unit()
        if 240 <= phase < 300:
            rate = 60.0 + 40.0 * _rng.unit()
        sferics_sample(s, now, rate, 7.0 + 2.0 * _rng.unit())
    if tick % 60 == 30:
        c = s.wh.prev_count if s.wh.have_count else 0
        wh57_report(s, now, True, c, False, 0.0, True, True, True, -61.0 + _rng.sym())
    # meteor pings
    if _rng.unit() < 0.08:
        dur = 0.1 + _rng.unit() * 2.4
        snr = 6.0 + _rng.unit() * 16.0
        meteor_ping(s, now, snr, dur, True, _rng.sym() * 80.0)
    # lightning approach
    if phase in (330, 380, 420, 450):
        dist = {330: 36.0, 380: 28.0, 420: 17.0, 450: 12.0}[phase]
        k = {330: 0, 380: 1, 420: 2, 450: 3}[phase]
        c = (s.wh.prev_count if s.wh.have_count else 0) + 1
        wh57_report(s, now, True, c, True, dist, True, True, True, -60.0 - k)
    if phase == 590:
        set_goes(s, now, "M2.4")
    if phase == 0 and tick > 0:
        set_goes(s, now, "B2.1")
    sid_tick(s, now)
    lightning_tick(s, now)


# ---------------- interactive --sim hotkeys ----------------
def ensure_baseline(s, now):
    base = (28.4, 14.1, 11.2)
    for b in range(RF_NB):
        if s.b[b].have_base:
            continue
        for i in range(30, 0, -1):
            vlf_sample(s, now - 90 - i * 30, b, base[b])


def inject_strike(s, now):
    if not s.wh.have_count:
        wh57_report(s, now - 1, True, 0, False, 0.0, True, True, True, -61.0)
    c = s.wh.prev_count + 1
    km = s.cfg.alert_km if s.cfg.alert_km < 12.0 else 12.0
    if km < 1.0:
        km = 1.0
    wh57_report(s, now, True, c, True, km, True, True, True, -60.0)
    sferics_sample(s, now, 88.0, 8.2)


def inject_sid(s, now):
    ensure_baseline(s, now)
    set_goes(s, now, "M2.4")
    was_active = s.sid.active
    npm_base = s.b[RF_NPM].baseline if s.b[RF_NPM].have_base else 14.1
    nml_base = s.b[RF_NML].baseline if s.b[RF_NML].have_base else 11.2
    nlk_base = s.b[RF_NLK].baseline if s.b[RF_NLK].have_base else 28.4
    daylight = solar_elevation(now, s.cfg.lat, s.cfg.lon) > 0.0
    if daylight:
        vlf_sample(s, now, RF_NLK, nlk_base + 0.3)
        vlf_sample(s, now, RF_NML, nml_base + 2.6)
        vlf_sample(s, now, RF_NPM, npm_base + 4.6)   # evaluates SID
    else:
        # Night: show the simulated daytime jump on the beacon columns without
        # feeding the daylight-gated detector (which would log "night jump ignored").
        idx = (RF_NLK, RF_NML, RF_NPM)
        val = (nlk_base + 0.3, nml_base + 2.6, npm_base + 4.6)
        for i in range(RF_NB):
            b = s.b[idx[i]]
            b.hist.push(now, val[i])
            b.snr = val[i]
            b.have = True
            b.last_sample = now
            b.delta = val[i] - b.baseline if b.have_base else 0.0
            b.tx_off = False
            if b.have_base and abs(b.delta) >= 2.0:
                b.shift_t = now
                b.shift_delta = b.delta
            if b.skywave and b.have_base and b.delta >= 2.5:
                b.big_t = now
                b.big_delta = b.delta
        s.src_seen[0] = True
        s.src_last[0] = now

    if not s.sid.active:
        # Real sky is dark: the daylight gate correctly ignored the jump.
        # This is an explicit test injection of a daytime SID, so raise it.
        d = s.b[RF_NPM].delta if s.b[RF_NPM].have_base else 4.6
        s.sid.active = True
        s.sid.onset = now
        s.sid.beacon = RF_NPM
        s.sid.onset_delta = d
        s.sid.peak_delta = d
        s.sid.calm_since = 0
        s.sid.reason = "sim daytime SID"
        log(s, now, TAG_VLF, SEV_INVERT, False, "SID onset  NPM 21.4k %+.1f dB  GOES M2.4  (sim daytime)" % d)
        json_sid(s, now, "onset")
    elif was_active:
        # already showing: refresh so the banner and bell fire again
        s.sid.onset = now
        s.sid.calm_since = 0
        log(s, now, TAG_VLF, SEV_INVERT, False,
            "SID onset  NPM 21.4k %+.1f dB  GOES M2.4  (sim re-inject)" % s.sid.onset_delta)


def sim_inject(s, now, key):
    if key == 1:
        inject_strike(s, now)
    elif key == 2:
        inject_sid(s, now)
    elif key == 3:
        meteor_ping(s, now, 24.6, 2.6, True, -35.0)
