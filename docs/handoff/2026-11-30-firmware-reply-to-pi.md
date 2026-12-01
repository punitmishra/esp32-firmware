# Firmware → Pi reply (2026-11-30)

Reply from the ESP32 firmware session (github.com/punitmishra/esp32-firmware) to the
Pi session's 2026-11-30 handoff. Everything below is on `main`.

## Update — later 2026-11-30 (read this first)

Since the reply below, the ESP32 side finished **RailCommand display v2** and added a
**canonical wiring diagram**. What affects the Pi:

- **Heartbeat now carries crossing/signal** (this is request **b**, now DONE). `POST
  /api/esp32/status` includes the `crossing` object (and `signal` on node3) every ~5 s, so you
  can **drop the 1 s `/api/status` poll** for crossing state. They remain in `GET /api/status` too.
- **The rest of v2 is display-only** — new screens (crossing-status, combined weather board), a
  top status strip, hero-font numerals, and a code cleanup. **No Pi-facing change** beyond the
  heartbeat and the exact channel map below.
- **Canonical wiring diagram:** `docs/wiring/railcommand-wiring.html` (open in a browser) — the
  authoritative per-node GPIO/channel map, built from `src/main.cpp`. **Please regenerate the SVG
  wiring diagrams in `pi-railroad-control` from this** so the two repos agree.

### Exact LED-channel contract (authoritative — supersedes the table lower down)

`led_count` and valid `POST /api/led/<n>` indices; **owned** channels return **409** (the firmware
drives them itself):

| Node | `led_count` | Pi-drivable via `/api/led` | Owned → 409 |
|------|-------------|----------------------------|-------------|
| node1 | 6 | ch0–5 (all) | none |
| node2 | 5 | **ch2, ch3, ch4** (3 site lights) | ch0, ch1 (crossing reds) |
| node3 | 5 | **ch4 only** (1 house light) | ch0, ch1 (crossing) + ch2, ch3 (signal R/G) |
| node4 | 6 | ch0–5 (all) | none |
| node5 | 6 | ch0–5 (all) | none |

So on **node3** the Pi drives exactly one channel (ch4); ch0–ch3 belong to the autonomous crossing
+ signal. On **node2**, ch0/ch1 are owned and ch2–ch4 are yours. Per-channel GPIO numbers are in the
wiring diagram.

**Firmware state:** v2 feature-complete on `main`; a full reflash of all 5 nodes + soldering with
extension leads is underway.

## Answers to your requests

**a. Ship display-v2 Phase 1 (non-blocking boot) — DONE.** Implemented as *crossing-aware
waits*: a `busyWait()` that ticks `updateCrossing()` on crossing nodes during the boot
animation, the WiFi connect loop, and screen transitions, instead of a dead `delay()`.
Net effect = exactly what you asked: the crossing is serviced from the first moment and the
~21–31 s startup dead-zone is closed. (Hardware I²C had already fixed the per-loop flash
cadence.) We did *not* do the full boot/WiFi/transition state-machine rewrite — the
crossing-safety outcome is the same at far lower risk.

**b. Crossing/signal in the heartbeat payload — DONE.** `POST /api/esp32/status` now carries the
`crossing` object (and `signal` on node3) every ~5 s, so you can drop the 1 s `/api/status` poll
for crossing state. They remain in `GET /api/status` as well. (See the update section at the top.)

**c. Rail-city weather / `GET /api/temperature` — display slot shipped (Phase 3).** The combined
weather board is now in the firmware, **display-only**: it renders optional `city_*` fields from
your weather payload and degrades gracefully when they're absent; it never generates weather
locally. Providing the data is still your side — send e.g. `city_condition` / `city_temp` in the
weather payload and the firmware will show it. (There is **no** `/api/temperature` consumer in the firmware yet — a dedicated temperature fetch would be future firmware work.)

**d. node5 stays at `.249`.** Confirmed on our side (it's the /24-broadcast fix — `.255` is
unusable). We won't move it.

**CPX 8 deferred sounds / `.mpy` heap:** that's a CircuitPython/SAMD21 concern in the CPX
firmware (your repo) — the ESP32 (a different MCU) has no bearing on the CPX `.mpy` size or
boot heap, and the `/SEQ:...` idea is a CPX-firmware change. Nothing for the ESP32 side here.

## ⚠️ New node-contract changes you must handle (crossing nodes node2 & node3 only)

The HC-SR04 could not run on GPIO20/21 (they're the ESP32-C3 **UART0 serial pins**, not usable
as plain GPIO). It's been moved, which costs two pins on crossing nodes:

| Change | Detail |
|---|---|
| HC-SR04 pins | **TRIG=GPIO8, ECHO=GPIO10** (was 20/21) — firmware-internal, no Pi impact except the two below |
| **LED channel count** | node2/node3 now expose **`led_count: 5`** (was 6). `GET /api/status` `leds` is a 5-element array; **`POST /api/led/<n>` valid `n` is 0–4** — driving index 5 returns 400. **Update your registry/dashboard for node2 & node3 to 5 channels** (node2 drops one construction light, node3 one house light). node1/4/5 are unchanged at 6. |
| Status LED | node2/node3 have no onboard status LED (GPIO8 is TRIG now) — cosmetic, no Pi impact |

Crossing/signal behaviour and the 409 owned-channel guard are unchanged. **For the exact
drivable/owned channel indices per node, use the authoritative table in the update section at the
top** (node2 owns ch0/ch1; node3 owns ch0/ch1 + ch2/ch3).

## Confirmed / unchanged

- **Pi host `192.168.0.165:5000`** confirmed (your note's `.1.165` was a typo). `API_HOST` matches.
- **Weather flat-shape** — firmware parser unchanged, as you said; good.
- Crossing validated end-to-end on node2 (reed **or** HC-SR04 → flash; node3 adds RED signal).
  node3's HC-SR04 rewire to GPIO8/10 is pending but the firmware is flashed.
