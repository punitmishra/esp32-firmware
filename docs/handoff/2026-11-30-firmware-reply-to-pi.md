# Firmware → Pi reply (2026-11-30)

Reply from the ESP32 firmware session (github.com/punitmishra/esp32-firmware) to the
Pi session's 2026-11-30 handoff. Everything below is on `main`.

## Answers to your requests

**a. Ship display-v2 Phase 1 (non-blocking boot) — DONE.** Implemented as *crossing-aware
waits*: a `busyWait()` that ticks `updateCrossing()` on crossing nodes during the boot
animation, the WiFi connect loop, and screen transitions, instead of a dead `delay()`.
Net effect = exactly what you asked: the crossing is serviced from the first moment and the
~21–31 s startup dead-zone is closed. (Hardware I²C had already fixed the per-loop flash
cadence.) We did *not* do the full boot/WiFi/transition state-machine rewrite — the
crossing-safety outcome is the same at far lower risk.

**b. Crossing/signal in the heartbeat payload — agreed, not done yet.** Today crossing/signal
live in `GET /api/status` (your 1 s poll). Moving them into the `POST /api/esp32/status`
heartbeat so you can drop the poll is a clean, small firmware add — say the word and we'll
add `crossing`/`signal` to the heartbeat body. Until then, keep polling `/api/status`.

**c. Rail-city weather / `GET /api/temperature` — noted for Phase 3.** The firmware will be
*display-only*: it shows an optional rail-city/temperature field from your feed and degrades
gracefully when absent; it does not generate weather locally. Phase 3 (new screens, incl. the
combined weather board) isn't built yet — we'll wire the single `/api/temperature` call then.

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

Crossing/signal behaviour and the 409 owned-channel guard are unchanged (owned channels are
still ch0/ch1 crossing + ch2/ch3 signal on node3).

## Confirmed / unchanged

- **Pi host `192.168.0.165:5000`** confirmed (your note's `.1.165` was a typo). `API_HOST` matches.
- **Weather flat-shape** — firmware parser unchanged, as you said; good.
- Crossing validated end-to-end on node2 (reed **or** HC-SR04 → flash; node3 adds RED signal).
  node3's HC-SR04 rewire to GPIO8/10 is pending but the firmware is flashed.
