# Raspberry Pi Handoff — ESP32 Crossing / Lighting Offload

**Date:** 2026-11-30 · **Target repo:** `pi-railroad-control` · **Repo root:** `/Users/punitmishra/Documents/Archives/Railroad-Arcade/pi-railroad-control`
*(All paths below are relative to that root unless they start with `/Users/.../esp32-firmware`, which is the separate firmware repo and out of this handoff's scope.)*

## Overview

The ESP32 firmware (`feat/autonomous-crossing`) now moves train detection, crossing logic, the signal mast, and layout lighting off the Pi/CPX and onto networked ESP32 nodes. This handoff is the Pi-side work to match that offload. The target three-tier division of labor:

| Tier | Owns |
|---|---|
| **CPX** (slimmed) | sounds + gate servo(s) + motors *(motors is aspirational — see Open Q1)* |
| **ESP32 nodes** | lighting + autonomous crossings + signal mast + info display (+ later, temperature) |
| **Raspberry Pi** | the brain — orchestration + its own OLED |

The work splits into **pure removals** (Detection, CPX slim — low risk, delete only) and **net-new build** (node registry + Pi↔node protocol + lighting fan-out — the Pi today has *no* concept of a node and *no* outbound HTTP client at all). Temperature is a mix (one bug fix + new endpoints).

## ⚠️ Read this first — two blockers and a provenance warning

1. **This clone is NOT a git repo** (`git rev-parse` fails — plain snapshot). Its routes don't match the firmware's actual calls (firmware hits `/api/trains` & `/api/schedule`; this clone exposes `/api/tracks` & `/api/schedules`; `CHECKPOINT.md`'s `/api/houses` & `/api/nodes` exist in **neither** server). **The deployed Pi is likely newer than this clone — verify the live Pi source and its real upstream/branch before writing any code or opening a PR.**
2. **Two parallel servers carry an identical contract.** Rust `api/src/` (actix-web, `0.0.0.0:5000`, README-"Recommended", run by `scripts/start.sh`, and the host the firmware targets at `192.168.0.165:5000`) **vs** Python `python/api_server.py` (Flask, run by `scripts/start_python.sh`, the only one with the OLED + `/api/weather`). **Decide which is authoritative (Open Q2).** If both stay in service, removals must be done in lockstep or the Python path re-introduces what you cut, and net-new features must be built twice.
3. **Two decisions gate large parts of the work: motors ownership (Open Q1) and which server (Open Q2).** Resolve them before touching the docs or building the protocol.

---

## What the ESP32 side already provides (the contract)

Reference only — so you know what the Pi must consume/avoid. Served by each node's own HTTP API in the `esp32-firmware` repo.

| Capability | Shape / behavior |
|---|---|
| `GET /api/status` → `crossing` | `{ occupied: bool, state: u8 (0=idle/1=active/2=clearing), distance_cm: f32, flashing: bool }` on node2 (Construction) & node3 (House) |
| `GET /api/status` → `signal` | `{ red: bool }` — node3 only (RED while section occupied, GREEN otherwise) |
| Autonomous crossing | node2/node3 detect their own train locally (reed on GPIO2 active-low **OR** HC-SR04 GPIO20 trig / GPIO21 echo via 1k/2k divider, `<10cm` = occupied) and run the flashing-red crossing **independent of the Pi/WiFi** |
| `POST /api/led/<n>/<on\|off>` | drives a lighting channel; returns **HTTP 409** on a crossing/signal-**owned** channel — the Pi must never drive those |
| New scenery nodes | node4 = `192.168.0.254`, node5 = `192.168.0.249` (not .255 — /24 broadcast) — **headless, LED-only** (mansion scenery lights + 2 overpass red/green signals, channel assignment TBD) |
| Gate | **stays on the CPX** (CRICKIT Servo 1) — nodes do **not** drive the gate |

Note the node's `<10cm = occupied` threshold matches the Pi's existing `blocked = dist < 10.0` in `routes.rs`.

---

## Changes by area

### 1. Detection — remove the Pi's crossing HC-SR04 (`crossing1`)

**Current state:** The Pi senses the crossing with one HC-SR04 named `crossing1` on its own GPIO, managed by a generic distance subsystem (`api/src/distance.rs`: `DistanceSensor` struct lines 19-28, `new` 31-52, `measure()` 10µs-trigger + 343 m/s math + 2–400cm gate 55-105, `DistanceSensors` manager `add`/`read_all`/`read` 109-147). Registered at **`api/src/main.rs:88`** `distances.add("crossing1", 25, 8)` (TRIG=GPIO25, ECHO=GPIO8; comment line 84). Exposed via `routes.rs` `get_status` (21-30, 46) as `DistanceReading{name, distance_cm, blocked: dist<10.0}`, and dedicated `get_distances`/`get_distance` (384-412) on `/api/distance[/{name}]`. **It is report-only: there is no poll thread, no gate automation — `auto_gate` (`models.rs:33`, hardcoded `false` at `cpx.rs:24`) is never read; the only `spawn` in the codebase is ffmpeg in `camera.rs`.** *(Verified: route scope in `main.rs:120-156` ends at the distance routes; no background task.)*

| Change | Where | Why |
|---|---|---|
| **Remove** the `crossing1` registration (the `distances.add("crossing1", 25, 8)` call + its `if let Err(e)` wrapper) and delete the stale "Sensor 2: Level 2 crossing" comment | `api/src/main.rs:88-90` (+ comment line 84) | node2/node3 now sense locally and run the crossing autonomously; the Pi must not sense it |
| **KEEP** the rest of the distance subsystem — do **not** delete `distance.rs`, the `/api/distance[/{name}]` endpoints, `DistanceReading`, or `SystemStatus.distances` | `distance.rs` (whole), `routes.rs:21-30 & 384-412`, `models.rs:50 & 54-59`, `main.rs:85 & 154-155` | `station1` (GPIO23/24, "Level 1 station approach", `main.rs:85`) is a different sensor, **not** replaced by the nodes; the shared module still serves it |
| **Optional:** drop the vestigial `auto_gate` field or note it dead | `models.rs:33`, `cpx.rs:24` | documents that removing `crossing1` has zero behavioral impact — there is no Pi gate automation to break |

**Freed Pi pins:** `GPIO25` (BCM) / physical pin 22 (TRIG) and `GPIO8` (BCM / CE0) / physical pin 24 (ECHO, was via 1k/2k divider). **Freeing GPIO8 resolves an existing pin conflict** — it is double-booked today as `crossing1` ECHO vs MCP3008 Chip Select / SPI CE0 (`docs/GPIO_PINOUT.md:17 & 94` and `docs/MCP3008_WIRING.md:42` vs `docs/HC_SR04_WIRING.md:73`). `GPIO23/24` stay in use by `station1`.

**Risk:** Minimal — one-line removal of a report-only sensor. The only live risk is removing more than the one line (don't touch `station1` or the shared module).

---

### 2. CPX slim — strip the layout-LED command surface (keep gate/sound/servo/temp)

**Current state:** The CPX CircuitPython firmware (`cpx/code.py`, line-based serial @115200) and the Pi bridge (`api/src/cpx.rs`) both carry an LED command surface that drives the CPX's 10 onboard NeoPixels (not layout signals) **and** a crossing flash. Verified: the reachable crossing flash is the inline `'LX'` branch at **`cpx/code.py:263-270`** (3× fill red/off @0.2s, blocking ~1.2s); the fuller `led_crossing()` at **130-148** and `led_rainbow()`/`'LN'` are **dead code**. The Pi bridge maps `crossing=>LX`, `rainbow=>LN` at **`cpx.rs:200-215`** (verified). **No orchestration auto-fires LX/SX:** `main.rs` starts no background task, `run_sequence` is a stub that only echoes the id (`routes.rs:316-322`), and the `crossing-demo` sequence (`db.rs:80-85`) has only forward/gate/wait steps — LX/SX are reachable **only** via explicit API/dashboard calls.

| Change | Where | Why |
|---|---|---|
| Delete the `'LX'` command branch + dead `led_crossing()` + dead `led_rainbow()` + `'LN'` branch | `cpx/code.py`: 263-270, 130-148, 150-163, 271-273 | layout crossing lights are now autonomous on node2/node3; the CPX must not drive them |
| Remove the rest of the onboard-NeoPixel surface: `set_leds()`, `LED_COLORS`, the whole `'L<letter>'` branch. **Keep only** the dim-green boot/ready pixel (lines 182-183) as a local "alive" indicator | `cpx/code.py`: `LED_COLORS` 110-119, `set_leds()` 121-128, L-branch 261-278; keep 182-183 | all layout lighting moves to the nodes; the Pi should send no `L*` command (keeping boot pixel is a choice — Open Q) |
| Remove `set_led()` from the Pi bridge (whole method incl. `crossing=>LX`, `rainbow=>LN`) | `api/src/cpx.rs:200-215` | the Pi no longer drives CPX LEDs over serial |
| Remove the `cpx_led` handler + its route | `routes.rs:239-254`; `main.rs:137` (`/cpx/led/{color}`) | that endpoint existed only to call the removed surface |
| **Mirror in Python:** delete `CPXBridge.set_led()` + the `/api/cpx/led/<color>` route (and drop `'crossing'` from any LED valid-list) | `python/api_server.py:361-373`, `576-588` | both servers carry the same contract — or the Python path re-adds the flash |
| Remove the dashboard "LED Control" card + `setLed()` JS | `static/index.html` ~line 224, handler line 373 | those buttons drove the removed onboard pixels |
| **KEEP (do not touch):** gate (`GU`/`GD`/`U`/`D` + servo index 0 + `V<n>:<angle>` + `CAL`), sounds (incl. `crossing=>SX`, a *speaker* bell not a light), status/temp | `cpx/code.py` gate/sound/servo/status arms; `cpx.rs` gate_up 142 / gate_down 151 / set_servo 160 / calibrate 172 / get_temp 180 / play_sound 184; `routes.rs` cpx_gate/cpx_servo/cpx_calibrate/cpx_sound/cpx_status/cpx_temp; `static/index.html` gate 197-198, servos 205-213, "Crossing" sound button 217 | sounds + gate servos stay on the CPX; the crossing **bell** stays even though the crossing **lights** moved |

**Minor pre-existing bug this cleanly fixes:** the 2-char `'L'` branch (`cpx/code.py:261`) shadows the `'LIGHT'`/`'LX'` light-sensor arm (line 289) for the token `LX`. Removing the `L*` LED branch leaves `'LIGHT'` as the canonical light-sensor command and removes the collision.

**Risk:** Low — pure removal with no hidden caller. Main risk is the **lockstep requirement**: skip the Python mirror and the alternative server silently keeps the CPX crossing flash.

---

### 3. Node registry + dashboard API — **net-new** (nothing exists today)

**Current state (critical):** The "node registry + dashboard API" this work assumes **does not exist**. Repo-wide grep (excluding `.git`/`target`) verified: **zero** hits for `node`-registry, `esp32`, `/api/nodes`, node IPs `0.254`/`0.255`, or any outbound HTTP client (`reqwest`/`awc`/`ureq`/`aiohttp`/`httpx`) — confirmed again here (`EXIT=1`, no matches). `AppState` (`main.rs:22-28`) = `{db, controller, cpx, camera, distances}`, no nodes field. `SystemStatus` (`models.rs:43-52`) has no `crossing{}`/`signal{}`/per-node anything (`models.rs` 1-165 = Track/Cpx/System/Distance/Camera/Schedule/Automation/Scenery/Lighting/Water only). `Cargo.toml` (verified) has **no** HTTP-client crate. **So "add nodes 4 and 5" actually means "build the whole node registry + ESP32 status layer for nodes 1-5 first."**

| Change | Where | Why |
|---|---|---|
| Add an outbound HTTP client dep (nodes are plain `http://` on the LAN — `reqwest` with default-features off / no TLS, or actix `awc`) | `api/Cargo.toml [dependencies]` | the Pi literally cannot reach a node over the network today |
| Add types: `Node{id,name,zone,ip,kind(crossing\|signal\|scenery),led_channels,online}`, `Crossing{occupied,state:u8,distance_cm:f32,flashing}`, `Signal{red}` mirroring the node payloads exactly | `api/src/models.rs` (append ~line 165) | needed to represent the registry and deserialize node `/api/status` |
| New `api/src/nodes.rs`: define nodes 1-5 (node2=Construction, node3=House; node1 TBD; node4=`.254`, node5=`.249`) with zone/ip/kind, + the status layer (see area 4) | declare `mod nodes;` in `main.rs:8-14` | this is the "definition site" the task assumed existed |
| Add a registry/cache to `AppState` (`nodes: RwLock<Vec<Node>>` or a `NodeRegistry` holding registry + last-polled crossing/signal/online) | `main.rs:22-28` struct + construction `main.rs:98-104` | handlers need a shared, poller-updated cache to serve live state without blocking per-request |
| Register `GET /api/nodes` (+ optional `/api/nodes/{id}`); **optionally fold a nodes summary into `SystemStatus`/`get_status`** so the dashboard's existing 2s poll picks it up free | `main.rs:155` (end of `/api` scope); `routes.rs:9-51` + `models.rs:43-52` if folding | exposes the registry; folding reuses the already-wired 2s poll (`index.html:358`) |
| Add `get_nodes` (+ `get_node`) handler returning registry + live crossing/signal/online from the cache | `api/src/routes.rs` (new fn after `get_distance` ~412) | no handler serves node data today |
| Dashboard: add `nodes:[]` to Alpine state, `fetchNodes()` via the existing `api()` helper, call from `init()` + the 2s interval (or read from `fetchStatus` if folded) | `static/index.html:354` (state), `:358` (init/interval), `:359-361` (pattern) | front-end has no notion of nodes |
| Dashboard: add a **"Nodes" tab** + section rendering each node's zone/IP/online dot, crossing state (occupied, state 0/1/2, distance_cm, flashing) for crossing nodes, and `signal.red` for node3; reuse existing `.badge`/`.dot` styling | `static/index.html:355` (tabs array) + new `<section x-show="activeTab==='nodes'">` ~after line 342 | surfaces the new fields; the Layout SVG markers (`index.html:335-337`) could later be data-bound as a follow-up |

**Closest existing concept** (for reference, do not conflate): the flat scenery lighting model — `LightingState` (`models.rs:108-117`, 7 bools) persisted in the `scenery` SQLite table (`db.rs:36-53`, `get/set_scenery` 152-213), toggled via dashboard "Lighting Zones" (`index.html:356`, `toggleLighting` → `POST /api/scenery`). **These booleans are written to SQLite only — never actuated to any LED hardware.** Driving real node LEDs is the separate fan-out in area 4.

**Risk:** High-effort greenfield. Decisions needed up front: registry storage (static module const — matches the repo's hardcoded `TRACK_PINS`/distance style — vs a DB-backed `nodes` table for runtime edits), and poll-vs-ingest + offline handling (area 4).

---

### 4. Pi↔node protocol — ingest/poll, outbound lighting client, gate trigger — **net-new**

**Current state:** No Pi↔node protocol exists (same grep as area 3). The Pi's crossing detection currently lives on **Pi + CPX** — the exact thing the nodes replace: (1) CPX LDR occupancy + `auto_gate` (`models.rs:26-34` `CpxStatus.ldr_raw[3]`/`ldr_blocked[3]`/`auto_gate`; `cpx.rs:130` `parse_status`), and (2) the Pi HC-SR04 `crossing1` (area 1). Lighting is DB-only, no hardware output (`routes.rs:333 set_scenery` → `db.rs:186` SQLite UPDATE only; the Flask server has **no** `/api/scenery` route at all). The gate is `routes.rs:161 cpx_gate` / `python:545` → CPX serial — stays on the CPX.

**First decision (Open Q):** heartbeat **PUSH** (nodes `POST /api/esp32/status`) vs **PULL** (Pi polls each node's existing `GET /api/status`). The ESP32 already exposes `GET /api/status`, so **pull works with zero node changes**; push needs node-side client code. This drives the ingest design below.

| Change | Where | Why |
|---|---|---|
| **If PULL:** background poll task that GETs `http://<node-ip>/api/status` for crossing/signal nodes, parses `crossing{}`/`signal{}`, caches online/last-seen (mirror the would-be distance-poll pattern) | `api/src/nodes.rs`, spawned in `async_main` near the old distance setup (`main.rs ~85-91`) | lowest-friction; no firmware change |
| **If PUSH:** add inbound `POST /api/esp32/status` accepting node id/IP + `crossing{}` + (node3) `signal{}`, store latest per node with last-seen timestamp | register in `main.rs:120-155`; handler in `routes.rs`; Flask mirror near `api_server.py:435` | the task names push; needs a stale-timeout so a dropped node doesn't show a stale crossing |
| Node-state store in shared state (`nodes: RwLock<HashMap<String,NodeStatus>>`) with **last-seen / stale-timeout** | `AppState` `main.rs:22-28` + construction 98-104; Flask module-level dict near `api_server.py:414-419` | both the ingest/poll and `/api/status` read/write here |
| Surface node/crossing/signal in `GET /api/status` | `routes.rs:9-51`; Flask `api_server.py:435-446` | reuses the dashboard's existing 2s poll with no new transport |
| **Outbound lighting fan-out** for node4/node5: `POST http://<node-ip>/api/led/<n>/<on\|off>`, driven by a **channel-ownership map** so it never POSTs to a crossing/signal-owned channel; treat an **HTTP 409 as a hard guard (log + skip, no retry)** | wire into `set_scenery` (`routes.rs:333`, today only `db.rs:186`); registry/ownership map lives nowhere yet | division moves lighting to nodes; owned-channel writes return 409. This also makes scenery lighting *physically work* for the first time |
| Retire the Pi's parallel crossing detection so it defers to node state: stop registering `crossing1` (area 1) and stop using CPX LDR/`auto_gate` for crossing logic | `main.rs:88`; `models.rs:26-34`, `cpx.rs:130` | keeping both double-drives and can conflict |
| Drive the **gate** (CPX Servo 1) from node crossing state instead of the retired LDR/`auto_gate`/HC-SR04 | existing `routes.rs:161 cpx_gate` / `python:545`, triggered off `NodeStatus.crossing.occupied/state` | gate stays on CPX but its *trigger* now comes from node state; note node→heartbeat→Pi→CPX adds latency vs the old local sensor |
| **If Python stays:** build from scratch the scenery/lighting routes + node ingest + status fields it lacks, and point the OLED crossing screen (`python/display.py:230`) at node state | `python/api_server.py`, `python/display.py:230` | Flask has neither scenery nor any node awareness today |

**Risk:** High. This is the core new subsystem. Latency (gate is still Pi+CPX-driven), stale-node fail-safe policy (last-known vs "unknown" vs assume-occupied), and the ownership-map's source of truth (SQLite table? config file? env?) are all unresolved (Open Qs). Build it in whichever server actually ships, or it must be built twice.

---

### 5. Temperature / weather — one bug fix + new endpoints

**Current state:** Two temp sources, **neither reaches the ESP32 OLEDs today.** (1) CPX onboard `cp.temperature` (°C) — in the `?` reply (`cpx/code.py:167-172`), `T` → `T:{:.1f}` (210-211), `C` → `C=..,F=..` (213-217). (2) Outside weather = **Open-Meteo** (not wttr.in — the firmware `README` line is stale copy), `python/live_data.py:_fetch_weather()` (119-149, verified: GETs `api.open-meteo.com`, caches `{temp_c,humidity,wind_speed,weather_code,description}`, refresh 600s, WMO map 30-55). **Exposure:** Rust `GET /api/cpx/temp` (`routes.rs:256-269`) → `CpxBridge::get_temp` (`cpx.rs:180-182`, verified) which does `send_command("T")?.parse().ok()` — **BUG: it parses the whole `"T:23.5"` string as f32 without stripping `T:`, always fails → None → HTTP 500.** Rust has **no** `/api/weather` or `/api/temperature` (verified). Python's `/api/cpx/temp` (`api_server.py:605-612`) correctly strips `T:` (384-393) and `/api/weather` (619-628) works. **The crux:** the firmware (`esp32-firmware/src/main.cpp:548-567 fetchWeatherHTTP`) targets the **Rust** host `192.168.0.165:5000/api/weather` → **404**; and even against Python it expects FLAT keys `{condition, temp(int °C), humidity, location}` but Python returns nested `{"weather":{temp_c, description, ...}}` (keys nested + renamed, no `location`). So by either path the OLED sits on "Loading…".

| Change | Where | Why |
|---|---|---|
| **Fix `get_temp`:** strip the `T:` prefix before parsing (mirror Python `api_server.py:386-389`), e.g. `.strip_prefix("T:")` then parse | `api/src/cpx.rs:180-182` | today `/api/cpx/temp` always 500s |
| Expose outside temp from the Rust brain: port `live_data.py`'s Open-Meteo fetch (URL 122-127, WMO map 30-55) into a background-refreshed (~10 min) cached value on `AppState`, served by a new `weather` route | new handler in `routes.rs`; `.route("/weather", …)` in `main.rs:120-155`; cache field in `AppState` (`main.rs:22-28`) | the firmware's configured host (Rust) has no `/api/weather` → 404 |
| Make the weather JSON match the **flat** shape the shipped firmware already parses: `condition`(from WMO text), `temp`(int °C), `humidity`(int), `location`(str), optional `temp_c`(float) | the new Rust weather handler — contrast firmware parser `.../main.cpp:559-562` and Python's nested shape `api_server.py:619-628` | least-churn vs reflashing every node (alternative: change the firmware parser) |
| Add the dedicated display endpoint `GET /api/temperature` → `{cpx_c, cpx_f, outside_c, outside_f, ts}` — `cpx_*` from the fixed cached `get_temp`, `outside_*` from the cached Open-Meteo value | new handler + route in `routes.rs`/`main.rs`; new struct in `models.rs` | one authoritative pull for both temps; keeps the CPX serial bridge Pi-owned |
| **Optional:** fold the CPX temp into `parse_status` (read the `T:` segment of the `?` reply into a new `CpxStatus` field) so N nodes polling don't trigger N serial reads | `cpx.rs:130-140` + field in `CpxStatus` `models.rs:26-34` | the `?` reply already carries `T:`; capturing it avoids an extra serial command |
| *(Firmware repo, separate session — out of scope here)* add `fetchTemperatureHTTP()` hitting `/api/temperature` + a CPX-temp screen field | `/Users/.../esp32-firmware/src/main.cpp` (near 548-567 / 621-626; render 1301-1325) | no firmware consumer for CPX temp exists yet |

**Risk:** Low-moderate. The `get_temp` fix is trivial and safe. The weather/temperature endpoints are additive. Cache both the Open-Meteo value and the CPX temp on the Pi so N display nodes (poll ~10s each) don't cause N internet calls / N serial reads.

---

### 6. Diagrams / docs

**Current state:** **No `.svg` files exist anywhere** (verified by `find`) — every "wiring diagram" is ASCII art inside the `.md` docs, so the diagram work is editing those ASCII blocks. The docs describe a Pi-does-everything world; nothing references ESP32, nodes, node IPs, reed switches, or autonomous crossings (the only `192.168` hit is an unrelated camera example `docs/CAMERA_SETUP.md:186`).

| Doc | Change | Risk / gate |
|---|---|---|
| `docs/GPIO_PINOUT.md` | **Track motor tables + header diagram** (lines 20-28, 30-60, mirror `gpio.rs:18-24` GPIO 19/13/6/5) — rewrite to CPX/CRICKIT **or** add a note — **conflicts with target**; **delete/deprecate the MCP3008 ADC/LDR section** (82-96, 136) — detection moved to nodes; in CPX section **keep Servo 1 (gate)** but note CPX slimmed + crossing-flash LEDs removed (98-124); **add a new ESP32 node section** (after ~124): node2/node3 autonomous crossing (reed GPIO2 / HC-SR04 GPIO20-21), node3 signal mast, node4/5 scenery at `.254`/`.249`, the 409 rule — cross-ref the `esp32-firmware` repo for detailed pinouts | Track tables **gated by Open Q1 (motors)** |
| `docs/MCP3008_WIRING.md` | Mark **superseded/deprecated** — the whole doc moves LDR train-detection onto the Pi; detection now lives on nodes. The "Updated Architecture" diagram (118-132) is outdated | — |
| `docs/HC_SR04_WIRING.md` | **Remove "Sensor 2: Railroad Crossing"** (66-73), the TRIG2/ECHO2 ASCII rows (125-126), and the `crossing1` code sample (140). **Clarify `station1`'s fate** (57-64, 139) — keep Pi-side or move too (Open Q3) | station1 gated by Open Q3 |
| `docs/RC_BOARD_WIRING.md` | **Flag, don't edit** — whole doc is Pi-GPIO→H-bridge→track motor. If motors move to CPX this is obsolete; if they stay it's unchanged | **gated by Open Q1** |
| `README.md` | Features (11-19): move distance-sensors + scenery to ESP32, drop "LEDs" from CPX; System Architecture ASCII (23-58): add the ESP32 tier, move NeoPixels off CPX, move HC-SR04 off Pi, relabel CPX slimmed + Pi as brain; What's Included (62-94 **and** the duplicate 96-130 — de-dupe while editing): cross-ref the `esp32-firmware` repo; GPIO table (201-209, gated by Q1); CPX Servo table (211-218, keep gate); API Reference: note `/api/cpx/led` now 409s owned channels + `/api/cpx/temp` slated to move later (242-249), scenery driven by nodes (266-271), add an "ESP32 Nodes" subsection documenting node `GET /api/status` crossing/signal + `POST /api/led/<n>` 409 (259-264); Layout Overview (337-359) crossings now autonomous; OLED section (188-197) is the **Pi's own** display, distinct from node info displays | README GPIO/architecture motor paths **gated by Q1** |
| `docs/CPX_SOUNDS.md` | **No wiring delta** — sounds stay on CPX; optional note that triggering the crossing bell is now an orchestration concern | none (inventory only) |
| `docs/CAMERA_SETUP.md` | **No change** — camera stays on the Pi | none (inventory only) |

**Adjacent (flag to dashboard owner, not a doc edit):** `static/index.html` still models Pi-side crossing/LDR/lighting — an "LDR x/3" tile + `ldr_blocked[3]` (256, 354), the crossing gate card (185-197), scenery toggles (262-284), handlers (370-376). These conflict with node ownership + the 409 rule and need the dashboard work in areas 3-4.

**Risk:** Low for the pure-removal docs; the motor-related sections are the biggest and least-certain delta, **all gated by Open Q1**. Do not rewrite them until motors ownership is decided.

---

## Acceptance checklist

**Detection / CPX slim (removals):**
- [ ] `grep crossing1` in `api/` returns nothing; `station1` still registered (`main.rs:85`) and `GET /api/distance/station1` still works.
- [ ] `grep -i "LX\|led_crossing\|led_rainbow\|set_leds\|LED_COLORS"` in `cpx/code.py` returns nothing except the retained boot pixel; the CPX still responds to `GU/GD`, `S<letter>`, `V<n>:`, `?`, `T`.
- [ ] `set_led` / `cpx_led` / `/cpx/led` removed in **both** Rust and Python; dashboard "LED Control" card gone but the Sounds "Crossing" button remains.
- [ ] `POST /api/cpx/led/crossing` → 404 (route gone); `POST /api/cpx/sound/crossing` still plays the bell (`SX`); gate up/down still actuate Servo 1.

**Node registry / protocol / lighting (net-new):**
- [ ] `GET /api/nodes` (or nodes folded into `/api/status`) returns nodes 1-5 with live `crossing{occupied,state,distance_cm,flashing}` and node3 `signal{red}`.
- [ ] A crossing node powered off shows `online:false` within the stale-timeout; the dashboard shows a defined fail-safe, not a stale crossing.
- [ ] Toggling a scenery zone physically lights node4/node5 via `POST /api/led/<n>/<on|off>`; a write to an owned channel logs + skips on HTTP 409 (no retry storm).
- [ ] Dashboard "Nodes" tab renders online dots + crossing/signal state and updates on the 2s poll.
- [ ] The gate raises/lowers from node crossing state; the Pi no longer reads `crossing1` or CPX LDR/`auto_gate` for crossing logic.

**Temperature:**
- [ ] `GET /api/cpx/temp` returns a number (not HTTP 500).
- [ ] `GET /api/weather` on the Rust host returns the **flat** `{condition,temp,humidity,location}` shape; `GET /api/temperature` returns both CPX and outside temps.
- [ ] An OLED node leaves "Loading…" and shows the outside temp (verify against the live firmware target host).

**Docs:**
- [ ] No doc still shows an HC-SR04 crossing or an MCP3008/LDR on the Pi; README + GPIO_PINOUT show the ESP32 tier and the 409 rule; duplicate README tree blocks merged. *(Motor sections only after Open Q1.)*

**Lockstep:** every removal/addition that touches the Rust server is mirrored in `python/api_server.py` if Python stays in service.

---

## Open questions / decisions for the user

1. **Motors ownership (biggest unknown).** The target says CPX = "sounds + gate servos + **motors**," but the CPX firmware has **no DC-motor code** (`cpx/code.py` uses only `crickit.servo_1..4`) and track motors run on the **Pi** GPIO (`gpio.rs` `TrainController`, pins 19/13/6/5; Python `TrackController`). Does "motors" mean DC drive **moves** onto CRICKIT motor channels (new firmware work, out of scope for this slim), or is it aspirational and the Pi keeps the motors? **This gates `GPIO_PINOUT.md` track tables, README GPIO/architecture, and the entire `RC_BOARD_WIRING.md`.**
2. **Which server is authoritative?** Rust `api/src/` (canonical, the firmware's target host) vs Python `api_server.py` (the only one with the OLED + `/api/weather`). If both stay, the registry/protocol/lighting must be built twice and weather consolidated into whichever deploys.
3. **Station-approach sensor (`station1`, GPIO23/24).** Only the crossing sensor is explicitly moved. Does `station1` stay Pi-side, or also move to a node (which would free GPIO23/24 and possibly retire all of `distance.rs`)? Determines whether `HC_SR04_WIRING.md` keeps any Pi wiring.
4. **Heartbeat direction: PUSH vs PULL.** Pull works with zero node changes (nodes already expose `GET /api/status`); push (as the task names) needs node-side client code. Pick one — it drives the ingest design in area 4.
5. **Node registry + channel-ownership map — where does it live?** Static module const (matches the repo's hardcoded style) vs a DB-backed `nodes` table (runtime-editable). And which `(node,channel)` pairs are owned vs lightable — SQLite table / config file / env? (The node enforces 409, but the Pi should avoid blind 409s.) Also: node1's identity/zone is unspecified; node4/node5 buildings/channels are "assigned later."
6. **Stale-node / failure policy.** If a node stops heartbeating, show last-known, "unknown," or fail-safe (assume occupied / gate-down)? Gate is still Pi+CPX-driven, so node→Pi→CPX latency is user-visible — keep the 2s poll or move to WebSocket/SSE (repo has no WS today)?
7. **CPX onboard pixels + temperature.** Keep just the dim-green boot/ready pixel as a local "alive" light (recommended), or strip NeoPixel code entirely? And confirm CPX `cp.temperature` stays as the "layout/indoor" source (it's a free read over the existing `?`/`T` protocol, not a driven peripheral) until the ESP32 temp sensor lands.
8. **Turnout servos.** "Gate servos" is plural — confirm turnouts (CRICKIT Servo 2/3) stay on the CPX so the servo tables are annotated correctly.
9. **Provenance.** This clone is not a git repo and its routes don't match the firmware's actual calls — confirm the real upstream/branch and the live Pi source before any PR (the deployed Pi is likely newer than this snapshot).

🤖 Generated with [Claude Code](https://claude.com/claude-code)
