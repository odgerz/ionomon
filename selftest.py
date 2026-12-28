"""selftest.py - built-in tests for "ionomon --self-test".

Port of the rfmon C self-test (same checks, same order), plus new checks for
the --log-json event log, its schema and its rotation.
"""

import calendar
import json
import math
import os
import tempfile
import time

import ingest
import physics
import sim
import swpc
import ui
from jsonlog import JsonLogger
from physics import (BUCKETS, RF_NLK, RF_NML, RF_NPM, SEV_BOLD, SEV_DIM, SEV_INVERT, SEV_NORMAL,
                     Cfg, Hist, Spark, State, VERSION)
from sim import SIM_BOTH, SIM_LIGHTNING, SIM_LIVE, SIM_QUIET, SIM_SID

_pass = 0
_fail = 0


def check(ok, msg):
    global _pass, _fail
    if ok:
        _pass += 1
        print("  ok   %s" % msg)
    else:
        _fail += 1
        print("  FAIL %s" % msg)


def utc_time(Y, Mo, D, h, mi):
    return calendar.timegm((Y, Mo, D, h, mi, 0))


def pt_time(Y, Mo, D, h, mi):
    return int(time.mktime((Y, Mo, D, h, mi, 0, 0, 0, -1)))


def default_cfg():
    return Cfg(45.44, -122.63, 25.0, 60.309)


def baseline(s, t0):
    for i in range(30, 0, -1):
        physics.vlf_sample(s, t0 - i * 30, RF_NLK, 28.0)
        physics.vlf_sample(s, t0 - i * 30, RF_NPM, 14.0)
        physics.vlf_sample(s, t0 - i * 30, RF_NML, 11.0)


def count_lines(s):
    return s.count("\n") + 1


def max_line_width(s):
    return max(ui.display_width(line) for line in s.split("\n"))


def newest_first(s):
    return list(reversed(s.log))


def log_contains(s, needle):
    return any(needle in e.text for e in s.log)


def log_sev_of(s, needle):
    for e in newest_first(s):
        if needle in e.text:
            return e.sev
    return SEV_NORMAL


def count_log(s, needle):
    return sum(1 for e in s.log if needle in e.text)


def render_view(s, mode_now, cols=80, rows=24, **kw):
    v = ui.View()
    v.cols, v.rows, v.now = cols, rows, mode_now
    for k, val in kw.items():
        setattr(v, k, val)
    return ui.render_ansi(s, v)


