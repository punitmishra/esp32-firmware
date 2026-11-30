# Design: Autonomous railroad crossings on node2 & node3

**Date:** 2026-11-30
**Repo:** esp32-firmware (ESP32-C3 nodes)
**Status:** awaiting approval

## Intent & why

Make the two railroad crossings run **autonomously on the ESP32 nodes** instead of
through the Pi/CPX. Each crossing node detects its own train locally (reed + HC-SR04)
and drives its flashing-red lights itself, so the crossing is a "safe bet" — it keeps
working even if WiFi or the Pi is down. This also frees the Pi/CPX outputs to drive
motors and servos. node3 additionally takes over the **house red/green signal mast**
and **house lights** from the CPX.

The Pi stays the brain (orchestration, its own OLED); nodes just report state up.

## Scope

**In scope (this change):**
- node2 (Construction) and node3 (House) become **crossing nodes**: local train
  detection + autonomous flashing-red crossing sequence.
- node3 also drives a **red/green signal mast** and **house lights**.
- Non-blocking crossing state machine (coexists with display, WS, heartbeat).
- Report crossing/occupancy/signal state to the Pi via the existing HTTP/WS.
- One firmware for all nodes; crossing behaviour is compile-time per `NODE_ID`.

**Non-goals / out of scope:**
- Crossing **gate (servo)** — stays on CPX/CRICKIT (Servo 1).
- **node4/node5** features (mansion scenery lights, the 2 overpass red/green signals) — later.
- **Pi-side changes** (removing the `crossing1` HC-SR04, stopping the CPX flash) — separate session.
- **Direction sensing** (two approach sensors) — single occupancy model for now.
- **Display nodes pulling CPX/outside temperature** to show on the OLED — adjacent future
  feature (the CPX exposes `cp.temperature`; nodes already fetch weather). Separate, small.

### Target division of labor (the bigger picture this serves)

- **ESP32 nodes:** lighting, autonomous crossings + signal, and info display (weather, and
  later the CPX/outside temperature).
- **CPX (slimmed):** sounds + **gate servos** + **motors** only — the heavy/real-time
  actuation. Lighting/crossing-flash/temp move off it to the nodes.
- **Pi:** the brain — orchestration + its own OLED.

## Constraints

- **Pins (ESP32-C3 SuperMini):** used = 0/1/3/4/7/10 (LED channels), 5/6 (OLED), 8
  (status), 9 (boot). Free = **GPIO2, 20, 21**. Enough for reed (1) + HC-SR04 trig/echo (2).
- **GPIO2 is a boot strap pin** — reed goes there with a minor caveat (should read high at
  boot; reed-to-GND + internal pull-up; low risk on C3, document it).
- **HC-SR04 ECHO is 5 V** → **1 kΩ/2 kΩ divider to 3.3 V** required; sensor needs 5 V supply.
- **Must be non-blocking.** The CPX version used blocking `time.sleep`; on the node the
  crossing must be a `millis()`-based state machine run from `loop()` so it never stalls
  the display, WebSocket, or heartbeat. HC-SR04 pings are throttled with a short echo timeout.
- Async HTTP server already runs on the AsyncTCP task (unaffected).

## Approach (one sensible way)

A compile-time **per-node profile** (extending the existing `#if NODE_ID` block) declares,
per node: whether it's a crossing node, the sensor pins, and the role of each of the 6 LED
channels (crossing / signal-red / signal-green / lighting). Non-crossing nodes (1/4/5) keep
today's behaviour (all 6 channels = Pi-driven lighting).

### LED channel allocation (`HOUSE_PINS[6]` = GPIO 0,1,3,4,7,10)

| ch (GPIO) | node2 (Construction) | node3 (House) |
|-----------|----------------------|---------------|
| 0 (GPIO0) | crossing red A       | crossing red A |
| 1 (GPIO1) | crossing red B       | crossing red B |
| 2 (GPIO3) | construction light   | signal RED |
| 3 (GPIO4) | construction light   | signal GREEN |
| 4 (GPIO7) | construction light   | house light 1 |
| 5 (GPIO10)| construction light   | house light 2 |

"Owned" channels (crossing on both; signal on node3) are driven by the state machine;
`POST /api/led/<n>` to an owned channel is **rejected** (409) so the Pi can't fight the
crossing. Lighting channels stay Pi-controllable exactly as today.

### Sensors (node2 & node3)

| Signal | GPIO | Notes |
|--------|------|-------|
| Reed   | 2    | `INPUT_PULLUP`, active-low when closed (magnet). Strap-pin caveat. |
| HC-SR04 TRIG | 20 | output, 10 µs pulse |
| HC-SR04 ECHO | 21 | input, **via 1 kΩ/2 kΩ divider**; short-timeout `pulseIn` |

`occupied = reed_active OR (0 < distance_cm < OCCUPY_CM)`, with debounce. HC-SR04 pinged
~every 100 ms with a short echo timeout; reed read every loop.

### Crossing state machine (non-blocking, `millis()`)

- **IDLE** — crossing LEDs off. `occupied` → **ACTIVE**.
- **ACTIVE** — alternate crossing red A/B every `FLASH_MS`. `!occupied` → **CLEARING**.
- **CLEARING** — keep flashing; `occupied` again → ACTIVE; clear for `CLEAR_DELAY_MS` → **IDLE** (off).

### node3 signal mast (proposed default — confirm)

Signal follows the crossing: **RED while crossing state ≠ IDLE** (train in section),
**GREEN otherwise**. Overridable via an optional `POST /api/signal/<red|green|auto>`
(default `auto`). *(Assumption to confirm: is "track/junction state → red/green" the right
default, or should the signal be independent?)*

### Reporting (to the Pi, non-blocking)

Extend `GET /api/status` with: `crossing` = {`occupied`, `state`, `distance_cm`,
`flashing`} and (node3) `signal` = {`state`}. Optional `GET /api/crossing`. The crossing
never depends on the Pi being reachable.

## Tunable constants (builder's call, sane defaults)

`FLASH_MS` = 300 (matches CPX), `CLEAR_DELAY_MS` = 3000, `OCCUPY_CM` = 10,
`HC_SR04_PING_MS` = 100, echo timeout ≈ 15 ms, reed debounce ≈ 30 ms.

## Verification (hardware — no host test harness)

1. Flash node2 & node3; trigger reed and HC-SR04 — crossing flashes ~0.3 s alternating;
   clears ~3 s after both read clear.
2. **Autonomy:** power down the Pi / drop WiFi — crossing still runs.
3. node3 signal: RED during active, GREEN when idle (per chosen default).
4. `/api/status` shows crossing/signal state; `/api/led` still drives lighting channels;
   owned-channel writes are rejected.
5. Non-crossing nodes (1/4/5) unchanged; all 5 still build.

## Left to the builder

Exact timing/threshold tuning, the per-`NODE_ID` profile structure, the HC-SR04 read
method (throttled `pulseIn` vs interrupt), and whether to include the `/api/signal` override.

## Cross-repo follow-ups (other sessions, Pi `train-controller`)

- Drop `distances.add("crossing1", 25, 8)` and stop invoking the CPX crossing flash for
  these two zones once the nodes own them. Keep Servo 1 (gate).
- Teach the Pi registry/dashboard about nodes 4-5 and the new node crossing/signal status.
