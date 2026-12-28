# ionomon

Monochrome green-on-black Linux terminal telemetry and event console, meant to sit beside the `glfall` OpenGL waterfall windows. It shows VLF beacon / SID status, Ecowitt WH57 lightning, and meteor-scatter pings, plus a scrolling event log.

![Quiet state at 80x24: status bar, VLF, lightning and meteor panels, event log](screenshots/ionomon-quiet.png)

*Quiet state (80x24): status bar with UTC, PT, Kp and source health, the VLF, lightning and meteor panels with 6-hour sparklines, and the event log.*

![Close lightning strike alert at 80x24](screenshots/ionomon-lightning.png)

*Close lightning alert (80x24): reverse-video lightning banner for a 12 km WH57 strike, with sferic burst and strike lines in the event log.*

![Daytime SID alert at 80x24](screenshots/ionomon-sid.png)

*Daytime SID alert (80x24): reverse-video SID banner for an NPM 21.4 kHz rise with GOES M2.4, and rising beacon trends.*

![Lightning and SID alerts together at 80x24](screenshots/ionomon-both.png)

*Lightning and SID alerts together (80x24): lightning owns the banner and a compact SID tag is appended.*

ionomon is the Python port of the C11 `rfmon` console. It behaves the same way and takes the same flags, but it is plain Python 3 so it is easy to edit. It uses only the standard library plus `curses`, with nothing to install from pip, and no Docker, Snap or Flatpak. It runs on bare-metal Ubuntu / Xubuntu with the system `python3` (3.8 or newer).

## Files

```
ionomon        launcher (./ionomon ...)
app.py         command line, curses console, main loop
physics.py     solar elevation, VLF baselines + SID detection, WH57, meteors, sferics, sparklines
ingest.py      JSON line parsing, timestamps, file/FIFO/stdin tailing, snapshot polling
sim.py         demo states (--sim-state) and the live --sim story, keys 1/2/3
swpc.py        NOAA SWPC Kp + GOES X-ray parsers and the background --swpc poller
ui.py          frame layout (status bar, 3 panels, event log, key bar)
jsonlog.py     --log-json event log with daily rotation and a size cap
selftest.py    built-in tests for --self-test
```

## Run

If the launcher is not executable after a clone or unpack, run `chmod +x ionomon` first, or start it with `python3 ionomon`.

```
./ionomon --sim                          # live story: quiet, meteors, sferics, lightning approach, daytime SID
./ionomon --sim-state quiet|lightning|sid|both
./ionomon --dump-frame --plain --sim-state sid
./ionomon --wh57-json /path/rtl433.jsonl  # tail rtl_433 -F json (file or FIFO)
rtl_433 -f 915M -F json | ./ionomon --wh57-json -
./ionomon --wh57-state ~/ionomon/wh57_state.json
./ionomon --events /path/events.jsonl
./ionomon --swpc                         # also poll NOAA SWPC Kp + GOES X-ray every 5 min
./ionomon --log-json ~/ionomon/events.jsonl   # confirmed events as JSON lines
./ionomon --self-test
```

Options: `--from-start`, `--ascii`, `--size COLSxROWS` (dump only), `--lat`, `--lon` (default Milwaukie OR 45.44, -122.63), `--alert-km` (default 25), `--meteor-mhz` (default 60.309), `--log-json <path>`, `--self-test`, `--help`, `--version`.

In `--sim` (or `--sim-state`) mode: `1` injects a close 12 km WH57 strike (inverted lightning banner), `2` injects a confirmed daytime SID with GOES M2.4 (inverted SID banner; if the real sky is dark the daylight gate is bypassed for this explicit test injection), `3` injects a 2.6 s overdense meteor ping (inverted log line). Press `c` to acknowledge an alert before previewing the next state on its own.

Keys: `f` filter (ALL, ALERTS, VLF, 433, MET), `a` bell, `u` UTC/PT timestamps, `v` verbose (dim WH57 heartbeats), `c` acknowledge alerts, `q` quit. When stdin is a data pipe, keys are read from `/dev/tty`.

## Display

- Line 1: status bar. Quiet shows UTC, PT, Kp, and source health. An active close strike or SID turns the bar reverse-video. If both are active, lightning owns the bar and a compact SID tag is appended.
- Lines 3-7: three columns, VLF (96k), LIGHTNING (WH57), METEOR, each with a 12-bucket 6-hour sparkline.
- Below that: event log, newest first.
- Last line: key bar. The layout fits 72x24 and 80x24 and scales wider.

Attributes are monochrome only: reverse for the alert bar, close strikes (<= alert radius), SID onset, and overdense pings of 2.0 s or longer; bold for meteor pings, distant strikes (26-40 km), sferic bursts, and transmitter-off notices; dim for WH57 heartbeats. The screen redraws once per second, or right away after a key or new data, and the loop sleeps in between, so CPU use stays well under a few percent of one core.

## Event JSONL input (`--events`)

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
- While a SID is active the beacon baselines are frozen at their pre-flare level, and elevated flare samples are not stored in the baseline history. When the SID clears, flare-era samples are purged, so the recovered quiet signal never reads as a phantom negative SID.
- A SID alert clears after every beacon stays within 1.0 dB of baseline for 5 minutes, after 45 minutes, or on `c`.
- A sferic burst is logged in bold when the rate is at least 30 per minute and at least 2.5 times its 30-minute median.
- WH57: a strike is counted only when `strike_count` increases. The first report and a counter reset only resync. Distances outside 1-40 km (including 0, 63, 255) are ignored. A strike within the alert radius raises the reverse-video bar for 15 minutes, and each new close strike restarts that timer.
- Meteors: pings shorter than 0.15 s or weaker than 8 dB are rejected. Under 0.8 s is underdense (bold), 0.8-1.99 s is overdense (bold), and 2.0 s or longer is overdense and reverse-video. Raw `power_db` samples are tracked against a rolling median floor.

