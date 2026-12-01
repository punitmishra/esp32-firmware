# RailCommand ESP32 Display Node

A sleek OLED display node for model railroad control systems. Features real-time train status, schedules, news headlines, and weather updates with smooth animations.

```
    ___       _ __  ______                                         __
   / _ \___ _(_) / / ___/__  __ _  __ _  ___ ____  ___  ___  ___ _/ /
  / , _/ _ `/ / / / /__/ _ \/  ' \/  ' \/ _ `/ _ \/ _ \/ _ \/ _ `/ /
 /_/|_|\_,_/_/_/  \___/\___/_/_/_/_/_/_/\_,_/_//_/\___/\___/\_,_/_/

              ESP32-C3 Display Node v2
```

## Features

- **7 core auto-cycling screens** (plus a Crossing screen on crossing nodes, and a Rail-City weather screen when the Pi sends city weather) with smooth slide-in transitions
- **Animated Boot Sequence** - Train animation with smoke puffs
- **Real-time Updates** via WebSocket
- **Live News** from BBC World News RSS feed
- **Live Weather** from wttr.in API
- **BLE Configuration** - Setup WiFi via Bluetooth
- **Async HTTP API** - Non-blocking on-device server (ESPAsyncWebServer) for config, status, and LED control

## Hardware Requirements

| Component | Specification |
|-----------|---------------|
| Board | ESP32-C3 SuperMini |
| Display | SSD1306 OLED 128x64 |
| Visible Area | 72x40 pixels |

### Wiring

```
ESP32-C3          OLED Display
---------         ------------
GPIO5 ─────────── SDA
GPIO6 ─────────── SCL
3.3V  ─────────── VCC
GND   ─────────── GND

Button: GPIO9 (BOOT) - Manual screen cycle
LED:    GPIO8 - Status indicator
```

This is just the OLED. For the **complete per-node wiring** — the 6 house-LED
drivers, the crossing nodes' reed + HC-SR04 (with the 1k/2k echo divider) and
node 3's signal mast — see the full diagram at
[`docs/wiring/railcommand-wiring.html`](docs/wiring/railcommand-wiring.html)
(GPIO map + solder schematics + extension-lead callouts; open in a browser).

## Quick Start

### 1. Install PlatformIO

```bash
pip3 install platformio
```

> If your system `python3` has no `platformio` module (e.g. a very new
> Python), install it in a venv instead:
> `python3.11 -m venv ~/.pio-venv && ~/.pio-venv/bin/pip install platformio`,
> then call `~/.pio-venv/bin/pio ...`.

### 2. Configure API Server IP

Edit `src/main.cpp`:

```cpp
#define API_HOST "192.168.0.165"  // Pi running the Rust train-controller
#define API_PORT 5000
```

### 3. Build & Upload

```bash
cd esp32-firmware
pio run -t upload -e node1   # or node2 / node3 — see CHECKPOINT.md
```

### 4. Configure WiFi

**First Boot:**
1. Connect to WiFi: `RailCmd-Node-<N>` (e.g. `RailCmd-Node-1`; password: `12345678`)
2. Open http://192.168.4.1
3. Enter your WiFi credentials and save
4. Device reboots and connects to your network

### 5. Start API Server

```bash
cd railcommand-api
pip3 install -r requirements.txt
python3 app.py
```

Dashboard: http://YOUR_SERVER_IP:5000

## Display Screens

| Screen | Duration | Content |
|--------|----------|---------|
| WiFi | 4s | IP address, connection status |
| Bluetooth | 4s | Device name, paired count |
| Trains | 4s | Active trains (speed/direction) |
| Schedule | 4s | Departure times, platforms |
| Stats | 4s | Memory usage, uptime (on-screen title "Uptime") |
| News | 6s | BBC headlines (scrolling) |
| Weather | 6s | Temperature, humidity |

**Button:** Press GPIO9 (BOOT) to manually skip to next screen.

## Screen Layout

All screens use consistent positioning (Y offsets from visible area top):
- Icon: Y+2 (centered horizontally)
- Title: Y+24
- Content Line 1: Y+32
- Content Line 2: Y+40 (nothing draws below this — the visible band ends at Y+40)

```
┌──────────────────────────────────────┐
│           [ICON]                     │  Y+2
│           Title                      │  Y+24
│         Content Line 1               │  Y+32
│         Content Line 2               │  Y+40
└──────────────────────────────────────┘
        72px wide, 40px tall
