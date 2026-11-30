# RailCommand v2 Display — Design & Phased Plan

**Status:** Proposal for approval. **No firmware is modified by this document.**
**Date:** 2026-11-30 · **Target:** `src/main.cpp` (single file, 1570 lines) · U8g2 2.35.9, `esp32-c3-devkitm-1`, `min_spiffs.csv` (per `platformio.ini`)

---

## 1. Intent & Scope

Two linked goals, from the operator's request ("do M1 fix, make it cooler"):

- **M1 fix** — the autonomous crossing on nodes 2/3 hitches during screen changes. Make the boot animation and `drawTransition()` **non-blocking** (millis() state machines ticked from `loop()`) so `updateCrossing()` (line 1523) never stalls.
- **"Make it cooler"** — richer screens and visual polish, a fictional in-universe **rail-city weather** shown alongside the real outside weather, and (separately assessed) a move to **hardware I2C**.

**Hard constraints this design respects throughout:**

- **72×40 visible window only:** absolute X 30–102, Y 12–52, center X = 66 (offsets `X=30`/`Y=12`, lines 106–107). *Today the second body row is drawn at `Y+46` = abs y58, ~6 px below the visible bottom — it is already clipped off-panel on WiFi/BLE/Train/Schedule/Stats/Weather and the News source line.*
- **Shared display layer across display nodes 1/2/3**, and **2/3 also run `updateCrossing()` every loop** (node 3 drives a signal mast). No `delay()` may enter the render/transition/boot path; the per-loop full `sendBuffer()` must be reined in.
- **`displayPresent` gate** (line 218; checked at 1328/1362; probe 648–662) must keep gating all rendering so **headless nodes 4/5 render nothing**.
- **Screen-index contract:** `currentScreen` is set by the Pi over WebSocket (line 478) and reported back in `/api/status` and the status POST (495/970). Any screen-set change must preserve indices 0–6 or update the Pi.

### Why M1 is worse than the ticket says (corrected with real numbers)

The root cause of *every* symptom is one fact: the OLED is a **software (bit-banged) I2C** object (`U8G2_SSD1306_128X64_NONAME_F_SW_I2C`, line 202), so each full 1024-byte `sendBuffer()` costs **~0.46 s** — `sendBuffer`, not `delay()`, dominates.

- **Transition stall is ~3.2 s, not 0.44 s.** `drawTransition()` (1327–1359) does 6× `sendBuffer()` (~2.8 s) **plus** 6×`delay(40)`+`delay(200)` (~0.44 s). The ticket counts only the delays, understating the `updateCrossing()` lockout ~7×. It is called from `loop()` (1550, 1562) *before* `currentScreen` advances, so the crossing is frozen the whole time.
- **The crossing hitches even with no transition.** `updateDisplay()` sends a full buffer every loop (1376) and `loop()` ends in `delay(50)` (1569), so each loop is ~0.51 s. A *single* send (~0.46 s) already exceeds `XING_FLASH_MS` (300 ms, line 67) — the 300 ms flash can never hold cadence on nodes 2/3.
- **Startup crossing dead-zone (~21–31 s).** The ~21 s boot animation (42 sends, 671–714) **and** the blocking WiFi connect (up to 20×`delay(500)`, 754–777) both run in `setup()` *before* `loop()` starts, but `updateCrossing()` only runs in `loop()`. Sensors are armed (pinMode, 1399–1406) yet the crossing is **unserviced** for the entire boot+connect window. This is a genuine safety gap the ticket does not name.

**Key consequence for the plan:** making the render path non-blocking (Phase 1) guarantees *safety* (no multi-second stalls, crossing live from the first loop) and smoothness on display-only node 1 — but on software I2C a single ~0.46 s send still exceeds the 300 ms flash, so getting **both** crisp flash **and** rich animation on nodes 2/3 is exactly what the hardware-I2C switch buys. That is why Phase 4 is optional-but-strongly-recommended.

---

## 2. Recommended Approach