Supported VLF beacons are NLK (24.8 kHz), NPM (21.4 kHz) and NML (25.2 kHz). Other VLF stations such as NWC (19.8 kHz) and NAA (24.0 kHz) are not handled yet; lines naming them are ignored.

## Space weather (`--swpc`)

With `--swpc`, a background thread fetches the NOAA SWPC planetary K-index and GOES primary X-ray 6-hour JSON every 5 minutes using `curl -fsS --max-time 5` (no shell). The UI never waits on the network. The latest Kp is shown in the status bar. The latest 0.1-0.8 nm X-ray flux is converted to a flare class: >= 1e-4 X, >= 1e-5 M, >= 1e-6 C, >= 1e-7 B, otherwise A, formatted like `M2.4`, `C5.0`, `X1.2`. Both the current object-array Kp feed and the legacy row feed are accepted. If SWPC is unreachable or returns bad JSON, the last good values are kept (or `Kp --` if none yet) and one `SWPC offline` line is logged; polling resumes on the next cycle. `IONOMON_SWPC_KP_URL` and `IONOMON_SWPC_XRAY_URL` override the endpoints for testing.

## Event log output (`--log-json <path>`)

With `--log-json`, every confirmed event is appended as one compact JSON object per line. Dim WH57 heartbeats and "online" lines are skipped, and so are rejected meteor clicks. It is meant to be read by other tools, for example a script that summarizes the last 24 hours from `~/ionomon/events.jsonl`.

`ts` is the event time as UTC ISO-8601 ending in `Z`. Records:

```
{"ts":"2026-12-28T09:58:42Z","type":"meteor","freq_mhz":60.309,"snr_db":18.2,"dur_s":0.9,"doppler_hz":-42,"class":"overdense"}
{"ts":"2026-12-28T10:14:08Z","type":"strike","dist_km":12,"count":4,"rssi_db":-60,"close":true}
{"ts":"2026-12-28T20:10:00Z","type":"sid","state":"onset","beacon":"NPM","khz":21.4,"delta_db":4.6,"peak_db":5.1,"goes":"M2.4"}
{"ts":"2026-12-28T20:31:00Z","type":"sid","state":"end","beacon":"NPM","khz":21.4,"delta_db":4.6,"peak_db":5.1,"goes":"M2.4"}
{"ts":"2026-12-28T10:14:07Z","type":"sferic_burst","rate_min":94,"peak_khz":8.2}
```

- `meteor`: `class` is `underdense` or `overdense`. `doppler_hz` is `null` when the ping had no Doppler value (for example pings found from raw `power_db`). `freq_mhz` is the `--meteor-mhz` pilot.
- `strike`: `count` is the WH57 `strike_count`, `close` is true when `dist_km` is within `--alert-km`. `dist_km` is `null` when the sensor reported a sentinel distance (0, 63, 255), and `rssi_db` is `null` if unknown.
- `sid`: `state` is `onset` or `end`. An end is written when the SID auto-clears (recovered or 45 min max) or is acknowledged with `c`. `goes` is `null` if no GOES class is known.
- `sferic_burst`: `peak_khz` is `null` if the sample had no peak.

Rotation keeps the file from growing forever:

- Daily: at UTC midnight the log is renamed to `<path>.YYYY-MM-DD`, named for the UTC day it holds, and a fresh `<path>` is started. If ionomon starts and finds a log left over from an earlier UTC day, it rotates that file first.
- Size cap: if the log would pass 5 MiB, it is rotated right away to `<path>.YYYY-MM-DD.HHMMSS` (UTC).
- Only the newest 7 rotated files are kept, oldest first in chronological order; older ones are deleted. Both limits are constants at the top of `jsonlog.py` (`KEEP_DAYS`, `MAX_BYTES`).

To read the last day, open `<path>` plus the newest rotated file. If the log cannot be written (missing folder, permissions), ionomon prints one error to stderr and keeps running.

## Editing tips

- Thresholds live near the code that uses them in `physics.py`: search for `2.0`, `2.5`, `15.0`, `0.15`, `0.8` or `alert_km`.
- Screen text and column layout are in `ui.py` (`panel`, `top_bar`, key bar at the end of `render`).
- Demo scenes and the `--sim` story are in `sim.py`.
- After any change run `./ionomon --self-test`; it checks the detection rules, the demo frames at 72, 80 and 120 columns, and the `--log-json` output and rotation.
- `./ionomon --dump-frame --plain --sim-state lightning` prints one frame without needing a terminal, which is handy for checking layout.
```
make test     # same as ./ionomon --self-test
make dist     # ../ionomon-src.tar.gz
```

## Original C version (`rfmon/`)

The [`rfmon/`](rfmon/) folder holds the original C11 version of ionomon, kept as a legacy reference. The Python ionomon in the repo root is the maintained version. To build the C version:

```
cd rfmon && make
./rfmon --self-test
```

## License

MIT License. Copyright (c) 2026 Kody Odgers (odgerz). See [LICENSE](LICENSE).
