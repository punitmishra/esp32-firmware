# Autonomous Railroad Crossing Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** node2 and node3 detect their own train (reed + HC-SR04) and run a flashing-red railroad crossing locally; node3 also drives a red/green signal mast tied to the crossing.

**Architecture:** All in `src/main.cpp` (single-file firmware convention). A compile-time per-`NODE_ID` profile marks a node as a crossing node and assigns channel roles + sensor pins. A non-blocking `millis()` state machine, called each `loop()`, reads sensors and drives the crossing/signal LED channels. No network in the crossing path — it runs with the Pi/WiFi down.

**Tech Stack:** C++ / Arduino framework, PlatformIO (`~/.pio-venv/bin/pio`), ESP32-C3. Verify by compiling and observing on hardware (serial via pyserial, HTTP via curl).

**Spec:** `docs/superpowers/specs/2026-11-30-autonomous-crossing-design.md`

> **Implementation note (2026-11-30 — supersedes the pin/channel details below):** the HC-SR04
> shipped on **TRIG=GPIO8, ECHO=GPIO10**, not GPIO20/21 (those are the ESP32-C3's UART0 serial
> pins and can't be plain GPIO). Because GPIO10 became the echo, crossing nodes 2/3 dropped to
> **5 LED channels** (`HOUSE_PINS={0,1,3,4,7}`), not 6. The `GPIO20/21` and `HOUSE_PINS[6]`
> references below are the original plan, kept for history — see `CHECKPOINT.md` and
> `docs/wiring/railcommand-wiring.html` for the shipped pinout.

## Global Constraints

- Crossing nodes: **NODE_ID 2 and 3 only**. Signal mast: **node3 only**. Nodes 1/4/5 unchanged.
- Sensor pins (crossing nodes): reed = **GPIO2** (`INPUT_PULLUP`, active-low), HC-SR04 TRIG = **GPIO20**, ECHO = **GPIO21** (hardware: **1 kΩ/2 kΩ divider**, 5 V supply).
- LED channel roles are **indices into `HOUSE_PINS[6]`** (GPIO 0,1,3,4,7,10): crossing A=ch0, B=ch1; node3 signal RED=ch2, GREEN=ch3.
- Constants (verbatim): `XING_FLASH_MS` = **300**, `XING_CLEAR_DELAY_MS` = **3000**, `XING_OCCUPY_CM` = **10**, `SR04_PING_MS` = **100**, `SR04_ECHO_TIMEOUT_US` = **15000**, `REED_DEBOUNCE_MS` = **30**.
- **Non-blocking:** no `delay()` in the crossing/sensor path.
- node3 signal: **RED while crossing state ≠ IDLE, GREEN otherwise**.
- `POST /api/led/<n>` to an **owned** channel (crossing on 2&3; signal on 3) is **rejected with 409**; lighting channels behave as today.
- Build command: `~/.pio-venv/bin/pio run -e <env>`. Flash: `… -t upload --upload-port /dev/cu.usbmodem1101`. Serial: pyserial (see CHECKPOINT "PlatformIO on this Mac").

## Review Focus

- **HC-SR04 no echo (sensor absent/misaligned):** `readDistanceCm()` must return a sentinel (`-1`) on echo timeout and NOT count as occupied; the ping must not block beyond the timeout. → Task 2 test.
- **Sensor flapping / train straddling the detector:** debounce + `XING_CLEAR_DELAY_MS` must stop the lights toggling rapidly on/off. → Task 3 test.
- **`/api/led` to an owned channel:** must be rejected (409), the state machine keeps the channel, no crash. → Task 5 test.
- **Non-crossing nodes (1/4/5):** zero behaviour change; sensor pins not touched, no state machine. → Task 1 test.
- **Pi/WiFi down:** the crossing still detects and flashes (no network call in the crossing path). → Task 3 test.

---

### Task 1: Per-node crossing profile + sensor pin init

**Files:** Modify `src/main.cpp` (NODE config block near the `#if NODE_ID` names; `setup()` pin init).

**Interfaces — Produces:**
- Macros: `IS_CROSSING_NODE` (0/1), `HAS_SIGNAL` (0/1), `XING_CH_A`/`XING_CH_B`, `SIG_RED_CH`/`SIG_GREEN_CH`, `REED_PIN`/`SR04_TRIG_PIN`/`SR04_ECHO_PIN`, and the timing constants above.

- [ ] **Step 1:** Add a crossing-profile block after the `NODE_NAME`/`STATIC_IP_LAST_OCTET` `#if`:
  `#if NODE_ID == 2 || NODE_ID == 3` → `IS_CROSSING_NODE 1`, `XING_CH_A 0`, `XING_CH_B 1`, `REED_PIN 2`, `SR04_TRIG_PIN 20`, `SR04_ECHO_PIN 21`; else `IS_CROSSING_NODE 0`. `#if NODE_ID == 3` → `HAS_SIGNAL 1`, `SIG_RED_CH 2`, `SIG_GREEN_CH 3`; else `HAS_SIGNAL 0`. Define the timing constants (Global Constraints) unconditionally.
- [ ] **Step 2:** In `setup()`, after the existing `HOUSE_PINS` init, add `#if IS_CROSSING_NODE` block: `pinMode(REED_PIN, INPUT_PULLUP); pinMode(SR04_TRIG_PIN, OUTPUT); digitalWrite(SR04_TRIG_PIN, LOW); pinMode(SR04_ECHO_PIN, INPUT);` and `Serial.println("Crossing node: sensors armed");`.
- [ ] **Step 3: Build-gate (unaffected nodes unchanged + crossing nodes compile).** Run `~/.pio-venv/bin/pio run -e node1 -e node2 -e node3 -e node4 -e node5`. Expected: all 5 SUCCESS. (node1/4/5 have `IS_CROSSING_NODE 0`, so no sensor code compiles — satisfies the "non-crossing nodes unchanged" Review Focus.)
- [ ] **Step 4: Commit** — `git commit -m "feat(crossing): per-node crossing profile + sensor pin init"`.

### Task 2: Sensor layer — reed debounce + HC-SR04 read + occupancy fusion

**Files:** Modify `src/main.cpp` (new functions + globals, guarded by `#if IS_CROSSING_NODE`).

**Interfaces — Produces:**
- `float readDistanceCm();` — one HC-SR04 ping; returns distance in cm, or `-1.0f` on echo timeout.
- `bool isOccupied();` — fused, debounced occupancy: reed active (`digitalRead(REED_PIN) == LOW`) OR (`0 < lastDistanceCm < XING_OCCUPY_CM`). Uses a throttled ping (`SR04_PING_MS`) and reed debounce (`REED_DEBOUNCE_MS`); caches `lastDistanceCm`.

- [ ] **Step 1:** Implement `readDistanceCm()`: pulse TRIG 10 µs, `pulseIn(SR04_ECHO_PIN, HIGH, SR04_ECHO_TIMEOUT_US)`; if 0 → return `-1.0f`; else `us / 58.0f`. (Review Focus: no echo → sentinel, bounded block ≤ timeout.)
- [ ] **Step 2:** Implement `isOccupied()`: ping at most every `SR04_PING_MS` (cache `lastDistanceCm`); read reed with `REED_DEBOUNCE_MS` debounce; return the fused OR. Distance counts only when `> 0 && < XING_OCCUPY_CM` (so `-1` sentinel never reads occupied).
- [ ] **Step 3:** Temporarily log in `loop()` (crossing nodes) behind a `millis()` throttle: `Serial.printf("[XING] occ=%d dist=%.1f\n", isOccupied(), lastDistanceCm);` (removed in Task 3 once the state machine logs).
- [ ] **Step 4: Build + hardware check.** `~/.pio-venv/bin/pio run -e node2 -t upload --upload-port /dev/cu.usbmodem1101`; read serial. Expected: `dist` tracks an object in front of the HC-SR04; `occ=1` when a magnet closes the reed or an object is `<10 cm`; `dist=-1.0` with the sensor disconnected and `occ=0`. (Review Focus: no echo, flapping.)
- [ ] **Step 5: Commit** — `git commit -m "feat(crossing): reed + HC-SR04 occupancy sensing"`.

### Task 3: Crossing state machine + loop integration

**Files:** Modify `src/main.cpp` (state machine + a channel helper; call from `loop()`).

**Interfaces:**
- Consumes: `isOccupied()` (Task 2).
- Produces: `enum CrossingState { XING_IDLE, XING_ACTIVE, XING_CLEARING };` global `gXingState`; `void setChannel(int ch, bool on);` (writes `HOUSE_PINS[ch]` + `houseLedState[ch]`); `void updateCrossing();` (call each `loop()`).

- [ ] **Step 1:** Implement `setChannel(int ch, bool on)` and `updateCrossing()` as a non-blocking `millis()` machine:

```
IDLE:     crossing A/B off. isOccupied() -> ACTIVE (t0=now).
ACTIVE:   toggle A/B every XING_FLASH_MS (A on/B off, then swap).
          !isOccupied() -> CLEARING (tClear=now).
CLEARING: keep toggling. isOccupied() -> ACTIVE. 
          (now - tClear >= XING_CLEAR_DELAY_MS) -> IDLE (A/B off).
```
A/B alternate: on each `XING_FLASH_MS` tick flip a `bool phase`; `setChannel(XING_CH_A, phase); setChannel(XING_CH_B, !phase);`.

- [ ] **Step 2:** In `loop()`, add `#if IS_CROSSING_NODE\n  updateCrossing();\n#endif` (before `updateDisplay()`). Remove the Task 2 temporary log.
- [ ] **Step 3: Build + hardware.** Flash node2; trigger reed/HC-SR04. Expected: on occupied, A/B alternate every ~0.3 s; after the section clears, flashing continues ~3 s then stops. Straddling/flapping the sensor does not cause rapid on/off (CLEAR_DELAY holds). (Review Focus: flapping.)
- [ ] **Step 4: Autonomy check.** With node2 running, stop the Pi / disconnect it from WiFi; trigger the sensor. Expected: crossing still flashes normally. (Review Focus: Pi/WiFi down.)
- [ ] **Step 5: Commit** — `git commit -m "feat(crossing): non-blocking flashing-red state machine"`.

### Task 4: node3 signal mast (red when train present)

**Files:** Modify `src/main.cpp` (`updateCrossing()` signal drive, guarded by `#if HAS_SIGNAL`).

**Interfaces:** Consumes `gXingState`, `setChannel()`.

- [ ] **Step 1:** At the end of `updateCrossing()`, `#if HAS_SIGNAL`: set `bool trainPresent = (gXingState != XING_IDLE); setChannel(SIG_RED_CH, trainPresent); setChannel(SIG_GREEN_CH, !trainPresent);`.
- [ ] **Step 2: Build + hardware (node3).** `~/.pio-venv/bin/pio run -e node3 -t upload …`; trigger the crossing. Expected: signal shows RED (ch2) while flashing/clearing, GREEN (ch3) when idle.
- [ ] **Step 3: Commit** — `git commit -m "feat(crossing): node3 red/green signal mast follows crossing"`.

### Task 5: Owned-channel protection + status reporting

**Files:** Modify `src/main.cpp` (`/api/led` router in the `onNotFound`/`/api/led` handlers; `/api/status` JSON).

**Interfaces:** Produces `bool isOwnedChannel(int ch);` — true for `XING_CH_A/B` on crossing nodes and `SIG_RED_CH/GREEN_CH` on node3.

- [ ] **Step 1:** Implement `isOwnedChannel(int)` (compile-time-guarded membership). In the `POST /api/led/<n>/<state>` router, after range-check, if `isOwnedChannel(n)` → `request->send(409, "application/json", "{\"error\":\"channel owned by crossing/signal\"}")` and return.
- [ ] **Step 2:** Extend `GET /api/status`: `#if IS_CROSSING_NODE` add nested `crossing` = {`occupied` (bool), `state` (0/1/2), `distance_cm` (float), `flashing` (bool = state!=IDLE)}; `#if HAS_SIGNAL` add `signal` = {`red` (bool)}.
- [ ] **Step 3: Build + API check.** Flash node3; `curl -s --max-time 5 -X POST http://192.168.0.253/api/led/0/on` → Expected `409`. `curl -s http://192.168.0.253/api/led/4/on` style lighting write still works. `curl -s http://192.168.0.253/api/status | python3 -m json.tool` shows `crossing` + `signal`. (Review Focus: owned-channel write.)
- [ ] **Step 4: Commit** — `git commit -m "feat(crossing): reject owned-channel writes; report crossing/signal in /api/status"`.

### Task 6: Docs + full-fleet build + acceptance

**Files:** Modify `CHECKPOINT.md`.

- [ ] **Step 1:** Update `CHECKPOINT.md`: node2/node3 now run autonomous crossings (reed+HC-SR04, flashing red; node3 signal mast + house lights); note the owned-channel rule, the sensor pins/divider, and the cross-repo Pi follow-ups (drop `crossing1`, stop CPX flash for these zones, keep Servo 1). Add a changelog entry.
- [ ] **Step 2: Full build-gate.** `~/.pio-venv/bin/pio run -e node1 -e node2 -e node3 -e node4 -e node5`. Expected: all SUCCESS.
- [ ] **Step 3: Acceptance on hardware.** node2 + node3: train detected → flashing red + (node3) RED signal; clears after ~3 s → off + GREEN; survives Pi/WiFi down; `/api/status` reports state; owned-channel writes rejected; node1 confirmed unchanged (display cycles, all 6 channels Pi-drivable).
- [ ] **Step 4: Commit** — `git commit -m "docs(crossing): record autonomous crossing on node2/node3"`.

---

## Notes for the executor

- **No host unit tests** in this project — each task's automated gate is the PlatformIO build; behavioural gates are on-hardware (serial via pyserial, curl). Don't scaffold a test framework (YAGNI).
- **GPIO2 is a boot strap pin:** the reed on GPIO2 should read high at power-on (no magnet parked on it); document in wiring, don't code around it.
- **HC-SR04 ECHO must go through the 1 kΩ/2 kΩ divider** before GPIO21 (3.3 V) — hardware, not firmware.
- Commits are **GPG-signed**; if signing fails ("No passphrase"), ask the user to unlock (`echo test | gpg --clearsign`) then retry — never `--no-gpg-sign`.