**Spine: the polish-first phasing** — land the M1 non-blocking rework first, then the "cooler" layer, with hardware I2C as a clearly-marked optional follow-on. This matches the operator's ask ("do M1, then make it cooler") and keeps every early phase firmware-only, no Pi coordination, no driver risk.

**Grafted in from the other two angles (adopted wholesale):**

- From the **performance-first** angle: the corrected M1 quantification above, and its full **hardware-I2C analysis** — adopted as Phase 4 and framed as the real keystone for the crossing nodes' render budget (not merely a nice-to-have).
- From the **content-first** angle: the two signature screens — an on-theme **Crossing screen** for nodes 2/3 (flashing banner + distance bar + signal state, all from local sensor globals, zero Pi) and the **combined weather board** (real outside weather, finally rendering `weather.location`, beside the fictional rail-city line) — grafted into the cooler phases.
- Common to all three: revive the **6 dead helper functions** as building blocks, add a **persistent status strip** + **hero numerals**, replace the 4 hardcoded screen spots with one **screen registry**, and generate the rail-city weather locally (**Option A**).

**Rejected as the spine (ideas kept):**

- *Performance-first (HW I2C in Phase 1):* rejected as the lead because it front-loads a driver change that needs a bench flash before any visible payoff, and the operator asked to lead with M1 — its HW-I2C work is adopted verbatim as the optional phase.
- *Content-first (new screens first):* rejected as the lead because building cool screens on a render path that still stalls the crossing is backwards — its signature screens are grafted into Phases 2–3 once the path is safe.

---

## 3. Phased Plan

### PHASE 1 — M1 non-blocking rework *(required; firmware-only; no Pi; no driver change)*

**Effort:** Medium · **Risk:** Medium (boot/WiFi reorder) · **Pi dependency:** None

Goal: crossing armed from the first `loop()` iteration and never stalled; display smooth on node 1.

| Change | Where (functions / lines) |
|---|---|
| **1a. Non-blocking transition.** Delete the `delay()`/inline-`sendBuffer` loop; replace with a state `{active, fromScreen, toScreen, frame, lastStepMs}` folded into `updateDisplay()`, rendering **one** slide frame per tick. Set `currentScreen = toScreen` at transition **start** so WS (478) / Pi (495/970) reporting stays correct; drive the slide from the saved `fromScreen`/`toScreen`. Supersede an in-flight slide cleanly if a new cycle/button/WS-select arrives. | `drawTransition()` 1327–1359; call sites 1550, 1562 |
| **1b. Non-blocking boot.** `setupOLED()` does only probe (648–662) + `u8g2.begin()` + `setContrast`. Move the train-slide + title-fade into a `tickBoot()` state `{phase, frameIdx, lastFrameMs}` ticked from `loop()`; suppress `updateDisplay()`/transitions until boot completes. Bump title `v1.0` → **`v2`**. | `setupOLED()` boot anim 671–714 (v1.0 at 704) |
| **1c. Non-blocking WiFi connect.** Convert the blocking attempt loop to a connect state machine so `loop()` runs immediately with the crossing live; fire `setupWebSocketServer()` + `fetchAllDataHTTP()` once on the *connected edge*. With 1b this closes the ~21–31 s startup dead-zone. | `setupWiFiStation()` 754–777; edge actions 795/797; `setup()` order 1408–1412 |
| **1d. Frame pacer + dirty flag.** Remove `loop()`'s `delay(50)`; gate `updateDisplay()`/`sendBuffer()` behind a millis() cadence (~100–150 ms) and a dirty flag so a full send fires only when the frame changed. Add a small yield on nodes that don't run `updateCrossing()` so headless 4/5 don't busy-spin. | `updateDisplay()` 1361–1377 (send 1376); `loop()` 1566–1569 |
| **1e. Time-based animation.** Drive `animFrame` from `millis()` (e.g. `millis()/ANIM_STEP_MS`) so cadence is identical across nodes/screens, not tied to render rate. | `animFrame` 301/1364; readers at 1176, 1288, etc. |

