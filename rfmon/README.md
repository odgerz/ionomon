# rfmon

Original C11 version of ionomon (legacy reference). The maintained version is the Python ionomon in the repo root.

Monochrome green-on-black Linux terminal telemetry and event console, meant to sit beside the `glfall` OpenGL waterfall windows. It shows VLF beacon / SID status, Ecowitt WH57 lightning, and meteor-scatter pings, plus a scrolling event log.

Pure C11 and POSIX: `termios`, `ioctl(TIOCGWINSZ)`, `poll()`, and raw ANSI escapes. No ncurses and no libraries beyond libm.

## Build

```
make            # release build, 0 warnings with -Wall -Wextra -Wpedantic -Wshadow -Wconversion
make test       # built-in --self-test
make sanitize   # ASan + UBSan build and self-test
make dist       # ../rfmon-src.tar.gz (no binary, no *.o)
make clean
```

## Run

```
./rfmon --sim                          # live story: quiet, meteors, sferics, lightning approach, daytime SID
./rfmon --sim-state quiet|lightning|sid|both
./rfmon --dump-frame --plain --sim-state sid
./rfmon --wh57-json /path/rtl433.jsonl  # tail rtl_433 -F json (file or FIFO)
rtl_433 -f 915M -F json | ./rfmon --wh57-json -
./rfmon --wh57-state ~/rfmon/wh57_state.json
./rfmon --events /path/events.jsonl
./rfmon --swpc                         # also poll NOAA SWPC Kp + GOES X-ray every 5 min
```

Options: `--from-start`, `--ascii`, `--size COLSxROWS` (dump only), `--lat`, `--lon` (default Milwaukie OR 45.44, -122.63), `--alert-km` (default 25), `--meteor-mhz` (default 60.309), `--self-test`, `--help`.

In `--sim` (or `--sim-state`) mode: `1` injects a close 12 km WH57 strike (inverted lightning banner), `2` injects a confirmed daytime SID with GOES M2.4 (inverted SID banner; if the real sky is dark the daylight gate is bypassed for this explicit test injection), `3` injects a 2.6 s overdense meteor ping (inverted log line). Press `c` to acknowledge an alert before previewing the next state on its own.

Keys: `f` filter (ALL, ALERTS, VLF, 433, MET), `a` bell, `u` UTC/PT timestamps, `v` verbose (dim WH57 heartbeats), `c` acknowledge alerts, `q` quit. When stdin is a data pipe, keys are read from `/dev/tty`. rfmon never changes stdin file flags.

## Display

- Line 1: status bar. Quiet shows UTC, PT, Kp, and source health. An active close strike or SID turns the bar reverse-video. If both are active, lightning owns the bar and a compact SID tag is appended.
- Lines 3-7: three columns, VLF (96k), LIGHTNING (WH57), METEOR, each with a 12-bucket 6-hour sparkline.
- Below that: event log, newest first.
- Last line: key bar. The layout fits 72x24 and 80x24 and scales wider.

Attributes are monochrome only: reverse (`ESC[7m`) for the alert bar, close strikes (<= alert radius), SID onset, and overdense pings of 2.0 s or longer; bold (`ESC[1m`) for meteor pings, distant strikes (26-40 km), sferic bursts, and transmitter-off notices; dim (`ESC[2m`) for WH57 heartbeats. No color SGR codes are emitted, and the self-test checks this.

## Event JSONL (`--events`)

```
{"type":"vlf","beacon":"NLK","snr_db":28.4}
{"type":"vlf","sferics_per_min":34,"peak_khz":7.8}
{"type":"met","snr_db":18.2,"dur_s":0.9,"doppler_hz":-42}
{"type":"met","power_db":-31.2}
{"type":"swpc","kp":2.3,"goes_class":"M2.4"}
{"type":"wh57","strike_count":4,"strike_distance":12,"battery_ok":1,"rssi":-61}
{"type":"sys","msg":"pipeline online"}
```

An optional `time` field may be epoch seconds, local `YYYY-MM-DD HH:MM:SS`, or ISO time with `Z` or an offset. rtl_433 WH57 lines without a `type` are accepted too.

## Detection rules

- Solar elevation uses the NOAA solar-position algorithm at the observer location. SID alerts require the sun above the horizon; night jumps are logged as ignored.
- Each beacon (NLK 24.8k, NPM 21.4k, NML 25.2k) is compared with the median of its previous 15 minutes. Trend is up at +1.0 dB or more, down at -1.0 dB or less.
- A drop of 15 dB or more on one station is treated as transmitter off, not a SID.
- A SID alert fires in daylight when two or more beacons shift by at least 2.0 dB within 5 minutes, or when one skywave beacon (NPM or NML) moves by at least 2.5 dB (rise or dip, compared by magnitude) and the GOES class is C5 or stronger within 30 minutes.
- A SID alert clears after every beacon stays within 1.0 dB of baseline for 5 minutes, after 45 minutes, or on `c`.
- A sferic burst is logged in bold when the rate is at least 30 per minute and at least 2.5 times its 30-minute median.
- WH57: a strike is counted only when `strike_count` increases. The first report and a counter reset only resync. Distances outside 1-40 km (including 0, 63, 255) are ignored. A strike within the alert radius raises the reverse-video bar for 15 minutes, and each new close strike restarts that timer.
- Meteors: pings shorter than 0.15 s or weaker than 8 dB are rejected. Under 0.8 s is underdense (bold), 0.8-1.99 s is overdense (bold), and 2.0 s or longer is overdense and reverse-video. Raw `power_db` samples are tracked against a rolling median floor.

## Space weather (`--swpc`)

With `--swpc`, a background thread fetches the NOAA SWPC planetary K-index and GOES primary X-ray 6-hour JSON every 5 minutes using `curl -fsS --max-time 5` (no shell). The 1 Hz UI never waits on the network. The latest Kp is shown in the status bar. The latest 0.1-0.8 nm X-ray flux is converted to a flare class: >= 1e-4 X, >= 1e-5 M, >= 1e-6 C, >= 1e-7 B, otherwise A, formatted like `M2.4`, `C5.0`, `X1.2`. Both the current object-array Kp feed and the legacy row feed are accepted. If SWPC is unreachable or returns bad JSON, the last good values are kept (or `Kp --` if none yet) and one `SWPC offline` line is logged; polling resumes on the next cycle. `RFMON_SWPC_KP_URL` and `RFMON_SWPC_XRAY_URL` override the endpoints for testing.