```

**Display Coordinates:**
- Total display: 128x64 pixels
- Visible area: 72x40 pixels (offset X=30, Y=12)
- Center formula: `X + 36 - ICON_WIDTH/2`

## Node HTTP API (on-device, port 80)

Each node runs an **async** HTTP server (ESPAsyncWebServer) on port 80, alongside
a WebSocket server on port 81 (`/ws`). The HTTP routes:

| Route | Method | Purpose |
|-------|--------|---------|
| `/` | GET | WiFi config page |
| `/save` | POST | Save WiFi credentials, then reboots |
| `/api/status` | GET | Device info + LED state array |
| `/api/trains` | GET | Last-fetched train data (cached) |
| `/api/led` | GET | `{"leds":[bool x led_count]}` — 6 on nodes 1/4/5, 5 on crossing 2/3 |
| `/api/led/<n>/<on\|off>` | POST | Drive one LED (n 0–5 on 1/4/5, 0–4 on 2/3; owned crossing/signal channels → 409) |
| `/reboot` | GET | Reboot this node |

The server runs on the AsyncTCP task, independent of the main `loop()`, so it
stays responsive even while the node is doing blocking fetches from the Pi.
`/save` and `/reboot` defer the actual `ESP.restart()` to `loop()` so the HTTP
response flushes first. See `CHECKPOINT.md` for the full multi-node setup, GPIO
map, and the Pi-side API.

## API Server

> **Note:** this section describes an earlier single-node Flask setup. The
> current system is 5 nodes (3 display + 2 headless LED) talking to a Raspberry
> Pi running the Rust `train-controller`; see `CHECKPOINT.md` for the up-to-date
> topology, IPs, and endpoints.

### Endpoints

| Endpoint | Method | Description |
|----------|--------|-------------|
| `/` | GET | Web dashboard with train controls |
| `/ws` | WebSocket | Real-time ESP32 connection |
| `/api/trains` | GET | Get all trains |
| `/api/trains/<id>` | POST | Control train speed/direction |
| `/api/trains/all/stop` | POST | Emergency stop all |
| `/api/schedule` | GET | Departure schedule |
| `/api/news` | GET/POST | News headlines |
| `/api/weather` | GET/POST | Weather data |
| `/api/nodes` | GET | Connected ESP32 nodes |

### WebSocket Messages

**Server → ESP32:**
```json
{"type": "train_update", "trains": [{"name": "Express", "speed": 50, "direction": "forward"}]}
{"type": "schedule_update", "schedule": [{"time": "10:30", "dest": "Central", "platform": 1}]}
{"type": "news_update", "news": [{"headline": "...", "source": "BBC News"}]}
{"type": "weather_update", "condition": "clear", "temp": 20, "humidity": 65}
{"type": "command", "cmd": "reboot"}
```

**ESP32 → Server:**
```json
{"type": "register", "device": "RailCmd-Node-3", "ip": "192.168.0.253"}
```

## Project Structure

```
esp32-firmware/
├── platformio.ini      # PlatformIO configuration
├── src/
│   └── main.cpp        # Main firmware (~1700 lines)
├── README.md           # This file
└── CHECKPOINT.md       # Development notes

railcommand-api/
├── app.py              # Flask API + WebSocket server
└── requirements.txt    # Python dependencies
```

## Customization

### Adding New Screens

1. Create draw function:
```cpp
void drawMyScreen() {
  u8g2.drawXBMP(X + 36 - ICON_W/2, Y + 5, ICON_W, ICON_H, my_icon);
  u8g2.setFont(u8g2_font_6x10_tr);
  drawCentered(Y + 23, "My Screen", 6);
  // ... content
}
```

2. Add a `Screen{}` entry to the `SCREENS[]` registry (draw fn, name, icon,
   dwell, optional `enabled()`) — `SCREEN_COUNT` updates automatically

### Custom Icons

Icons use XBM format. Create with image editor, export as C array:

```cpp
#define ICON_MY_W 10
#define ICON_MY_H 10
static const unsigned char icon_my[] PROGMEM = {
  // XBM bytes here
};
```

## Troubleshooting

### Display Issues
- **Nothing shows:** Check wiring SDA→GPIO5, SCL→GPIO6
- **Garbled display:** Verify I2C address (0x3C default)
- **Content clipped:** Adjust X/Y offsets for your display

### Connection Issues
- **WiFi fails:** ESP32-C3 only supports 2.4GHz
- **WebSocket drops:** Check API server is running
- **No train updates:** Verify API_HOST matches server IP
- **Node pings but HTTP API times out:** the HTTP handlers must be async
  (`AsyncWebServerRequest*`) and nothing in `loop()` may block for seconds.
  This was the pre-async failure mode — see `CHECKPOINT.md`.

### Build Errors
```bash
pio pkg update       # Update libraries
pio run -t clean     # Clean build
pio run              # Rebuild
```

## Dependencies

**ESP32 (auto-installed via PlatformIO):**
- U8g2 - OLED display driver
- ArduinoJson - JSON parsing
- ESPAsyncWebServer + AsyncTCP - async HTTP + WebSocket server
- ESP32 BLE Arduino - Bluetooth LE

**Python API Server:**
- Flask, Flask-SocketIO, Flask-CORS
- feedparser (RSS news)
- requests (weather API)

## Data Sources

| Data | Source | Refresh |
|------|--------|---------|
| News | BBC World RSS | 5 min |
| Weather | wttr.in API | 5 min |
| Trains | Local API | Real-time |

## Commands Reference

```bash
# Build and upload
python3 -m platformio run -t upload -e esp32c3

# Monitor serial
python3 -m platformio device monitor

# Start API server
cd railcommand-api && python3 app.py

# Test API
curl http://192.168.0.165:5000/api/trains
curl http://192.168.0.165:5000/api/weather
```

## License

MIT License - Feel free to use and modify.

---

Built with PlatformIO for ESP32-C3 | Part of the RailCommand project