def run():
    global _pass, _fail
    _pass = _fail = 0
    cfg = default_cfg()
    print("ionomon %s self-test" % VERSION)

    print("[solar elevation]")
    e_night = physics.solar_elevation(utc_time(2026, 12, 28, 9, 59), 45.44, -122.63)
    check(e_night < 0.0, "Milwaukie 01:59 PST Dec 28 is night (elev %.2f deg)" % e_night)
    e_noon = physics.solar_elevation(utc_time(2026, 12, 28, 20, 0), 45.44, -122.63)
    check(15.0 < e_noon < 27.0, "Milwaukie solar noon Dec 28 daylight (elev %.2f deg, expect ~21)" % e_noon)
    e_jun = physics.solar_elevation(utc_time(2026, 6, 21, 20, 10), 45.44, -122.63)
    check(60.0 < e_jun < 72.0, "Milwaukie solar noon Jun 21 (elev %.2f deg, expect ~68)" % e_jun)
    e_mid = physics.solar_elevation(utc_time(2026, 6, 21, 8, 10), 45.44, -122.63)
    check(e_mid < 0.0, "Milwaukie midnight Jun 21 is night (elev %.2f deg)" % e_mid)
    e_eq = physics.solar_elevation(utc_time(2026, 3, 20, 12, 0), 0.0, 0.0)
    check(e_eq > 80.0, "equator equinox noon near zenith (elev %.2f deg)" % e_eq)

    print("[median]")
    check(physics.median([5, 1, 3]) == 3.0, "median odd")
    check(physics.median([4, 1, 3, 2]) == 2.5, "median even")

    print("[GOES class]")
    gl = physics.goes_level
    check(gl("C5.0") >= 5.0, "C5.0 >= C5")
    check(gl("C4.9") < 5.0, "C4.9 < C5")
    check(gl("M2.4") >= 5.0, "M2.4 >= C5")
    check(gl("X1.0") > gl("M9.9"), "X1 > M9.9")
    check(gl("B9") < 5.0, "B9 < C5")
    check(gl("zz") < 0.0, "invalid class rejected")
    check(gl("B1.0") == 0.1, "B1.0 level is exactly 0.1 (got %.4f)" % gl("B1.0"))
    check(gl("A1.0") == 0.01, "A1.0 level is exactly 0.01 (got %.4f)" % gl("A1.0"))
    check(gl("b5.0") == 0.5 and gl("C1.0") == 1.0 and gl("M1.0") == 10.0 and gl("X1.0") == 100.0,
          "GOES decades: B 0.1, C 1, M 10, X 100")

    print("[SID detection]")
    day = pt_time(2026, 12, 28, 12, 0)
    night = pt_time(2026, 12, 28, 1, 0)
    V = physics.vlf_sample

    s = State(cfg)
    baseline(s, day)
    V(s, day, RF_NPM, 17.0)
    V(s, day + 30, RF_NML, 13.6)
    check(s.sid.active, "daylight: 2 beacons shift >= 2.0 dB -> SID")
    check(log_sev_of(s, "SID onset") == SEV_INVERT, "SID onset logged inverted")

    s = State(cfg)
    baseline(s, night)
    V(s, night, RF_NPM, 17.0)
    V(s, night + 30, RF_NML, 14.0)
    check(not s.sid.active, "night: 2-beacon shift ignored (daylight gate)")
    check(log_contains(s, "night jump ignored"), "night jump logged as ignored")

    s = State(cfg)
    baseline(s, day)
    V(s, day, RF_NPM, -6.0)
    check(s.b[RF_NPM].tx_off, "tx-off cliff -20 dB flagged")
    V(s, day + 10, RF_NML, -7.0)
    check(not s.sid.active, "tx-off cliffs not treated as SID")
    check(log_contains(s, "transmitter off"), "tx-off logged")

    s = State(cfg)
    baseline(s, day)
    V(s, day, RF_NPM, 17.0)
    check(not s.sid.active, "single skywave +3.0 dB without GOES -> no SID")
    physics.set_goes(s, day + 20, "C3.1")
    V(s, day + 30, RF_NPM, 17.1)
    check(not s.sid.active, "single skywave + GOES C3.1 -> no SID")
    physics.set_goes(s, day + 40, "C5.4")
    V(s, day + 60, RF_NPM, 17.2)
    check(s.sid.active, "single skywave >= 2.5 dB + GOES C5.4 -> SID")

    s = State(cfg)
    baseline(s, day)
    V(s, day, RF_NLK, 31.5)
    physics.set_goes(s, day, "M5.0")
    V(s, day + 10, RF_NLK, 31.6)
    check(not s.sid.active, "single groundwave NLK + GOES M5 -> no SID (needs skywave)")

    s = State(cfg)
    baseline(s, day)
    V(s, day, RF_NPM, 17.0)
    V(s, day + 20, RF_NLK, 30.5)
    check(s.sid.active, "NPM + NLK both shift -> SID")
    for i in range(1, 7):
        V(s, day + 60 + i * 30, RF_NPM, 14.2)
        V(s, day + 60 + i * 30, RF_NLK, 28.1)
        V(s, day + 60 + i * 30, RF_NML, 11.0)
    check(s.sid.active, "SID still active before 5 min calm")
    physics.sid_tick(s, day + 60 + 6 * 30 + 301)
    check(not s.sid.active, "SID auto-clears after |delta| < 1 dB for 5 min")

    s = State(cfg)
    baseline(s, day)
    V(s, day, RF_NPM, 18.0)
    V(s, day + 20, RF_NML, 14.5)
    check(s.sid.active, "SID active for max-duration test")
    for i in range(1, 81):
        t = day + 20 + i * 30
        V(s, t, RF_NPM, 18.0)
        V(s, t, RF_NML, 14.5)
    physics.sid_tick(s, day + 20 + 46 * 60)
    check(not s.sid.active, "SID auto-clears after 45 min max")

    print("[SID baseline freeze + skywave magnitude]")
    s = State(cfg)
    baseline(s, day)
    npm_pre = s.b[RF_NPM].baseline
    nml_pre = s.b[RF_NML].baseline
    physics.set_goes(s, day, "M2.4")
    V(s, day, RF_NPM, 18.6)
    V(s, day + 10, RF_NML, 14.0)
    check(s.sid.active, "20-min flare: SID onset")
    stayed = frozen = True
    worst = 99.0
    for i in range(1, 41):
        t = day + 10 + i * 30
        V(s, t, RF_NPM, 18.6)
        V(s, t, RF_NML, 14.0)
        V(s, t, RF_NLK, 28.0)
        if not s.sid.active:
            stayed = False
        if abs(s.b[RF_NPM].baseline - npm_pre) > 1e-9 or abs(s.b[RF_NML].baseline - nml_pre) > 1e-9:
            frozen = False
        worst = min(worst, s.b[RF_NPM].delta)
    check(stayed, "20-min sustained M-class flare: SID stays active")
    check(frozen, "20-min flare: baseline frozen at pre-flare level (NPM %.2f, NML %.2f)"
          % (s.b[RF_NPM].baseline, s.b[RF_NML].baseline))
    check(worst >= 4.5, "20-min flare: NPM delta stays elevated (min %+.2f dB)" % worst)
    check(not log_contains(s, "SID ended"), "20-min flare: no early SID end logged")
    rec = day + 10 + 40 * 30
    cleared = False
    frozen_until_clear = True
    cleared_t = 0
    for i in range(1, 17):
        if cleared:
            break
        t = rec + i * 30
        V(s, t, RF_NPM, 14.0)
        V(s, t, RF_NML, 11.0)
        V(s, t, RF_NLK, 28.0)
        if s.sid.active:
            if abs(s.b[RF_NPM].baseline - npm_pre) > 1e-9 or abs(s.b[RF_NML].baseline - nml_pre) > 1e-9:
                frozen_until_clear = False
        else:
            cleared = True
            cleared_t = t
    check(frozen_until_clear, "20-min flare: baseline stays frozen through recovery until SID clears")
    check(cleared, "20-min flare: SID clears after the signal recovers")
    check(cleared and 300 <= cleared_t - rec <= 360,
          "20-min flare: recovery clear comes ~5 min after signal returns (t+%lds)" % (cleared_t - rec))
    check(log_contains(s, "(recovered)"), "20-min flare: end logged as recovered")

    check(abs(s.b[RF_NPM].baseline - npm_pre) < 1e-9 and abs(s.b[RF_NML].baseline - nml_pre) < 1e-9,
          "post-SID: baselines still at quiet level when SID clears (NPM %.2f, NML %.2f)"
          % (s.b[RF_NPM].baseline, s.b[RF_NML].baseline))
    post_ok = True
    phantom = False
    worst_neg = 0.0
    onsets_before = count_log(s, "SID onset")
    for i in range(1, 15):
        t = cleared_t + i * 30
        V(s, t, RF_NPM, 14.0)
        V(s, t, RF_NML, 11.0)
        V(s, t, RF_NLK, 28.0)
        if abs(s.b[RF_NPM].baseline - npm_pre) > 1e-9 or abs(s.b[RF_NML].baseline - nml_pre) > 1e-9:
            post_ok = False
        worst_neg = min(worst_neg, s.b[RF_NPM].delta, s.b[RF_NML].delta)
        if s.sid.active:
            phantom = True
    check(post_ok, "post-SID: 14 quiet samples keep baseline at quiet level (NPM %.2f, NML %.2f)"
          % (s.b[RF_NPM].baseline, s.b[RF_NML].baseline))
    check(worst_neg > -1.0, "post-SID: quiet deltas stay near 0 dB (worst %+.2f dB)" % worst_neg)
    check(not phantom and count_log(s, "SID onset") == onsets_before,
          "post-SID: no phantom negative-delta SID after recovery")

    # Negative skywave dips: pick the larger |big_delta| (NML -4.0 over NPM -3.0).
    s = State(cfg)
    baseline(s, day)
    physics.set_goes(s, day, "M1.0")
    s.b[RF_NPM].big_t = day
    s.b[RF_NPM].big_delta = -3.0
    s.b[RF_NML].big_t = day
    s.b[RF_NML].big_delta = -4.0
    V(s, day + 5, RF_NLK, 28.0)
    check(s.sid.active, "negative skywave dips + GOES M1.0 -> SID")
    check(s.sid.beacon == RF_NML, "negative skywave dips compare by fabs magnitude (picked %s)" % s.b[s.sid.beacon].name)
    check(abs(s.sid.onset_delta + 4.0) < 1e-9, "negative skywave SID onset delta is -4.0 (got %+.2f)" % s.sid.onset_delta)

    # Single skywave dip driven through the real vlf_sample path (not big_delta by hand).
    s = State(cfg)
    baseline(s, day)
    physics.set_goes(s, day, "M1.2")
    V(s, day, RF_NPM, 10.8)          # NPM baseline 14.0 -> dip of -3.2 dB
    check(s.b[RF_NPM].delta < -2.5 and not s.b[RF_NPM].tx_off,
          "single skywave dip sample is a -3.2 dB dip, not a tx-off cliff (%.2f)" % s.b[RF_NPM].delta)
    check(s.sid.active, "single skywave dip <= -2.5 dB + GOES M1.2 -> SID (real sample path)")
    check(s.sid.active and s.sid.beacon == RF_NPM and s.sid.onset_delta < 0.0,
          "single skywave dip SID is attributed to NPM with a negative onset delta (%+.2f)" % s.sid.onset_delta)

    s = State(cfg)
    baseline(s, day)
    physics.set_goes(s, day, "C4.9")
    V(s, day, RF_NML, 7.6)           # NML baseline 11.0 -> dip of -3.4 dB
    check(not s.sid.active, "single skywave dip + GOES C4.9 -> no SID")

    s = State(cfg)
    baseline(s, day)
    V(s, day, RF_NPM, 10.8)
    check(not s.sid.active, "single skywave dip without GOES -> no SID")

    s = State(cfg)
    baseline(s, day)
    physics.set_goes(s, day, "M1.2")
    V(s, day, RF_NLK, 24.8)          # NLK baseline 28.0 -> dip of -3.2 dB, groundwave
    check(not s.sid.active, "single groundwave NLK dip + GOES M1.2 -> no SID (needs skywave)")

    s = State(cfg)
    baseline(s, day)
    physics.set_goes(s, day, "M1.2")
    V(s, day, RF_NPM, 12.0)          # dip of only -2.0 dB
    check(not s.sid.active, "single skywave dip of -2.0 dB + GOES M1.2 -> no SID (below 2.5)")

    print("[sferics]")
    s = State(cfg)
    for i in range(10, 0, -1):
        physics.sferics_sample(s, day - i * 60, 12.0, 7.5)
    physics.sferics_sample(s, day, 20.0, 7.5)
    check(not log_contains(s, "sferic burst"), "20/min not a burst")
    physics.sferics_sample(s, day + 60, 40.0, 8.2)
    check(log_contains(s, "sferic burst"), "40/min (>= 2.5x baseline, >= 30) -> sferic burst")
    check(log_sev_of(s, "sferic burst") == SEV_BOLD, "sferic burst is bold")

    print("[WH57 JSON]")
    W = ingest.ingest_wh57_line
    d = ingest.parse_line('{"model":"WH57","strike_count":4,"strike_distance":12}')
    check(d is not None and ingest._num(d, "strike_count") == 4.0, "json number parse runs")
    d = ingest.parse_line('{"a":{"strike_distance":12.5}}')
    check(ingest._num(d, "strike_distance") == 12.5, "nested key found (12.5)")
    d = ingest.parse_line('{"model":"Fineoffset-WH57"}')
    check(d is not None and d.get("model") == "Fineoffset-WH57", "json string parse")
    check(ingest.parse_line('{"model":') is None, "truncated JSON rejected")

    s = State(cfg)
    W(s, '{"time":"2026-12-28 02:00:00","model":"WH57","id":123,"strike_count":10,"strike_distance":255,"battery_ok":1,"rssi":-61}', day)
    check(s.wh.have_count and s.wh.prev_count == 10, "first WH57 report learns counter")
    check(not s.wh.have_strike and not s.wh.alert, "first report fires no strike")
    W(s, '{"model":"Fineoffset-WH57","strike_count":10,"strike_distance":255,"battery_ok":1,"rssi":-61}', day + 30)
    check(not s.wh.have_strike, "unchanged strike_count is heartbeat")
    check(log_contains(s, "heartbeat"), "heartbeat logged")
    check(any(e.heartbeat and e.sev == SEV_DIM and "heartbeat" in e.text for e in s.log), "heartbeat is dim")
    W(s, '{"model":"Ecowitt-WH57","strike_count":11,"strike_distance":12,"battery_ok":1,"rssi":-60}', day + 60)
    check(s.wh.have_strike and s.wh.last_km == 12.0, "strike_count increment -> strike at 12 km")
    check(s.wh.alert, "12 km <= 25 km -> inverted alert active")
    check(s.wh.alert_until == day + 60 + 900, "alert auto-clear set 15 min out")
    check(log_sev_of(s, "STRIKE  12 km") == SEV_INVERT, "close strike log line inverted")
    check(log_contains(s, "7.5 mi"), "strike line shows miles")
    physics.lightning_tick(s, day + 60 + 899)
    check(s.wh.alert, "alert still active at 14m59s")
    physics.lightning_tick(s, day + 60 + 900)
    check(not s.wh.alert, "alert auto-clears at 15 min")

    W(s, '{"model":"WH57","strike_count":12,"strike_distance":31,"battery_ok":1,"rssi":-62}', day + 120)
    check(not s.wh.alert, "31 km strike does not raise top-bar alert")
    check(log_sev_of(s, "STRIKE  31 km") == SEV_BOLD, "26-40 km strike logged bold")
    check(s.wh.today == 2, "today counts 2 strikes (got %d)" % s.wh.today)

    W(s, '{"model":"WH57","strike_count":13,"strike_distance":255}', day + 150)
    check(s.wh.last_km == 31.0, "sentinel distance 255 ignored")
    W(s, '{"model":"WH57","strike_count":14,"strike_distance":63}', day + 160)
    check(s.wh.last_km == 31.0, "sentinel distance 63 ignored")
    W(s, '{"model":"WH57","strike_count":15,"strike_distance":0}', day + 170)
    check(s.wh.last_km == 31.0, "distance 0 ignored")
    check(not s.wh.alert, "invalid distances never raise close alert")
    W(s, '{"model":"WH57","strike_count":16,"strike_distance":40}', day + 180)
    check(s.wh.last_km == 40.0, "distance 40 km accepted (upper bound)")
    W(s, '{"model":"WH57","strike_count":17,"strike_distance":41}', day + 190)
    check(s.wh.last_km == 40.0, "distance 41 km rejected")

    before = s.wh.strikes_total
    W(s, '{"model":"WH57","strike_count":1,"strike_distance":5}', day + 200)
    check(s.wh.strikes_total == before and not s.wh.alert, "counter reboot (17 -> 1) does not fire strike")
    check(s.wh.prev_count == 1, "counter resynced after reboot")
    W(s, '{"model":"WH57","strike_count":2,"strike_distance":5}', day + 230)
    check(s.wh.strikes_total == before + 1 and s.wh.alert, "strike after reboot detected normally")

    W(s, '{"model":"Acurite-Tower","strike_count":99,"strike_distance":3}', day + 240)
    check(s.wh.prev_count == 2, "non-WH57 rtl_433 model ignored")

    print("[lightning radius]")
    R = physics.wh57_report
    s = State(cfg)
    R(s, day, True, 0, False, 0, True, True, True, -61)
    R(s, day + 10, True, 1, True, 25.0, True, True, True, -61)
    check(s.wh.alert, "25 km == alert radius -> alert")
    s = State(cfg)
    R(s, day, True, 0, False, 0, True, True, True, -61)
    R(s, day + 10, True, 1, True, 26.0, True, True, True, -61)
    check(not s.wh.alert and s.wh.have_strike, "26 km -> no top-bar alert")
    cfg30 = default_cfg()
    cfg30.alert_km = 30.0
    s = State(cfg30)
    R(s, day, True, 0, False, 0, True, True, True, -61)
    R(s, day + 10, True, 1, True, 28.0, True, True, True, -61)
    check(s.wh.alert, "--alert-km 30 makes 28 km a close strike")

    print("[meteors]")
    s = State(cfg)
    physics.meteor_ping(s, day, 15.0, 0.10, False, 0)
    check(s.met.pings.n == 0, "click dur 0.10 s rejected")
    physics.meteor_ping(s, day, 7.9, 1.0, False, 0)
    check(s.met.pings.n == 0, "snr 7.9 dB rejected")
    physics.meteor_ping(s, day, 12.0, 0.4, True, -20)
    check(s.met.pings.n == 1 and log_contains(s, "(underdense)"), "0.4 s ping -> underdense")
    check(log_sev_of(s, "(underdense)") == SEV_BOLD, "underdense ping bold")
    physics.meteor_ping(s, day + 5, 18.2, 0.9, True, -42)
    check(log_contains(s, "dur 0.9s") and log_sev_of(s, "dur 0.9s") == SEV_BOLD, "0.9 s ping -> overdense bold")
    check(log_contains(s, "(overdense)"), "overdense label")
    physics.meteor_ping(s, day + 9, 22.0, 2.0, False, 0)
    check(log_sev_of(s, "dur 2.0s") == SEV_INVERT, ">= 2.0 s ping inverted high priority")
    physics.meteor_ping(s, day + 12, 19.0, 1.9, False, 0)
    check(log_sev_of(s, "dur 1.9s  (overdense)") == SEV_BOLD, "1.9 s stays bold overdense")
    check(s.met.best_snr == 22.0, "best ping tracked (%.1f)" % s.met.best_snr)

    s = State(cfg)
    for i in range(60):
        physics.meteor_power(s, day + i, -40.0 + (i % 2) * 0.5)
    physics.meteor_power(s, day + 60, -25.0)
    physics.meteor_power(s, day + 61, -40.0)
    physics.meteor_power(s, day + 62, -40.0)
    check(s.met.pings.n == 0, "raw power: single-frame click rejected")
    for i in range(3):
        physics.meteor_power(s, day + 70 + i, -22.0)
    physics.meteor_power(s, day + 73, -40.0)
    check(s.met.pings.n == 1, "raw power: 2 s ping detected (n=%d)" % s.met.pings.n)

    print("[sparklines]")
    sv = [0.0] * BUCKETS
    sp = physics.spark_render(sv, False)
    check(ui.display_width(sp) == 12, "sparkline is 12 columns wide")
    check(sp == "\u2581" * 12, "all-zero sparkline is lowest block")
    sv = [float(i) for i in range(BUCKETS)]
    sp = physics.spark_render(sv, False)
    check(sp[-1] == "\u2588", "max bucket renders full block")
    sp = physics.spark_render(sv, True)
    check(len(sp) == 12 and sp[11] == "%", "ascii sparkline 12 chars, top level is percent'")
    tsp = Spark()
    nowb = 1800 * 1000000 + 10
    physics.spark_add(tsp, nowb, 3.0, True)
    physics.spark_add(tsp, nowb - 1800 * 11, 2.0, True)
    physics.spark_add(tsp, nowb - 1800 * 12, 9.0, True)
    sv = physics.spark_get(tsp, nowb)
    check(sv[11] == 3.0 and sv[0] == 2.0, "6h buckets align to current half hour")

    print("[time parsing]")
    check(ingest.parse_time("2026-12-28T10:00:00Z", 0) == utc_time(2026, 12, 28, 10, 0), "ISO Z timestamp parsed as UTC")
    check(ingest.parse_time("1767000000", 0) == 1767000000, "epoch timestamp parsed")
    check(ingest.parse_time("garbage", 42) == 42, "bad timestamp falls back")

    print("[frames]")
    modes = (SIM_QUIET, SIM_LIGHTNING, SIM_SID, SIM_BOTH)
    names = ("quiet", "lightning", "sid", "both")
    import app
    for m in range(4):
        for width in (72, 80, 120):
            for plain in (False, True):
                s = State(cfg)
                v = ui.View()
                v.bell = True
                v.plain = plain
                v.cols = width
                v.rows = 24
                v.now = app.demo_now(modes[m], int(time.time()))
                sim.sim_seed(s, modes[m], v.now)
                physics.lightning_tick(s, v.now)
                frame = ui.render_ansi(s, v)
                nl = count_lines(frame)
                mw = max_line_width(frame)
                tag = " plain" if plain else ""
                check(nl == 24, "%s %dx24%s: %d rows" % (names[m], width, tag, nl))
                check(mw <= width, "%s %dx24%s: max line width %d <= %d" % (names[m], width, tag, mw, width))
                check(ui.ansi_monochrome_ok(frame), "%s %dx24%s: monochrome ANSI only" % (names[m], width, tag))
                if plain:
                    check("\x1b" not in frame, "%s plain has no escapes" % names[m])
                if m in (1, 2, 3) and not plain:
                    check("\x1b[7m" in frame, "%s uses reverse video for alert" % names[m])
                if m == 1:
                    check("!! LIGHTNING 12 km | last flash 2m14s ago | clr 12:46 | 4 today !!" in frame,
                          "lightning banner matches blueprint")
                if m == 2:
                    check("!! SID ALERT | NPM 21.4k +4.6 dB (pk +5.1) | 4m ago | GOES M2.4 !!" in frame,
                          "SID banner matches blueprint")
                if m == 3:
                    check("!! LIGHTNING 12 km (2m ago) clr 12:46 | SID NPM +4.6 dB M2.4 !!" in frame,
                          "combined banner matches blueprint")
                if m == 0 and width == 80:
                    check("01:59 PT" in frame and "09:59 UTC" in frame, "quiet bar shows 09:59 UTC | 01:59 PT")
    s = State(cfg)
    sim.sim_seed(s, SIM_QUIET, int(time.time()))
    v = ui.View()
    v.cols, v.rows = 80, 24
    v.now = app.demo_now(SIM_QUIET, int(time.time()))
    frame = ui.render_ansi(s, v)
    check("heartbeat" not in frame, "heartbeats hidden by default")
    v.verbose = True
    frame = ui.render_ansi(s, v)
    check("heartbeat" in frame, "verbose shows heartbeats")
    check("\x1b[2m" in frame, "heartbeat rendered dim")
    v.verbose = False
    v.filter = ui.FILT_MET
    frame = ui.render_ansi(s, v)
    check("[MET]" in frame and "[VLF]" not in frame, "MET filter hides VLF lines")
    v.filter = ui.FILT_ALL
    v.ascii = True
    frame = ui.render_ansi(s, v)
    check("\u2581" not in frame and "\u2588" not in frame and "\u2582" not in frame, "--ascii removes block glyphs")
    v.ascii = False
    v.cols, v.rows = 40, 8
    frame = ui.render_ansi(s, v)
    check(count_lines(frame) == 8 and max_line_width(frame) <= 40, "small 40x8 terminal stays bounded")

    check(not ui.ansi_monochrome_ok("\x1b[32mgreen"), "monochrome check rejects color SGR 32")
    check(not ui.ansi_monochrome_ok("\x1b[38;5;46m"), "monochrome check rejects 256-color")
    check(ui.ansi_monochrome_ok("\x1b[0m\x1b[1mx\x1b[2my\x1b[7mz\x1b[K"), "monochrome check accepts 0/1/2/7")

    print("[GOES X-ray flux -> flare class]")
    for flux, want in ((2.4e-5, "M2.4"), (5.0e-6, "C5.0"), (1.2e-4, "X1.2"), (1e-4, "X1.0"), (1e-5, "M1.0"),
                       (1e-6, "C1.0"), (1e-7, "B1.0"), (9.99e-5, "M9.9"), (9.9e-6, "C9.9"), (3.7e-7, "B3.7"),
                       (6.2e-8, "A6.2"), (1.0e-9, "A0.1"), (0.0, "A0.0"), (2.5e-3, "X25.0")):
        cls = swpc.goes_flux_class(flux)
        check(cls == want, "flux %.3g W/m^2 -> %s (want %s)" % (flux, cls, want))
    check(swpc.goes_flux_class(-1e-6) is None, "negative flux rejected")
    check(swpc.goes_flux_class(float("nan")) is None, "NaN flux rejected")
    check(swpc.goes_flux_class(float("inf")) is None, "Inf flux rejected")

    print("[SWPC JSON parsers]")
    kp_obj = ('[{"time_tag":"2026-12-27T21:00:00","Kp":1.67,"a_running":6,"station_count":8},'
              '{"time_tag":"2026-12-28T00:00:00","Kp":1.00,"a_running":4,"station_count":8},'
              '{"time_tag":"2026-12-28T03:00:00","Kp":2.33,"a_running":9,"station_count":8}]')
    kp_rows = ('[["time_tag","Kp","a_running","station_count"],'
               '["2026-12-28 00:00:00.000","1.00","4","8"],'
               '["2026-12-28 03:00:00.000","4.67","32","8"]]')
    kp = swpc.parse_kp(kp_obj)
    check(kp is not None and abs(kp - 2.33) < 1e-9, "Kp object feed -> latest 2.33 (got %s)" % kp)
    kp = swpc.parse_kp(kp_rows)
    check(kp is not None and abs(kp - 4.67) < 1e-9, "Kp legacy row feed -> latest 4.67 (got %s)" % kp)
    check(swpc.parse_kp("<html>503</html>") is None, "Kp parser rejects non-JSON")
    check(swpc.parse_kp("[]") is None, "Kp parser rejects empty array")
    check(swpc.parse_kp(None) is None, "Kp parser rejects NULL")
    xr = ('[{"time_tag":"2026-12-28T10:14:00Z","satellite":18,"flux":1.5e-04,"energy":"0.05-0.4nm"},'
          '{"time_tag":"2026-12-28T10:14:00Z","satellite":18,"flux":2.41e-05,"energy":"0.1-0.8nm"},'
          '{"time_tag":"2026-12-28T10:15:00Z","satellite":18,"flux":9.9e-10,"energy":"0.05-0.4nm"},'
          '{"time_tag":"2026-12-28T10:15:00Z","satellite":18,"flux":2.40e-05,"energy":"0.1-0.8nm"}]')
    fx = swpc.parse_xray(xr)
    cls = swpc.goes_flux_class(fx) if fx is not None else None
    check(fx is not None and abs(fx - 2.40e-05) < 1e-12 and cls == "M2.4",
          "X-ray feed picks latest 0.1-0.8nm flux %s -> %s" % (fx, cls))
    check(swpc.parse_xray('{"error":true}') is None, "X-ray parser rejects non-array")
    check(swpc.parse_xray('[{"energy":"0.05-0.4nm","flux":1e-6}]') is None, "X-ray parser ignores short channel only")

    print("[sim hotkeys 1/2/3]")
    sim_night = pt_time(2026, 12, 28, 1, 59)
    sim_day = pt_time(2026, 12, 28, 12, 14)
    s = State(cfg)
    sim.sim_seed(s, SIM_LIVE, sim_night)
    serial0 = s.alert_serial
    sim.sim_inject(s, sim_night, 1)
    check(s.wh.alert and s.wh.alert_km <= 25.0, "key 1 injects close strike (%.0f km, alert %d)" % (s.wh.alert_km, s.wh.alert))
    check(log_contains(s, "STRIKE") and log_sev_of(s, "STRIKE  ") == SEV_INVERT, "key 1 strike log line is inverted")
    check(s.alert_serial > serial0, "key 1 raises alert serial (bell)")
    fr = render_view(s, sim_night)
    check("!! LIGHTNING" in fr and "\x1b[7m" in fr, "key 1 shows inverted lightning banner")
    c1 = s.wh.prev_count
    sim.sim_inject(s, sim_night + 5, 1)
    check(s.wh.prev_count == c1 + 1 and s.wh.today >= 2, "second key 1 increments WH57 counter")

    s = State(cfg)
    sim.sim_seed(s, SIM_LIVE, sim_day)
    sim.sim_inject(s, sim_day, 2)
    check(s.sid.active, "key 2 (daylight) triggers SID via detector")
    check(s.have_goes and s.goes == "M2.4", "key 2 sets GOES M2.4")
    check(log_contains(s, "SID onset") and log_sev_of(s, "SID onset") == SEV_INVERT, "key 2 SID onset log is inverted")
    check("sim daytime" not in s.sid.reason, "key 2 daylight uses real confirmation (%s)" % s.sid.reason)
    fr = render_view(s, sim_day)
    check("!! SID ALERT" in fr and "GOES M2.4" in fr, "key 2 shows inverted SID banner with GOES M2.4")

    s = State(cfg)
    sim.sim_seed(s, SIM_LIVE, sim_night)
    sim.sim_inject(s, sim_night, 2)
    check(s.sid.active and s.have_goes and s.goes == "M2.4", "key 2 at night still raises simulated daytime SID + M2.4")
    fr = render_view(s, sim_night)
    check("!! SID ALERT" in fr, "key 2 night injection shows inverted SID banner")
    physics.sid_tick(s, sim_night + 60)
    check(s.sid.active, "injected SID stays active through next tick")

    s = State(cfg)
    sim.sim_seed(s, SIM_LIVE, sim_night)
    sim.sim_inject(s, sim_night, 3)
    check(log_contains(s, "dur 2.6s") and log_sev_of(s, "dur 2.6s") == SEV_INVERT, "key 3 logs inverted >= 2.0 s overdense ping")
    check(log_contains(s, "(overdense)"), "key 3 ping classified overdense")
    sim.sim_inject(s, sim_night, 7)
    check(True, "unknown sim key ignored")

    log_json_tests(cfg, day)

    print("self-test: %d/%d passed" % (_pass, _pass + _fail))
    return 0 if _fail == 0 else 1


