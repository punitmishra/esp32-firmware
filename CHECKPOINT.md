# RailCommand ESP32 Project Checkpoint

**Date:** 2026-11-30
**Status:** 5-node ESP32-C3 system (3 display + 2 headless LED) — WiFi/OLED/BLE working, house LED drivers, API_HOST points at the Pi (Rust `train-controller` on :5000), node-side HTTP API async (ESPAsyncWebServer), display auto-detected so one firmware runs on display and headless boards

---

## Project Overview

A model railroad control system where 5 ESP32-C3 SuperMini boards (3 display +
2 headless LED) act as scenery zone controllers:
- Nodes 1-3 have an SSD1306 OLED showing live train / schedule / weather / news;
  nodes 4-5 are headless (same firmware — the OLED auto-detect skips rendering)
- Each board drives building LEDs via 2N3904 drivers — 6 channels on non-crossing
  nodes (1/4/5), 5 on crossing nodes (2/3, where GPIO10 is the HC-SR04 echo)
- All five boards speak to a Raspberry Pi running the Rust
  `train-controller` API (see `github.com/punitmishra/pi-railroad-control`)

The Pi is the brain; the ESP32s are the scenery edge.

---

## Current state

### Nodes

| Node | IP | Device name | Zone | Role |
|------|----|--|---|---|
| Node-1 | 192.168.0.251 | RailCmd-Node-1 | Downtown / Station | Station hall, Platform lamp, Ticket booth, Clock tower, Cafe window, Billboard |
| Node-2 | 192.168.0.252 | RailCmd-Node-2 | Upper Level / Construction | Fire-station bay, Site floodlight, Crane warning, Site office, Emergency beacon, Barricade LED |
| Node-3 | 192.168.0.253 | RailCmd-Node-3 | Lower Level / Mansion | Mansion porch, Mansion window, Police station, Police beacon, Coffee-shop sign, Garden lamp |
| Node-4 | 192.168.0.254 | RailCmd-Node-4 | _TBD (headless LED)_ | 6 LED channels; zone/buildings to be defined on the Pi |
| Node-5 | 192.168.0.249 | RailCmd-Node-5 | _TBD (headless LED)_ | 6 LED channels; .249 (not .255 — that's the /24 broadcast); zone/buildings TBD on the Pi |

Nodes 1-3 are the display nodes; 4-5 are headless LED-only scenery nodes (run
the same firmware — the OLED auto-detect skips rendering). The Pi
`train-controller` still only knows nodes 1-3; adding 4-5 to its registry/zones
is a separate change in another session.

### Board inventory (physical → node), as of 2026-11-30

| ESP32-C3 MAC        | Flashed as | IP    | Display | Status |
|---------------------|-----------|-------|---------|--------|
| 1c:db:d4:c4:ca:e0   | node1     | .251  | yes (working) | online ✅ |
| 1c:db:d4:c6:f6:10   | node2     | .252  | yes (working) | online ✅ |
| 1c:db:d4:c5:ec:a8   | node3     | .253  | yes (working) | online ✅ |
| 1c:db:d4:c6:da:74   | node4     | .254  | OLED attached but **I2C bus faulted/intermittent** → runs headless | online ✅ |
| cc:8d:a2:bf:f5:34   | node5     | .249  | none    | online ✅ (reflashed; .249 because .255 is the /24 broadcast) |

**Resolved — display boot speed:** the panel now runs on **hardware I2C**
(`Wire` @400 kHz), which fixed the old ~21s software-I2C boot stall (the bit-banged
`sendBuffer()` ran ~0.5s/call). All three display nodes — including node1,
reflashed 2026-11-30 — now boot in ~5s.

### What's working
- 5 ESP32-C3 nodes with static IPs (3 display + 2 headless LED)
- WiFi (AP+STA), BLE config, 7 display screens, animated boot
- WebSocket server on each ESP32 (port 81, `/ws`) — Pi connects as client
- HTTP server on each (port 80), **async** (ESPAsyncWebServer) — see endpoints
  below. Runs on the AsyncTCP task, independent of `loop()`, so the blocking
  Pi fetches and display delays no longer starve it.
- HTTP polling fallback for trains/schedule/weather/news every ~10 s
- Status heartbeat (POST `/api/esp32/status`) every 5 s
- House LED driver pins: **6** on non-crossing nodes (1/4/5, GPIO 0/1/3/4/7/10),
  **5** on crossing nodes (2/3, GPIO 0/1/3/4/7 — GPIO10 is the HC-SR04 echo);
  each switches a 2N3904 → LED to light a scenery building

### Hardware setup

> **Full wiring diagram:** [`docs/wiring/railcommand-wiring.html`](docs/wiring/railcommand-wiring.html)
> — per-node GPIO map, the 2N3904 driver / HC-SR04 divider / reed schematics, and per-node
> solder sheets with extension-lead callouts. Open in a browser. This table is the quick-reference.

| Signal | GPIO | Notes |
|--------|------|-------|
| OLED SDA | 5 | Hardware I²C (Wire @400 kHz) to SSD1306 |
| OLED SCL | 6 | |
| Status LED | 8 | On-board (nodes 1/4/5); **GPIO8 = HC-SR04 TRIG on crossing nodes 2/3** |
| BOOT button | 9 | Short press = cycle screen (no long-press / WiFi-reset in firmware) |
| House LED 0 | 0 | 2N3904 low-side driver → scenery LED |
| House LED 1 | 1 | ditto |
| House LED 2 | 3 | |
| House LED 3 | 4 | |
| House LED 4 | 7 | |
| House LED 5 | 10 | nodes 1/4/5 only; **GPIO10 = HC-SR04 echo on crossing nodes 2/3** |

Each driver: GPIO → 1 kΩ → 2N3904 base; LED anode → 220 Ω → node 3V3 pin;
LED cathode → 2N3904 collector; emitter → GND. GPIO HIGH turns the LED on.
All driver emitters bus to the node GND, which **must** tie back to the
main system ground (Pi Pin 34 / 12 V−) or the "off" state will glow.

Each node pulls ~110 mA @ 5 V with all LEDs on — well under a USB-C
charger's budget.

### Display — SSD1306 128×64 (72×40 visible)
- Visible area offset: X=30, Y=12
- Content must stay within X:30-102, Y:12-52
- Center X = 66

---

## API

### Node-side HTTP (each node, port 80)

| Route | Method | Purpose |
|-------|--------|---------|
| `/` | GET | Config landing page |
| `/save` | POST | Save WiFi credentials, reboots |
| `/api/status` | GET | Device info + LED state array |
| `/api/trains` | GET | Last-fetched train data (cached) |
| `/api/led` | GET | Returns `{"leds":[bool;led_count]}` (6 on nodes 1/4/5, 5 on 2/3) |
| `/api/led/<n>/<on\|off>` | POST | Drive one LED (n 0–5 on 1/4/5, 0–4 on 2/3; owned crossing/signal channels → 409) |
| `/reboot` | GET | Reboot this node |

### Node-side WebSocket (port 81, `/ws`)

Server endpoint; the Pi connects as the client. Messages are JSON with a
top-level `type` field (a message with no `type` is dropped):
- `train_update`, `weather_update`, `news_update`, `schedule_update` —
  push a slice of state to this node without a round-trip HTTP fetch
- `command` — with `cmd: "screen"` (plus `screen` 0–6) to jump to a screen,
  or `cmd: "reboot"` to reboot the node

### Pi API endpoints the firmware uses

Running on the Pi at `http://192.168.0.165:5000` (change `API_HOST` in
`src/main.cpp` if the Pi's IP moves — put a DHCP reservation on the
router). Each is exposed by the Rust `train-controller`:

| Pi route | Method | Firmware consumer |
|---|---|---|
| `/api/esp32/status` | POST | heartbeat ingest |
| `/api/trains` | GET | `fetchTrainsHTTP()` |
| `/api/schedule` | GET | `fetchScheduleHTTP()` |
| `/api/weather` | GET | `fetchWeatherHTTP()` |
| `/api/news` | GET | `fetchNewsHTTP()` |

The Pi also pushes commands *to* each node:
| Pi → node | Purpose |
|---|---|
| `POST http://<node-ip>/api/led/<n>/<on\|off>` | drive one building LED |

---

## Build & flash

```bash
# Build and flash each node (USB cable)
cd esp32-firmware
pio run -t upload -e node1   # Node-1 .251 (display)
pio run -t upload -e node2   # Node-2 .252 (display)
pio run -t upload -e node3   # Node-3 .253 (display)
pio run -t upload -e node4   # Node-4 .254 (headless LED)
pio run -t upload -e node5   # Node-5 .249 (headless LED)

# Then OTA (same WiFi, no cable)
pio run -t upload -e node1_ota
```

Serial monitor: `pio device monitor`

> **PlatformIO on this Mac:** the system `python3` is 3.11+ and had no
> `platformio` module, so the CLI lives in a dedicated venv at
> `~/.pio-venv`. Call it as `~/.pio-venv/bin/pio ...` (or `source
> ~/.pio-venv/bin/activate` first). Recreate with:
> `python3.11 -m venv ~/.pio-venv && ~/.pio-venv/bin/pip install platformio`.
> It reuses the cached toolchains in `~/.platformio/packages`.
>
> `pio device monitor` needs a real TTY; to script a serial read, use
> pyserial directly (bundled in the venv) against `/dev/cu.usbmodem*`.

### First-boot WiFi config
1. Connect to the AP `RailCmd-Node-X` (password `12345678`)
2. Open `http://192.168.4.1`
3. Enter SSID + password, save → node reboots with its static IP

---

## Changelog since last checkpoint

- **2026-11-30** — **2f hero font** (RailCommand v2 display — the final v2 polish item).
  One big `u8g2_font_logisoso16_tn` numeral on the three number screens: **Weather**
  temperature (degree ring via `drawCircle` + small `C`), **Trains** the lead train's
  speed + `%` (heroes one value, so the 2nd-train line is dropped — the `Trains (N)`
  header still shows the count), **Stats** uptime as `H:MM` (title `System`→`Uptime`;
  memory% + seconds demoted to the small bottom line). Each screen is now one top title
  (`Y+7`), the hero numeral (baseline `Y+32`), and one small bottom line (`Y+40`), all
  inside the 72×40 window. Builds clean on all 5 (`node1`–`node5`); flash **88.2%**
  (~230 KB app free — the hero font fit without trouble). **Panel-verify pending the next
  display-node flash** — committed on the strength of the already-approved Weather-hero
  look plus the clean build; the node1 HW-I²C reflash (still the last step) will show all
  of v2 including 2f. **v2 is now feature-complete.**
- **2026-11-30** — **"Elite" cleanup pass** (`/simplify`, 4-angle review), behavior-preserving.
  Dedup the crossing/signal status JSON → `addCrossingState()` and the `city_*` weather parse
  → `applyCityWeather()` (one source of truth across heartbeat + `/api/status` + WS/HTTP).
  Added a `statusLed*()` seam for the GPIO8 dual-role (status LED on display nodes vs HC-SR04
  TRIG on crossing nodes), replacing the scattered inconsistent `#if` guards. `/api/led` now
  drives via `setChannel()` (same pin+state helper as the crossing). Deleted dead code
  (`drawAnimatedTrain`/`drawSpeedBar`/`drawScrollingText` + orphaned loco/smoke icons,
  `TOTAL_SCREENS`, `crossingScreenEnabled`). Cached `WiFi.RSSI()` (~1 Hz vs ~20×/s).
  −45 lines, flash −88…−442 B, all 5 build. (~231 KB app flash still free.)
- **2026-11-30** — v2 display **Phase 2 (polish) + Phase 3 (new screens)** + **heartbeat**,
  merged (visually verified on node2). Heartbeat: `POST /api/esp32/status` now carries
  `crossing`/`signal` so the Pi can drop its 1 s poll. Phase 2: fixed the bottom-row clip on
  all screens (new layout constants), `drawCentered`/ellipsis via `getStrWidth`, a top-corner
  status strip (WiFi/WS/BLE), render `weather.location`, rotate `schedule[]`, icon dedup.
  Phase 3: a screen **registry** (indices 0–6 frozen for the Pi; extra screens cycle only when
  `enabled()`), a **Crossing screen** (node2/3: flashing TRAIN IN SECTION + distance bar + node3
  R/G), and a **rail-city weather** screen (display-only — shown only when the Pi sends `city_*`).
  All 5 build, flash 88.1%. **Deferred: 2f hero font** (near the flash ceiling; needs a panel
  session). node3 reflashed; **node1 pending** (its HW-I²C reflash + this, together, is the last step).
- **2026-11-30** — v2 display **Phase 1** + **HC-SR04 pin fix** (crossing hardware
  validated end-to-end). Phase 1: the boot animation, WiFi connect, and screen
  transitions now **service the crossing while they block** (`busyWait()` ticks
  `updateCrossing()` on crossing nodes instead of a dead `delay()`), closing the
  ~21–31 s startup dead-zone; boot title `v1.0`→`v2`. HC-SR04 moved off the UART0
  pins (GPIO20/21 can't be plain GPIO on this board) to **TRIG=GPIO8, ECHO=GPIO10**;
  verified on node2 (distance reads, crossing triggers; readings <2 cm rejected as
  trig/echo crosstalk). **Crossing nodes (node2/3) now have 5 LED channels**
  (`HOUSE_PINS = {0,1,3,4,7}`; GPIO10 is the echo), and the **GPIO8 status LED is
  gone** on them — `/api/status` `led_count: 5`, `/api/led` valid indices 0–4.
  node1/4/5 unchanged (6 channels, status LED intact). node3's HC-SR04 still needs
  rewiring to 8/10. **Pi-contract change** — see `docs/handoff/2026-11-30-firmware-reply-to-pi.md`.
- **2026-11-30** — Fixed node5 static IP: it was `.255`, the /24 **broadcast** address, so
  node5 was unreachable (the `250 + NODE_ID` scheme breaks at node5). Now **`.249`**.
  Updated `main.cpp`, `platformio.ini` (`node5` + `node5_ota`), and docs; node5 reflashed
  and confirmed online at `192.168.0.249`.
- **2026-11-30** — **Autonomous railroad crossings on node2 & node3**
  (branch `feat/autonomous-crossing`). Each detects its own train locally — reed
  on **GPIO2** (`INPUT_PULLUP`, active-low) OR HC-SR04 on **GPIO20 (trig) / GPIO21
  (echo, via 1 kΩ/2 kΩ divider, 5 V supply)**, `<10 cm` = occupied — and runs a
  non-blocking flashing-red sequence (`updateCrossing()` in `loop()`): alternate
  every 300 ms while occupied, stop ~3 s after clear. Works with the Pi/WiFi down.
  node3 also drives a **red/green signal mast** (RED while a train's in section).
  LED channels per node (crossing nodes have 5 total, ch0–4): node2 = ch0/1 crossing +
  ch2–4 site lights (3, on GPIO3/4/7); node3 = ch0/1 crossing + ch2 signal-RED (GPIO3) +
  ch3 signal-GREEN (GPIO4) + ch4 house light (1, on GPIO7).
  Crossing/signal channels are **owned** — `POST /api/led` to them returns **409**;
  `GET /api/status` reports a `crossing` (and node3 `signal`) object. All compile-time
  per `NODE_ID`; nodes 1/4/5 unchanged. Spec/plan under `docs/superpowers/`.
  **Hardware acceptance pending sensor wiring. Pi-session follow-ups:** drop
  `distances.add("crossing1",25,8)`, stop the CPX crossing-flash for these zones,
  keep Servo 1 (gate).
- **2026-11-30** — Reorganized the physical boards to their final node identities
  (reflashed over USB; each kept its stored WiFi creds so it came up directly at
  the new static IP). 3 good-display boards → node1/2/3, the faulted-display board
  → node4 (headless), and the no-display board → node5 (**reflash still pending**).
  See the board inventory table above for MAC↔node mapping. Confirmed display works
  on node1/2/3; boot is slow (~21s, software-I2C — see Known issue).
- **2026-11-30** — Expanded to 5 nodes. Added `node4`/`node5` build envs (+ `_ota`)
  and the `NODE_ID == 4/5` mapping in `main.cpp` (Node-4 → .254, Node-5 → .249;
  static IP = 192.168.0.(250 + NODE_ID)). Nodes 4-5 are headless LED-only scenery
  nodes running the same firmware. The Pi `train-controller` still only knows
  nodes 1-3 — adding 4-5 to its registry/zones is a separate change in another
  session. Also removed dead vestigial files from an old BMP280/Adafruit design
  (`include/config.h`, `include/api_module.h`, `include/display_module.h`,
  `test/hardware_test.cpp`) — all unreferenced and untracked (`include/`+`test/`
  are gitignored), and `config.h` in particular contradicted the real pin/IP/node
  config.
- **2026-11-30** — Hardened the OLED probe against a faulted I2C bus. One board
  has a marginal/intermittent OLED connection whose bus ACKs at *every* address
  (full 0x01–0x7E scan), which fooled the single-0x3C probe into "display present"
  and brought back the ~21s boot stall. Probe now requires 0x3C to ACK **and** two
  unused addresses (0x10, 0x55) to NACK; a stuck/faulted bus fails that and the
  board runs headless (boots in ~4s, no stall). Ruled out via on-board diagnostics:
  not an SDA→GND short (lines idle high), not an SDA↔SCL bridge (lines independent)
  — a marginal SDA/GND joint or failing module. The display works once the hardware
  bus fault is repaired; no firmware change needed then (auto-detect handles it).
- **2026-11-29** — Headless display support. `setupOLED()` now probes for the
  SSD1306 (one-shot hardware-I2C ACK check of `0x3C`, then releases Wire so the
  software-I2C driver takes over) and sets a global `displayPresent`. When no
  panel is found, the boot animation, `updateDisplay()`, `drawTransition()`, and
  the WiFi-connect UI are all skipped. Fixes a ~21s boot stall on display-less
  boards: the boot animation's 42 `sendBuffer()` calls over software I2C each
  blocked ~0.5s waiting for an ACK that never came (bisected via boot-timing
  Serial prints — the whole gap was before WiFi init). One firmware now runs
  clean on both the OLED boards and the bare/display-less ESP32-C3s. Verified on
  a display-less board flashed as node2: boot to `=== Ready ===` in ~1.5s (was
  ~24s), joins WiFi, pulls train data, and registers `online` on the Pi.
- **2026-11-25** — Ported the node-side HTTP API (port 80) from the synchronous
  `WebServer` to async `AsyncWebServer` (ESPAsyncWebServer, already used for the
  port-81 WebSocket). Fixes the inbound server wedging: the old sync server was
  serviced only by `server.handleClient()` in `loop()`, and the blocking
  `fetchAllDataHTTP()` GETs + display `delay()`s starved it, so `/api/status`,
  `/api/led`, etc. timed out. The async server runs on the AsyncTCP task and is
  unaffected. Handlers converted to `AsyncWebServerRequest*`; `/save` reads POST
  params via `request->getParam("ssid", true)`; `/save` + `/reboot` now defer
  `ESP.restart()` to `loop()` (via `pendingRestart`) so the HTTP response flushes
  first; and the `/api/led` GET handler guards `request->url() != "/api/led"`
  because AsyncWebServer prefix-matches (otherwise GET on a drive path would read
  the state array instead of returning 405). Verified: 40/40 burst + 18/18
  sustained requests, no timeouts; flash 88.3% → 87.2%.
- **2026-11-25** — Added house LED drivers. `HOUSE_PINS[6]` on GPIO 0/1/3/4/7/10 initialised LOW in `setup()`. New routes `GET /api/led` and `POST /api/led/<n>/<on|off>` via `server.onNotFound` as a path-param router. `/api/status` now includes `led_count` + `leds` array for the Pi to audit. API_HOST updated from `192.168.0.177` (old Flask stub) to `192.168.0.165` (Pi running the Rust train-controller).

---

## Verification (post-flash)

```bash
# Node online check
for n in 251 252 253; do curl -s http://192.168.0.$n/api/status | python3 -m json.tool | head -12; echo "---"; done

# Drive LED 0 on Node-1 (Station hall) directly
curl -X POST http://192.168.0.251/api/led/0/on
curl -X POST http://192.168.0.251/api/led/0/off

# Drive via the Pi (what the dashboard does)
curl -X POST http://192.168.0.165:5000/api/houses/1/0/on
curl -X POST http://192.168.0.165:5000/api/houses/scene/evening

# Heartbeats arriving at the Pi?
curl http://192.168.0.165:5000/api/nodes | python3 -m json.tool
# → each node's online=true within 15 s of booting
```

---

## Troubleshooting

### Node not joining WiFi
- Reconfigure WiFi via BLE or the node's AP config page (see "First-boot WiFi config" above). The firmware has **no** BOOT long-press reset — BOOT only cycles the screen.
- Serial monitor during boot shows the connection attempt

### Can't reach Pi API
- Confirm `API_HOST` in `src/main.cpp` matches `hostname -I` on the Pi
- `curl -v http://<pi-ip>:5000/api/status` from your laptop — if it
  returns JSON, the Pi API is up and the node just needs to re-fetch

### Node pings but HTTP API times out
- This was the pre-async failure mode: the port-80 server was the
  synchronous `WebServer`, pumped only by `server.handleClient()` in
  `loop()`, and the blocking Pi fetches + display delays starved it so
  requests wedged. Fixed by the async port (2026-11-25). If it ever
  recurs, confirm nothing new in `loop()` blocks for seconds and that the
  HTTP handlers are async (`AsyncWebServerRequest*`, `request->send`).
- Remember: async handlers run on the AsyncTCP task and **must not block**
  (no `delay()`, no synchronous `http.GET()`). `/save` and `/reboot` defer
  `ESP.restart()` to `loop()` for exactly this reason.

### Build errors
- `pio pkg update` to refresh libraries
- Clean build: `pio run -t clean && pio run`
- The HTTP + WebSocket servers both use ESPAsyncWebServer/AsyncTCP (git
  deps in `platformio.ini`); if they fail to fetch, check network / rerun
  `pio pkg update`

### LED stuck on at boot
- GPIO 0/2/3 are strap pins on ESP32-C3. GPIO 0 and 3 may glow for ~50
  ms during reset — expected, ignore.
- If the LED stays on permanently, double-check your 2N3904 collector
  is on the LED cathode, not the anode.

---

## Related repos

- **Pi controller:** github.com/punitmishra/pi-railroad-control (Rust
  actix-web API, CPX firmware, SVG wiring diagrams, CHECKS.md)
- **This repo:** github.com/punitmishra/esp32-firmware (PlatformIO,
  Arduino framework, ESP32-C3)