*Residual on software I2C:* a single ~0.46 s send still exceeds `XING_FLASH_MS`. Mitigate on nodes 2/3 by suppressing/slowing display refresh while `gXingState != XING_IDLE` so a train-in-section event never competes with the flash. Fully resolved only by Phase 4.

---

### PHASE 2 — "Cooler" foundation: polish that doesn't touch the screen set *(firmware-only; no Pi)*

**Effort:** Medium · **Risk:** Low (mechanical/additive) · **Pi dependency:** None · **Flash:** confirm the big font fits `min_spiffs.csv`

| Change | Where (functions / lines) |
|---|---|
| **2a. Fix the off-window clip + retune to 3 rows inside y12–52.** The `Y+46` (abs y58) body row overflows the abs-y52 window bottom on WiFi (1171), BLE (1196), Train (1225), Schedule (1247), Stats (1266), Weather (1323) and the News source (1297). | all 7 draw fns |
| **2b. Exact centering + ellipsis.** Replace `drawCentered()`'s manual `charWidth` (assumes monospace, silently mis-centers) with `u8g2.getStrWidth()` (unused today, font-agnostic — prerequisite for big fonts). Replace the hard `line[14]='\0'` chops with a width-measured `…`. | `drawCentered()` 1155–1159; truncation 1218/1224/1243 |
| **2c. Persistent status strip** on every screen (top band ~abs y12–18): tiny WiFi/WS/BLE + crossing glyphs from `staConnected` (283) / `wsConnected` (286) / `bleClientConnected` (234) / `gXingState` — link + crossing state always visible. | new helper called from `updateDisplay()` |
| **2d. Revive the 6 dead helpers** (verified zero call sites): `drawSpeedBar` (1122) on Train, `drawSignalBars` (304) from `WiFi.RSSI` on WiFi, `drawProgressBar` (317) for memory on Stats, `drawPulsingDot` (1109) as a WS/crossing heartbeat in the strip, `drawScrollingText` (1138) replacing the inline News scroller (1287–1294). Fix `icon_loco_l` (byte-identical to `icon_loco_r`, 153/158) or drop the unused loco/smoke assets. | 304/317/1091/1109/1122/1138 |
| **2e. Free data + cosmetics.** Render the already-fetched `weather.location` (set 470/562, never drawn). Rotate **all** stored schedule entries, not just `schedule[0]` (1242/1246). Hand-draw a degree ring with `drawCircle` (no symbol font needed) to replace bare `"%dC"` (1321). Fix BLE `substring(7)`→`substring(8)` — `RailCmd-` is 8 chars (74), so `(7)` leaves a stray leading dash. | 1191, 1242/1246, 1301–1324 |
| **2f. Hero numerals.** Load one large font (e.g. `u8g2_font_logisoso16/18`) for temp / lead-train speed / uptime; keep 5x7 for secondary lines. The `_F_` full-frame buffer (202) has the RAM; confirm flash. | Train 1202, Weather 1301, Stats 1251 |

---

### PHASE 3 — New screens *(firmware-only recommended; touches the screen set)*

**Effort:** Registry Medium, screens Low–Medium · **Risk:** Medium (registry touches the Pi index contract) · **Pi dependency:** Option A none; Option B yes