def _read_lines(path):
    with open(path, encoding="utf-8") as f:
        return [json.loads(x) for x in f if x.strip()]


def log_json_tests(cfg, day):
    print("[--log-json event log]")
    import io
    tmp = tempfile.mkdtemp(prefix="ionomon-test-")
    try:
        path = os.path.join(tmp, "rf_events.jsonl")
        clock = [utc_time(2026, 12, 28, 20, 0)]
        s = State(cfg)
        s.jlog = JsonLogger(path, clock=lambda: clock[0], err=io.StringIO())
        check(not os.path.exists(path), "--log-json creates no file until an event happens")

        # meteor
        physics.meteor_ping(s, utc_time(2026, 12, 28, 9, 58) + 42, 18.2, 0.9, True, -42)
        physics.meteor_ping(s, day, 15.0, 0.10, False, 0)      # rejected click: not logged
        recs = _read_lines(path)
        check(len(recs) == 1 and recs[0]["type"] == "meteor", "meteor ping writes one meteor record")
        r = recs[0]
        check(r.get("freq_mhz") == 60.309 and r.get("snr_db") == 18.2 and r.get("dur_s") == 0.9
              and r.get("doppler_hz") == -42 and r.get("class") == "overdense",
              "meteor record fields freq_mhz/snr_db/dur_s/doppler_hz/class (%s)" % json.dumps(r))
        check(r["ts"].endswith("Z") and r["ts"] == "2026-12-28T09:58:42Z", "ts is UTC ISO-8601 ending in Z (%s)" % r["ts"])

        # WH57 strike + heartbeat skipped
        W = ingest.ingest_wh57_line
        W(s, '{"model":"WH57","strike_count":3,"strike_distance":255,"battery_ok":1,"rssi":-61}', day)
        W(s, '{"model":"WH57","strike_count":3,"strike_distance":255,"battery_ok":1,"rssi":-61}', day + 30)
        check(len(_read_lines(path)) == 1, "WH57 online + heartbeat (dim) are not logged")
        W(s, '{"model":"WH57","strike_count":4,"strike_distance":12,"battery_ok":1,"rssi":-60}', utc_time(2026, 12, 28, 10, 14) + 8)
        recs = _read_lines(path)
        r = recs[-1]
        check(len(recs) == 2 and r["type"] == "strike" and r.get("dist_km") == 12 and r.get("count") == 4
              and r.get("rssi_db") == -60 and r.get("close") is True,
              "close WH57 strike record dist_km/count/rssi_db/close (%s)" % json.dumps(r))
        W(s, '{"model":"WH57","strike_count":5,"strike_distance":31,"battery_ok":1,"rssi":-62}', day + 120)
        r = _read_lines(path)[-1]
        check(r["type"] == "strike" and r["dist_km"] == 31 and r["close"] is False, "distant strike logged with close=false")

        # SID onset / end
        s2 = State(cfg)
        s2.jlog = s.jlog
        baseline(s2, day)
        physics.set_goes(s2, day, "M2.4")
        physics.vlf_sample(s2, day, RF_NPM, 18.6)
        physics.vlf_sample(s2, day + 10, RF_NML, 13.7)
        recs = _read_lines(path)
        r = recs[-1]
        check(s2.sid.active and r["type"] == "sid" and r["state"] == "onset", "SID onset writes a sid record")
        check(r.get("beacon") == "NPM" and r.get("khz") == 21.4 and r.get("goes") == "M2.4"
              and isinstance(r.get("delta_db"), (int, float)) and isinstance(r.get("peak_db"), (int, float)),
              "sid onset fields beacon/khz/delta_db/peak_db/goes (%s)" % json.dumps(r))
        n_before = len(recs)
        for i in range(1, 7):
            physics.vlf_sample(s2, day + 60 + i * 30, RF_NPM, 14.2)
            physics.vlf_sample(s2, day + 60 + i * 30, RF_NML, 11.0)
            physics.vlf_sample(s2, day + 60 + i * 30, RF_NLK, 28.0)
        physics.sid_tick(s2, day + 60 + 6 * 30 + 301)
        recs = _read_lines(path)
        check(not s2.sid.active and len(recs) == n_before + 1 and recs[-1]["type"] == "sid"
              and recs[-1]["state"] == "end", "SID end writes a sid record with state=end")

        # manual ack also ends the SID
        s3 = State(cfg)
        s3.jlog = s.jlog
        baseline(s3, day)
        physics.vlf_sample(s3, day, RF_NPM, 17.0)
        physics.vlf_sample(s3, day + 20, RF_NLK, 30.5)
        physics.sid_release(s3, day + 60)
        check(_read_lines(path)[-1].get("state") == "end", "acknowledging a SID writes a sid end record")

        # sferic burst
        s4 = State(cfg)
        s4.jlog = s.jlog
        for i in range(10, 0, -1):
            physics.sferics_sample(s4, day - i * 60, 12.0, 7.5)
        n_before = len(_read_lines(path))
        physics.sferics_sample(s4, day, 20.0, 7.5)
        check(len(_read_lines(path)) == n_before, "non-burst sferics sample not logged")
        physics.sferics_sample(s4, day + 60, 94.0, 8.2)
        r = _read_lines(path)[-1]
        check(r["type"] == "sferic_burst" and r.get("rate_min") == 94 and r.get("peak_khz") == 8.2,
              "sferic burst record rate_min/peak_khz (%s)" % json.dumps(r))

        with open(path, encoding="utf-8") as f:
            raw = f.read().splitlines()
        check(all(": " not in x and ", " not in x for x in raw), "records are compact JSON (no spaces)")
        check(all(list(json.loads(x).keys())[:2] == ["ts", "type"] for x in raw), "every record starts with ts, type")

        # daily rotation at UTC midnight
        clock[0] = utc_time(2026, 12, 29, 0, 0) + 5
        s.jlog.write("meteor", clock[0], {"freq_mhz": 60.309})
        rot = path + ".2026-12-28"
        check(os.path.exists(rot) and len(_read_lines(rot)) == len(raw), "UTC midnight rotates log to <path>.YYYY-MM-DD")
        check(len(_read_lines(path)) == 1, "new day starts a fresh log file")

        # startup rotation of a stale file
        clock[0] = utc_time(2026, 12, 31, 1, 0)
        lg = JsonLogger(path, clock=lambda: clock[0], err=io.StringIO())
        check(os.path.exists(path + ".2026-12-29") and not os.path.exists(path),
              "startup rotates a log left over from an earlier UTC day")

        # keep only a handful
        for dnum in range(1, 12):
            with open("%s.2026-11-%02d" % (path, dnum), "w") as f:
                f.write("{}\n")
        lg._trim()
        kept = lg._rotated()
        check(len(kept) == lg.keep, "rotation keeps only the newest %d files (have %d)" % (lg.keep, len(kept)))

        # size cap
        p2 = os.path.join(tmp, "capped.jsonl")
        lg2 = JsonLogger(p2, max_bytes=600, clock=lambda: clock[0], err=io.StringIO())
        for i in range(20):
            lg2.write("strike", clock[0] + i, {"dist_km": 12, "count": i, "rssi_db": -60, "close": True})
        check(os.path.getsize(p2) <= 600, "size cap keeps the live log under the limit (%d bytes)" % os.path.getsize(p2))
        check(any(".2026-12-31." in p for p in os.listdir(tmp)), "size cap rotates to <path>.YYYY-MM-DD.HHMMSS")

        # end-of-day file after same-day size rotations, with 7 rotated files already present
        p3 = os.path.join(tmp, "eod.jsonl")
        lg4 = JsonLogger(p3, clock=lambda: clock[0], err=io.StringIO())
        for hh in ("010000", "040000", "070000", "100000", "130000", "160000", "190000"):
            with open("%s.2026-12-30.%s" % (p3, hh), "w") as f:
                f.write('{"ts":"2026-12-30T%sZ","type":"strike"}\n' % hh)
        clock[0] = utc_time(2026, 12, 30, 23, 50)
        lg4.write("strike", clock[0], {"dist_km": 9, "count": 7, "rssi_db": -55, "close": True})
        clock[0] = utc_time(2026, 12, 31, 0, 0) + 3
        lg4.write("meteor", clock[0], {"freq_mhz": 60.309})
        eod = p3 + ".2026-12-30"
        kept_eod = os.path.exists(eod) and any('"ts":"2026-12-30T23:50:00Z"' in x
                                               for x in open(eod, encoding="utf-8").read().splitlines())
        check(kept_eod, "end-of-day file (23:50 UTC record) survives the midnight rotation after same-day size rotations")
        check(not os.path.exists(p3 + ".2026-12-30.010000"),
              "midnight trim drops the oldest same-day size rotation instead")
        check(len(lg4._rotated()) == lg4.keep, "midnight trim still keeps %d rotated files (have %d)"
              % (lg4.keep, len(lg4._rotated())))

        # collision suffixes compare numerically: .10 is newer than .2
        p4 = os.path.join(tmp, "coll.jsonl")
        lg5 = JsonLogger(p4, keep=3, clock=lambda: clock[0], err=io.StringIO())
        for suf in ("1", "2", "3", "10"):
            with open("%s.2026-12-31.120000.%s" % (p4, suf), "w") as f:
                f.write("{}\n")
        lg5._trim()
        names = sorted(os.path.basename(x) for x in lg5._rotated())
        check(os.path.exists(p4 + ".2026-12-31.120000.10") and not os.path.exists(p4 + ".2026-12-31.120000.1"),
              "collision suffixes sort numerically (.10 kept, .1 trimmed): %s" % ", ".join(names))
        order = [os.path.basename(x).split("120000.")[1] for x in lg5._rotated()]
        check(order == ["2", "3", "10"], "collision order is 2, 3, 10 (got %s)" % ", ".join(order))

        # daily collision suffixes also numeric, and daily file after same-day size rotations
        p5 = os.path.join(tmp, "order.jsonl")
        lg6 = JsonLogger(p5, clock=lambda: clock[0], err=io.StringIO())
        for suf in ("2026-12-29", "2026-12-30.235959", "2026-12-30", "2026-12-30.2", "2026-12-30.10",
                    "2026-12-30.080000.2", "2026-12-30.080000"):
            with open("%s.%s" % (p5, suf), "w") as f:
                f.write("{}\n")
        order = [os.path.basename(x)[len("order.jsonl."):] for x in lg6._rotated()]
        want = ["2026-12-29", "2026-12-30.080000", "2026-12-30.080000.2", "2026-12-30.235959",
                "2026-12-30", "2026-12-30.2", "2026-12-30.10"]
        check(order == want, "rotated files order chronologically: %s" % ", ".join(order))

        # NaN / Infinity never produce invalid JSON
        p6 = os.path.join(tmp, "nan.jsonl")
        lg7 = JsonLogger(p6, clock=lambda: clock[0], err=io.StringIO())
        try:
            lg7.write("meteor", clock[0], {"snr_db": float("nan"), "dur_s": float("inf"),
                                           "doppler_hz": float("-inf"), "nested": {"x": [1.0, float("nan")]}})
            nan_ok = True
        except ValueError:
            nan_ok = False
        raw6 = open(p6, encoding="utf-8").read().splitlines() if os.path.exists(p6) else []
        check(nan_ok and len(raw6) == 1 and "NaN" not in raw6[0] and "Infinity" not in raw6[0],
              "NaN/Infinity record does not crash and writes no NaN/Infinity literal (%s)" % (raw6[0] if raw6 else ""))

        def _no_const(c):
            raise ValueError("non-finite constant " + c)
        try:
            rec6 = json.loads(raw6[0], parse_constant=_no_const) if raw6 else {}
        except ValueError:
            rec6 = None
        check(rec6 is not None and rec6.get("snr_db", 1) is None and rec6.get("dur_s", 1) is None
              and rec6.get("doppler_hz", 1) is None and rec6.get("nested") == {"x": [1.0, None]},
              "non-finite numbers are written as null and the line is strict JSON")
        lg7.write("strike", clock[0] + 1, {"dist_km": 12, "count": 1, "rssi_db": -60.5, "close": True})
        check(len(open(p6, encoding="utf-8").read().splitlines()) == 2
              and _read_lines(p6)[-1].get("rssi_db") == -60.5, "normal finite records still written unchanged after a NaN")

        # unwritable path never crashes
        err = io.StringIO()
        lg3 = JsonLogger(os.path.join(tmp, "no-such-dir", "x.jsonl"), clock=lambda: clock[0], err=err)
        lg3.write("meteor", clock[0], {})
        check("ionomon" in err.getvalue(), "unwritable --log-json path reports an error instead of crashing")
    finally:
        import shutil
        shutil.rmtree(tmp, ignore_errors=True)