| Change | Where (functions / lines) |
|---|---|
| **3a. Screen registry.** Replace the 4 hand-synced spots — `TOTAL_SCREENS` (290), `updateDisplay` switch (1366), `drawTransition` `names[]`+switch (1329/1340), news/weather dwell test (1556) — with one table `{drawFn, name, icon, dwellMs, enabled()}`. **Freeze indices 0–6** (WiFi…Weather) so WS-select (478) and the Pi-reported index (495/970) stay valid; append new screens at fixed, node-agnostic indices, *skipped* where `enabled()` is false, never reindexed. | 290/1366/1329/1556 |
| **3b. Crossing screen (NEW, nodes 2/3 only).** Big flashing "TRAIN IN SECTION" synced to the real flash phase `xingPhase` (1460/1492), a distance bar from `lastDistanceCm` (1420/1449), RED/GREEN signal state on node 3 (`HAS_SIGNAL`). Read-only on `gXingState`/`gOccupied`/`lastDistanceCm` (937–942); never gates `updateCrossing()`. Zero Pi, matches the "works with the Pi down" ethos. **Must be `#if IS_CROSSING_NODE`** (see §5). | reads crossing globals 937–942 / 1456–1503 |
| **3c. Rail-city weather (NEW — task c).** Add a second global `WeatherInfo cityWeather` (the current `weather`, line 274, is a single slot and can't hold two). **Option A (recommended):** a non-blocking millis() generator ticked from `loop()`, gated on `displayPresent`, seeded from `bootTime` (293) + `random()` (confirmed unused, free to introduce), picking from a themed table ("Steam Fog", "Coal Haze", "Clear Rails", "Snow on Pts", "Boiler Warm") and drifting temp slowly — optionally **offset from the real weather** (e.g. `cityTemp = realTemp − N`, theme mapped from the real condition) so it tracks reality while staying in-universe. **Layout:** either a dedicated Rail-City screen at an appended index, or split the Weather screen into "OUTSIDE" (real wttr.in + `weather.location`) and "RAIL CITY" — two full weathers won't both fit at current font, so use hero numerals + a themed sub-line or a separate screen. | new global near 274; generator in `loop()`; `drawWeatherScreen` 1301–1324 |

**Pi dependency (task c):** **Option A = none.** **Option B (alternative)** = Pi-authored city weather via a new `GET /api/cityweather` + a `"city_weather_update"` WS type, mirroring `fetchWeatherHTTP` (548–567) and the handler at 465–472 almost line-for-line — richer/curated (day-night, scenario scripting) but a Pi dependency on the same 10 s-poll / push freshness. Recommend **Option A** for autonomy; Option B only if curation is wanted.

---

### PHASE 4 — Hardware I2C switch *(OPTIONAL — but the real keystone for nodes 2/3)*

**Effort:** Low (constructor + ~4 lines) + one bench flash · **Risk:** Low–Medium · **Pi dependency:** None · **Library:** none (U8g2 2.35.9 already provides `_HW_I2C` + `setBusClock`)

**Change:** swap the constructor at line 202 to `U8G2_SSD1306_128X64_NONAME_F_HW_I2C u8g2(U8G2_R0, U8X8_PIN_NONE)` (HW constructor takes no pin args). In `setupOLED()` **keep the fault probe (648–656)** but on **display nodes** drop `Wire.end()` (655) and the `pinMode(5/6,OUTPUT)` (664–665); instead `Wire.begin(OLED_SDA, OLED_SCL)` + `u8g2.setBusClock(400000)` + `Wire.setTimeOut(...)` before `u8g2.begin()`. Headless 4/5 still early-return and release the bus (658–662).

**Effect:** `sendBuffer()` ~0.46 s → **~23 ms (20×)**; boot ~21 s → ~1–3 s; the steady-state crossing hitch disappears (per-loop display cost far under the 300 ms flash). This is the only way to get crisp flash **and** rich animation together on nodes 2/3.

**Why risk is low:** GPIO5/6 are **not** strapping pins (C3 straps are 2/8/9) and C3 I2C is matrix-routed, so 400 kHz on 5/6 is valid; the existing probe already ACKs the panel on `Wire` at 5/6, so the bus is pre-proven at speed. The one unknown is the u8g2↔Wire pin handshake on this Arduino core (`u8g2.begin()` can re-call `Wire.begin()` with default pins on some cores) → call `Wire.begin(5,6)` explicitly first. **Fallbacks:** 100 kHz (`~92 ms`, still ~5× faster) for marginal modules/long wires; `Wire.setTimeOut()` + the existing probe guard a stuck bus (sets `displayPresent=false` before u8g2 is ever driven).

**How to bench-verify (do this before rolling to all nodes):**
1. Flash **node1** (`pio run -t upload -e node1`): confirm boot ~1–3 s, all screens render, no I2C lockup.
2. Flash **node2**: confirm the flash holds 300 ms cadence through a screen transition **and** a live train-in-section event (watch the two `XING_CH` LEDs, or scope the pins).
3. Only then flash **node3** (adds the signal mast).
4. If any module misbehaves at 400 kHz, drop to `setBusClock(100000)` and re-verify.

---

## 4. Open Decisions for the User

1. **Which new screens?** Crossing screen on nodes 2/3 (recommended — on-theme, zero Pi). Rail-city weather as a **merged** second line on Weather screen 6 (no reindex, no Pi coordination) **or** its own appended screen (roomier, needs an index agreed with the Pi).
2. **Rail-city weather data source (task c):** **Option A** firmware-generated (recommended: autonomous, zero Pi, uses the free `random()`) **vs Option B** Pi-curated endpoint (richer/scriptable, but a Pi dependency). Optionally: should the city weather be standalone or *offset from* the real weather so it tracks reality?
3. **Do the hardware-I2C switch (Phase 4)?** Recommended **yes** — it's the real fix for the crossing-node render budget and cuts boot ~21 s → ~1–3 s — but it's a driver change needing one bench flash. If deferred, nodes 2/3 keep the Phase-1 mitigation (safe, but the flash still coarsens briefly per render tick).
4. **Screen-index numbers** for any appended screens — must be agreed with the Pi's screen-select UI (keep 0–6 frozen regardless).
5. **Hero big font (Phase 2f):** approve the flash cost against `min_spiffs.csv`, or keep the current 6x10/5x7 only.
6. **Optional robustness (out of core scope):** add a `lastUpdate`/stale badge (today `trains[].lastUpdate` is written at 434/539 but never read; schedule/news/weather have no timestamp) and a **WS-liveness fallback** — when `wsConnected` is true, HTTP polling is fully suppressed (gate 1540), so a WebSocket that connects then goes silent freezes every data screen forever. In or out?

---

## 5. Correctness on Crossing Nodes (2/3) and Headless Nodes (4/5)

**Crossing nodes 2/3 (hard real-time):**
- No `delay()` may (re)enter the render/transition/boot path; `updateCrossing()` (1470–1503, called 1523) must run every loop. Phase 1's state machines and frame pacer (1a–1d) guarantee this; Phase 1 also closes the startup dead-zone by making boot (1b) and WiFi connect (1c) non-blocking so the crossing is armed from the first `loop()`.
- The new Crossing screen (3b) and the city-weather generator (3c) **only read** crossing globals and **never** gate `updateCrossing()`.
- On software I2C the residual per-send coarsening is mitigated by slowing display refresh while `gXingState != XING_IDLE`; Phase 4 (HW I2C) removes it entirely. **Bench-verify the flash cadence on node2/node3 before shipping** (see Phase 4).

**Headless nodes 4/5 (must compile out / run clean):**
- All rendering stays behind the **runtime `displayPresent` gate** (218; checked 1328/1362; probe 648–662) — the boot/transition state machines (1a–1b) and the city-weather generator (3c) must each check `displayPresent` so 4/5 waste no cycles.
- Once `delay(50)` is removed (1d), add the small headless yield so 4/5 don't busy-spin at 100% CPU.
- The Crossing screen's draw function and its registry entry, plus the crossing globals it reads (`gXingState`/`gOccupied`/`lastDistanceCm`, declared 937–942, defined 1456–1457), are already `#if IS_CROSSING_NODE` — the new screen code **must sit inside the same guard** so it **compiles out** on nodes 1/4/5 (they don't define those symbols). `IS_CROSSING_NODE` (47–56) and `HAS_SIGNAL` (58–64) remain compile-time, so the signal-mast logic compiles out everywhere except node 3.
