#include <WiFi.h>
#include <HTTPClient.h>
#include <ESPAsyncWebServer.h>
#include <AsyncTCP.h>
#include <ArduinoJson.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLE2902.h>
#include <Preferences.h>
#include <Wire.h>
#include <U8g2lib.h>

// ============== CONFIGURATION ==============
// Node ID: Set via build flag -DNODE_ID=1 .. -DNODE_ID=5
// Defaults to 1 if not set
#ifndef NODE_ID
#define NODE_ID 1
#endif

// Node names and static IPs. Nodes 1-3 are the display nodes; 4-5 are the
// headless scenery/LED nodes. Static IP = 192.168.0.(250 + NODE_ID), except
// node5 = .249 because 192.168.0.255 is the /24 broadcast address.
#if NODE_ID == 1
  #define NODE_NAME "Node-1"
  #define STATIC_IP_LAST_OCTET 251
#elif NODE_ID == 2
  #define NODE_NAME "Node-2"
  #define STATIC_IP_LAST_OCTET 252
#elif NODE_ID == 3
  #define NODE_NAME "Node-3"
  #define STATIC_IP_LAST_OCTET 253
#elif NODE_ID == 4
  #define NODE_NAME "Node-4"
  #define STATIC_IP_LAST_OCTET 254
#elif NODE_ID == 5
  #define NODE_NAME "Node-5"
  #define STATIC_IP_LAST_OCTET 249   // NOT 255: .255 is the /24 broadcast address
#else
  #define NODE_NAME "Node-X"
  #define STATIC_IP_LAST_OCTET 250
#endif

// ── Crossing profile (per-node, compile-time) ──
// Nodes 2 & 3 are autonomous railroad-crossing nodes: local train detection
// (reed + HC-SR04) drives a flashing-red crossing locally. Node 3 also drives a
// red/green signal mast. Channel numbers are indices into HOUSE_PINS[].
#if NODE_ID == 2 || NODE_ID == 3
  #define IS_CROSSING_NODE 1
  #define XING_CH_A        0     // crossing red A  (HOUSE_PINS[0] = GPIO0)
  #define XING_CH_B        1     // crossing red B  (HOUSE_PINS[1] = GPIO1)
  #define REED_PIN         2     // reed, INPUT_PULLUP, active-low (GPIO2 is a strap pin)
  #define SR04_TRIG_PIN    8     // HC-SR04 trigger  (GPIO20/21 are UART0 serial; GPIO8 was the status LED)
  #define SR04_ECHO_PIN    10    // HC-SR04 echo via 1k/2k divider -> 3.3V  (GPIO10 was LED ch5)
#else
  #define IS_CROSSING_NODE 0
#endif

#if NODE_ID == 3
  #define HAS_SIGNAL   1
  #define SIG_RED_CH   2         // signal RED   (HOUSE_PINS[2] = GPIO3)
  #define SIG_GREEN_CH 3         // signal GREEN (HOUSE_PINS[3] = GPIO4)
#else
  #define HAS_SIGNAL   0
#endif

// Crossing timing / thresholds
#define XING_FLASH_MS        300     // alternate-flash half-period (ms)
#define XING_CLEAR_DELAY_MS  3000    // keep flashing this long after the section clears
#define XING_OCCUPY_CM       10      // HC-SR04 distance under this = train present
#define SR04_PING_MS         100     // min interval between ultrasonic pings
#define SR04_ECHO_TIMEOUT_US 15000   // pulseIn timeout (~2.5 m); 0 => no echo
#define REED_DEBOUNCE_MS     30

#define DEVICE_NAME_PREFIX "RailCmd-"
#define BLE_SERVICE_UUID        "4fafc201-1fb5-459e-8fcc-c5c9c331914b"
#define BLE_CHARACTERISTIC_UUID "beb5483e-36e1-4688-b7f5-ea07361b26a8"

// Network Configuration
#define NETWORK_GATEWAY     "192.168.0.1"
#define NETWORK_SUBNET      "255.255.255.0"
#define NETWORK_DNS         "8.8.8.8"

// API Configuration
//   The Pi runs the Rust train-controller on :5000. Set a DHCP reservation
//   on the router so this stays stable, or edit here and reflash.
#define API_HOST          "192.168.0.165"
#define API_PORT          5000
#define API_UPDATE_INTERVAL 5000   // Send updates every 5 seconds
#define WS_RECONNECT_INTERVAL 5000

// ============== HARDWARE ==============
#define OLED_SDA 5
#define OLED_SCL 6
#define LED_PIN 8
#define BOOT_BTN 9

// Building LED outputs — one 2N3904 driver per pin, drives a scenery LED.
// Six pins free after the I²C + onboard LED + BOOT button. Order matters:
// the index here is what /api/led/<n> addresses and must match the Pi API's
// NODES[].buildings order.
#if IS_CROSSING_NODE
// Crossing nodes repurpose GPIO10 (old LED ch5) as the HC-SR04 ECHO, so they
// drive 5 LED channels instead of 6. (GPIO8, the status LED, becomes TRIG.)
#define HOUSE_LED_COUNT 5
const uint8_t HOUSE_PINS[HOUSE_LED_COUNT] = { 0, 1, 3, 4, 7 };
bool houseLedState[HOUSE_LED_COUNT] = { false, false, false, false, false };
#else
#define HOUSE_LED_COUNT 6
const uint8_t HOUSE_PINS[HOUSE_LED_COUNT] = { 0, 1, 3, 4, 7, 10 };
bool houseLedState[HOUSE_LED_COUNT] = { false, false, false, false, false, false };
#endif

// OLED offsets for 72x40 visible area
const int X = 30;
const int Y = 12;

// ============== CUSTOM ICONS (XBM format) ==============
// WiFi icon 12x10 - cleaner signal arcs
#define ICON_WIFI_W 12
#define ICON_WIFI_H 10
static const unsigned char icon_wifi[] PROGMEM = {
  0xF8, 0x01, 0x06, 0x06, 0xF1, 0x08, 0x0E, 0x07, 0xE0, 0x00, 0x18, 0x01,
  0xE0, 0x00, 0x40, 0x00, 0x60, 0x00, 0x60, 0x00
};

// Bluetooth icon 8x10 - classic B symbol
#define ICON_BLE_W 8
#define ICON_BLE_H 10
static const unsigned char icon_ble[] PROGMEM = {
  0x0C, 0x0A, 0x09, 0x79, 0x3E, 0x1C, 0x3E, 0x79, 0x0A, 0x0C
};

// Train icon 14x9 - locomotive with wheels
#define ICON_TRAIN_W 14
#define ICON_TRAIN_H 9
static const unsigned char icon_train[] PROGMEM = {
  0xC0, 0x01, 0xF0, 0x03, 0xFC, 0x1F, 0xFE, 0x3F, 0xFF, 0x3F, 0xDB, 0x36,
  0xFF, 0x3F, 0x00, 0x00, 0xCC, 0x19
};

// Clock icon 10x10 - round clock with hands
#define ICON_CLOCK_W 10
#define ICON_CLOCK_H 10
static const unsigned char icon_clock[] PROGMEM = {
  0x78, 0x00, 0x86, 0x01, 0x21, 0x02, 0x11, 0x02, 0x19, 0x02, 0xF1, 0x03,
  0x01, 0x02, 0x02, 0x01, 0x86, 0x01, 0x78, 0x00
};

// Stats icon 10x9 - bar chart with trend
#define ICON_STATS_W 10
#define ICON_STATS_H 9
static const unsigned char icon_stats[] PROGMEM = {
  0x00, 0x02, 0x00, 0x03, 0x60, 0x01, 0x60, 0x00, 0x6C, 0x00, 0x6C, 0x00,
  0x6D, 0x00, 0x6D, 0x00, 0xFF, 0x03
};

// Train moving right 8x5
#define ICON_LOCO_W 8
#define ICON_LOCO_H 5
static const unsigned char icon_loco_r[] PROGMEM = {
  0x7E, 0xFF, 0xDB, 0x7E, 0x24
};
// (icon_loco_l removed — this 8px loco bitmap is horizontally symmetric, so the
//  same bytes serve both directions; see drawAnimatedTrain.)

// Smoke puff 4x3
#define ICON_SMOKE_W 4
#define ICON_SMOKE_H 3
static const unsigned char icon_smoke[] PROGMEM = {
  0x06, 0x0F, 0x06
};

// Large train for boot screen 24x12
#define ICON_BOOT_TRAIN_W 24
#define ICON_BOOT_TRAIN_H 12
static const unsigned char icon_boot_train[] PROGMEM = {
  0x00, 0x00, 0x00, 0x00, 0x7E, 0x00, 0x80, 0xFF, 0x00, 0xC0, 0xFF, 0x01,
  0xF0, 0xFF, 0x07, 0xF8, 0xFF, 0x0F, 0xFC, 0xFF, 0x1F, 0xFC, 0xC3, 0x1F,
  0xFC, 0xFF, 0x1F, 0xF8, 0xFF, 0x0F, 0x00, 0x00, 0x00, 0x98, 0xC3, 0x0C
};

// News icon 10x9 - newspaper with lines
#define ICON_NEWS_W 10
#define ICON_NEWS_H 9
static const unsigned char icon_news[] PROGMEM = {
  0xFF, 0x03, 0x01, 0x02, 0xFD, 0x02, 0x01, 0x02, 0xFD, 0x02, 0x01, 0x02,
  0xF5, 0x02, 0x01, 0x02, 0xFF, 0x03
};

// Weather sun icon 11x11 - sun with rays
#define ICON_SUN_W 11
#define ICON_SUN_H 11
static const unsigned char icon_sun[] PROGMEM = {
  0x20, 0x00, 0x20, 0x00, 0x24, 0x01, 0xF8, 0x00, 0xFC, 0x01, 0xFE, 0x03,
  0xFC, 0x01, 0xF8, 0x00, 0x24, 0x01, 0x20, 0x00, 0x20, 0x00
};

// Weather cloud icon 12x8 - fluffy cloud
#define ICON_CLOUD_W 12
#define ICON_CLOUD_H 8
static const unsigned char icon_cloud[] PROGMEM = {
  0x38, 0x00, 0x44, 0x00, 0xC2, 0x01, 0x01, 0x02, 0x01, 0x04, 0xFF, 0x07,
  0x01, 0x04, 0xFE, 0x03
};

// ============== OBJECTS ==============
// Hardware I2C (Wire) — ~20x faster sendBuffer than bit-banged software I2C.
// Fixes the ~21s boot animation and lets node2/3 hold the 300ms crossing flash
// cadence. See docs/superpowers/specs/2026-11-30-display-v2-design.md Phase 4.
U8G2_SSD1306_128X64_NONAME_F_HW_I2C u8g2(U8G2_R0, U8X8_PIN_NONE);

AsyncWebServer server(80);       // HTTP API server on port 80 (async)
AsyncWebServer asyncServer(81);  // WebSocket server on port 81
AsyncWebSocket ws("/ws");        // WebSocket endpoint
HTTPClient http;
Preferences prefs;

// Deferred reboot: async request handlers run on the AsyncTCP task and must
// not block, so /save and /reboot set this and loop() performs the actual
// restart once the HTTP response has had time to flush to the client.
volatile bool pendingRestart = false;
unsigned long restartAt = 0;

// Set by setupOLED()'s I2C probe. These nodes also run on display-less boards;
// when false, all rendering is skipped so the firmware runs clean headless.
bool displayPresent = false;

// ============== FORWARD DECLARATIONS ==============
void saveWiFiCredentials();
void onWsEvent(AsyncWebSocket *server, AsyncWebSocketClient *client, AwsEventType type, void *arg, uint8_t *data, size_t len);
void handleWebSocketMessage(uint8_t* payload, size_t length);
void sendStatusToAPI();
void fetchAllDataHTTP();
void fetchTrainsHTTP();
void fetchWeatherHTTP();
void fetchNewsHTTP();
void fetchScheduleHTTP();
void drawCentered(int y, const char* text, int charWidth);

BLEServer* pServer = nullptr;
BLECharacteristic* pCharacteristic = nullptr;
bool bleClientConnected = false;
int bleClientCount = 0;

// ============== TRAIN DATA STRUCTURES ==============
struct TrainInfo {
  char name[24];
  int speed;
  char direction[12];  // "forward", "reverse", "stopped"
  bool active;
  unsigned long lastUpdate;
};

struct ScheduleEntry {
  char time[8];
  char train[24];
  char destination[24];
  int platform;
};

// Train data storage
TrainInfo trains[4] = {0};
int trainCount = 0;
ScheduleEntry schedule[4] = {0};
int scheduleCount = 0;

// ============== NEWS & WEATHER DATA ==============
struct NewsItem {
  char headline[64];
  char source[16];
};

struct WeatherInfo {
  char condition[16];  // "sunny", "cloudy", "rainy", etc.
  int tempC;
  int humidity;
  char location[20];
};

NewsItem news[3] = {0};
int newsCount = 0;
WeatherInfo weather = {0};
WeatherInfo cityWeather = {0};   // rail-city (in-universe) weather from the Pi — display-only
bool cityWeatherValid = false;   // true once the Pi sends a city_* field

// ============== STATE ==============
String deviceName;
String apSSID;
String apPassword = "12345678";

String staSSID = "";
String staPassword = "";
bool staConnected = false;
String staIP = "";

bool wsConnected = false;
bool apiConnected = false;

int currentScreen = 0;
const int TOTAL_SCREENS = 7;  // WiFi, BLE, Trains, Schedule, Stats, News, Weather

unsigned long lastButtonPress = 0;
unsigned long bootTime = 0;
unsigned long lastApiUpdate = 0;
unsigned long lastHttpPoll = 0;
#define HTTP_POLL_INTERVAL 10000  // Poll HTTP every 10 seconds when WS not connected
unsigned long lastWsReconnect = 0;
unsigned long lastScreenCycle = 0;
const unsigned long SCREEN_CYCLE_INTERVAL = 4000;  // 4 seconds for most screens
const unsigned long NEWS_WEATHER_INTERVAL = 6000;  // 6 seconds for news/weather
int animFrame = 0;

// Crossing state — defined in the crossing section near loop(), declared early
// so sendStatusToAPI(), /api/status, and the crossing screen can all read it.
#if IS_CROSSING_NODE
enum CrossingState { XING_IDLE, XING_ACTIVE, XING_CLEARING };
extern CrossingState gXingState;
extern bool gOccupied;
extern float lastDistanceCm;
extern bool xingPhase;
#endif

// ============== DRAWING HELPERS ==============
void drawSignalBars(int x, int y, int level) {
  for (int i = 0; i < 4; i++) {
    int barHeight = (i + 1) * 2;
    int barX = x + i * 3;
    int barY = y + 8 - barHeight;
    if (i < level) {
      u8g2.drawBox(barX, barY, 2, barHeight);
    } else {
      u8g2.drawFrame(barX, barY, 2, barHeight);
    }
  }
}

void drawProgressBar(int x, int y, int width, int percent) {
  u8g2.drawFrame(x, y, width, 5);
  int fillWidth = (width - 2) * percent / 100;
  if (fillWidth > 0) {
    u8g2.drawBox(x + 1, y + 1, fillWidth, 3);
  }
}

// ============== BLE CALLBACKS ==============
class MyServerCallbacks : public BLEServerCallbacks {
  void onConnect(BLEServer* pServer) {
    bleClientConnected = true;
    bleClientCount++;
#if !IS_CROSSING_NODE
    digitalWrite(LED_PIN, LOW);   // status LED; GPIO8 is the HC-SR04 TRIG on crossing nodes
#endif
    Serial.println("BLE Client Connected");
  }

  void onDisconnect(BLEServer* pServer) {
    bleClientConnected = false;
    if (bleClientCount > 0) bleClientCount--;
#if !IS_CROSSING_NODE
    digitalWrite(LED_PIN, HIGH);
#endif
    Serial.println("BLE Client Disconnected");
    pServer->startAdvertising();
  }
};

class MyCharacteristicCallbacks : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic* pChar) {
    String value = pChar->getValue().c_str();
    Serial.printf("BLE Received: %s\n", value.c_str());

    if (value.indexOf(':') > 0) {
      int sep = value.indexOf(':');
      staSSID = value.substring(0, sep);
      staPassword = value.substring(sep + 1);
      saveWiFiCredentials();
      pChar->setValue("OK:Saved");
      pChar->notify();
    } else if (value == "STATUS") {
      String status = "WiFi:" + (staConnected ? staIP : "OFF") + ",BLE:" + String(bleClientCount);
      pChar->setValue(status.c_str());
      pChar->notify();
    } else if (value == "REBOOT") {
      pChar->setValue("OK:Rebooting");
      pChar->notify();
      delay(500);
      ESP.restart();
    }
  }
};

// ============== WEBSOCKET SERVER HANDLER ==============
void onWsEvent(AsyncWebSocket *server, AsyncWebSocketClient *client, AwsEventType type, void *arg, uint8_t *data, size_t len) {
  switch (type) {
    case WS_EVT_CONNECT:
      Serial.printf("[WS] Client #%u connected from %s\n", client->id(), client->remoteIP().toString().c_str());
      wsConnected = true;
      // Send registration info to the server
      {
        StaticJsonDocument<256> doc;
        doc["type"] = "register";
        doc["device"] = deviceName;
        doc["ip"] = staIP;
        String msg;
        serializeJson(doc, msg);
        client->text(msg);
      }
      break;

    case WS_EVT_DISCONNECT:
      Serial.printf("[WS] Client #%u disconnected\n", client->id());
      wsConnected = (ws.count() > 0);  // Still connected if other clients exist
      break;

    case WS_EVT_DATA:
      {
        AwsFrameInfo *info = (AwsFrameInfo*)arg;
        if (info->final && info->index == 0 && info->len == len && info->opcode == WS_TEXT) {
          data[len] = 0;  // Null terminate
          Serial.printf("[WS] Received: %s\n", (char*)data);
          handleWebSocketMessage(data, len);
        }
      }
      break;

    case WS_EVT_PONG:
      Serial.println("[WS] Pong");
      break;

    case WS_EVT_ERROR:
      Serial.printf("[WS] Error #%u: %s\n", client->id(), (char*)data);
      break;
  }
}

void handleWebSocketMessage(uint8_t* payload, size_t length) {
  StaticJsonDocument<1024> doc;
  DeserializationError error = deserializeJson(doc, payload, length);

  if (error) {
    Serial.printf("[WS] JSON parse error: %s\n", error.c_str());
    return;
  }

  const char* type = doc["type"];
  if (!type) return;

  if (strcmp(type, "train_update") == 0) {
    // Update train data
    JsonArray trainsArray = doc["trains"].as<JsonArray>();
    trainCount = 0;
    for (JsonObject train : trainsArray) {
      if (trainCount >= 4) break;
      strncpy(trains[trainCount].name, train["name"] | "Unknown", sizeof(trains[trainCount].name) - 1);
      trains[trainCount].speed = train["speed"] | 0;
      strncpy(trains[trainCount].direction, train["direction"] | "stopped", sizeof(trains[trainCount].direction) - 1);
      trains[trainCount].active = train["active"] | false;
      trains[trainCount].lastUpdate = millis();
      trainCount++;
    }
    Serial.printf("[WS] Updated %d trains\n", trainCount);
  }
  else if (strcmp(type, "schedule_update") == 0) {
    // Update schedule data
    JsonArray schedArray = doc["schedule"].as<JsonArray>();
    scheduleCount = 0;
    for (JsonObject entry : schedArray) {
      if (scheduleCount >= 4) break;
      strncpy(schedule[scheduleCount].time, entry["time"] | "", sizeof(schedule[scheduleCount].time) - 1);
      strncpy(schedule[scheduleCount].train, entry["train"] | "", sizeof(schedule[scheduleCount].train) - 1);
      strncpy(schedule[scheduleCount].destination, entry["dest"] | "", sizeof(schedule[scheduleCount].destination) - 1);
      schedule[scheduleCount].platform = entry["platform"] | 1;
      scheduleCount++;
    }
    Serial.printf("[WS] Updated %d schedule entries\n", scheduleCount);
  }
  else if (strcmp(type, "news_update") == 0) {
    // Update news data
    JsonArray newsArray = doc["news"].as<JsonArray>();
    newsCount = 0;
    for (JsonObject item : newsArray) {
      if (newsCount >= 3) break;
      strncpy(news[newsCount].headline, item["headline"] | "", sizeof(news[newsCount].headline) - 1);
      strncpy(news[newsCount].source, item["source"] | "", sizeof(news[newsCount].source) - 1);
      newsCount++;
    }
    Serial.printf("[WS] Updated %d news items\n", newsCount);
  }
  else if (strcmp(type, "weather_update") == 0) {
    // Update weather data
    strncpy(weather.condition, doc["condition"] | "unknown", sizeof(weather.condition) - 1);
    weather.tempC = doc["temp"] | 0;
    weather.humidity = doc["humidity"] | 0;
    strncpy(weather.location, doc["location"] | "", sizeof(weather.location) - 1);
    if (doc.containsKey("city_temp") || doc.containsKey("city_condition")) {
      cityWeather.tempC = doc["city_temp"] | 0;
      cityWeather.humidity = doc["city_humidity"] | 0;
      strlcpy(cityWeather.condition, doc["city_condition"] | "clear", sizeof(cityWeather.condition));
      strlcpy(cityWeather.location, doc["city_name"] | "Rail City", sizeof(cityWeather.location));
      cityWeatherValid = true;
    }
    Serial.println("[WS] Updated weather");
  }
  else if (strcmp(type, "command") == 0) {
    const char* cmd = doc["cmd"];
    if (strcmp(cmd, "reboot") == 0) {
      ESP.restart();
    } else if (strcmp(cmd, "screen") == 0) {
      currentScreen = doc["screen"] | 0;
    }
  }
}

// ============== API FUNCTIONS ==============
void sendStatusToAPI() {
  if (!staConnected) return;

  String url = String("http://") + API_HOST + ":" + API_PORT + "/api/esp32/status";

  StaticJsonDocument<768> doc;
  doc["device"] = deviceName;
  doc["ip"] = staIP;
  doc["uptime"] = (millis() - bootTime) / 1000;
  doc["heap_free"] = ESP.getFreeHeap();
  doc["rssi"] = WiFi.RSSI();
  doc["screen"] = currentScreen;
  doc["ble_clients"] = bleClientCount;
  doc["ws_connected"] = wsConnected;

#if IS_CROSSING_NODE
  // Push crossing/signal state in the heartbeat so the Pi can stop polling /api/status.
  JsonObject xing = doc.createNestedObject("crossing");
  xing["occupied"] = gOccupied;
  xing["state"] = (int)gXingState;
  xing["distance_cm"] = lastDistanceCm;
  xing["flashing"] = (gXingState != XING_IDLE);
#endif
#if HAS_SIGNAL
  JsonObject sig = doc.createNestedObject("signal");
  sig["red"] = (gXingState != XING_IDLE);
#endif

  String payload;
  serializeJson(doc, payload);

  http.begin(url);
  http.addHeader("Content-Type", "application/json");
  int httpCode = http.POST(payload);

  if (httpCode > 0) {
    apiConnected = true;
    if (httpCode == HTTP_CODE_OK) {
      String response = http.getString();
      // Could parse response for commands
    }
  } else {
    apiConnected = false;
    Serial.printf("[HTTP] Error: %s\n", http.errorToString(httpCode).c_str());
  }
  http.end();
}

// HTTP polling functions (fallback when WebSocket not working)
void fetchTrainsHTTP() {
  if (!staConnected) return;

  String url = String("http://") + API_HOST + ":" + API_PORT + "/api/trains";
  http.begin(url);
  int httpCode = http.GET();

  if (httpCode == HTTP_CODE_OK) {
    String payload = http.getString();
    StaticJsonDocument<1024> doc;
    if (deserializeJson(doc, payload) == DeserializationError::Ok) {
      JsonArray arr = doc["trains"].as<JsonArray>();
      trainCount = 0;
      for (JsonObject t : arr) {
        if (trainCount >= 4) break;
        strlcpy(trains[trainCount].name, t["name"] | "Train", sizeof(trains[trainCount].name));
        trains[trainCount].speed = t["speed"] | 0;
        strlcpy(trains[trainCount].direction, t["direction"] | "stopped", sizeof(trains[trainCount].direction));
        trains[trainCount].active = t["active"] | false;
        trains[trainCount].lastUpdate = millis();
        trainCount++;
      }
      Serial.printf("[HTTP] Fetched %d trains\n", trainCount);
    }
  }
  http.end();
}

void fetchWeatherHTTP() {
  if (!staConnected) return;

  String url = String("http://") + API_HOST + ":" + API_PORT + "/api/weather";
  http.begin(url);
  int httpCode = http.GET();

  if (httpCode == HTTP_CODE_OK) {
    String payload = http.getString();
    StaticJsonDocument<384> doc;
    if (deserializeJson(doc, payload) == DeserializationError::Ok) {
      strlcpy(weather.condition, doc["condition"] | "unknown", sizeof(weather.condition));
      weather.tempC = doc["temp"] | 0;
      weather.humidity = doc["humidity"] | 0;
      strlcpy(weather.location, doc["location"] | "Unknown", sizeof(weather.location));
      // Optional rail-city (in-universe) weather, provided by the Pi. Display-only.
      if (doc.containsKey("city_temp") || doc.containsKey("city_condition")) {
        cityWeather.tempC = doc["city_temp"] | 0;
        cityWeather.humidity = doc["city_humidity"] | 0;
        strlcpy(cityWeather.condition, doc["city_condition"] | "clear", sizeof(cityWeather.condition));
        strlcpy(cityWeather.location, doc["city_name"] | "Rail City", sizeof(cityWeather.location));
        cityWeatherValid = true;
      }
      Serial.printf("[HTTP] Weather: %d°C, %s\n", weather.tempC, weather.condition);
    }
  }
  http.end();
}

void fetchNewsHTTP() {
  if (!staConnected) return;

  String url = String("http://") + API_HOST + ":" + API_PORT + "/api/news";
  http.begin(url);
  int httpCode = http.GET();

  if (httpCode == HTTP_CODE_OK) {
    String payload = http.getString();
    StaticJsonDocument<1024> doc;
    if (deserializeJson(doc, payload) == DeserializationError::Ok) {
      JsonArray arr = doc["news"].as<JsonArray>();
      newsCount = 0;
      for (JsonObject n : arr) {
        if (newsCount >= 3) break;
        strlcpy(news[newsCount].headline, n["headline"] | "News", sizeof(news[newsCount].headline));
        strlcpy(news[newsCount].source, n["source"] | "Source", sizeof(news[newsCount].source));
        newsCount++;
      }
      Serial.printf("[HTTP] Fetched %d news items\n", newsCount);
    }
  }
  http.end();
}

void fetchScheduleHTTP() {
  if (!staConnected) return;

  String url = String("http://") + API_HOST + ":" + API_PORT + "/api/schedule";
  http.begin(url);
  int httpCode = http.GET();

  if (httpCode == HTTP_CODE_OK) {
    String payload = http.getString();
    StaticJsonDocument<1024> doc;
    if (deserializeJson(doc, payload) == DeserializationError::Ok) {
      JsonArray arr = doc["schedule"].as<JsonArray>();
      scheduleCount = 0;
      for (JsonObject s : arr) {
        if (scheduleCount >= 4) break;
        strlcpy(schedule[scheduleCount].time, s["time"] | "00:00", sizeof(schedule[scheduleCount].time));
        strlcpy(schedule[scheduleCount].train, s["train"] | "Train", sizeof(schedule[scheduleCount].train));
        strlcpy(schedule[scheduleCount].destination, s["dest"] | "Dest", sizeof(schedule[scheduleCount].destination));
        schedule[scheduleCount].platform = s["platform"] | 1;
        scheduleCount++;
      }
      Serial.printf("[HTTP] Fetched %d schedule entries\n", scheduleCount);
    }
  }
  http.end();
}

void fetchAllDataHTTP() {
  fetchTrainsHTTP();
  fetchScheduleHTTP();
  fetchNewsHTTP();
  fetchWeatherHTTP();
}

void setupWebSocketServer() {
  if (!staConnected) return;

  ws.onEvent(onWsEvent);
  asyncServer.addHandler(&ws);
  asyncServer.begin();
  Serial.printf("[WS] WebSocket server started on port 81 at ws://%s:81/ws\n", staIP.c_str());
}

// ============== SETUP FUNCTIONS ==============
#if IS_CROSSING_NODE
void updateCrossing();  // defined in the crossing section below
#endif

// Crossing-aware wait: on crossing nodes, keep servicing the crossing while we
// block (boot animation, WiFi connect, screen transition) so the flasher stays
// live from power-on — this closes the startup dead-zone. On non-crossing nodes
// it is a plain delay(), so their behaviour is unchanged.
static void busyWait(unsigned long ms) {
#if IS_CROSSING_NODE
  unsigned long startMs = millis();
  while (millis() - startMs < ms) { updateCrossing(); delay(2); }
#else
  delay(ms);
#endif
}

void setupOLED() {
  Serial.println("Initializing OLED...");

  // Probe the I2C bus before driving it, so a display-less (or faulted) board
  // runs headless instead of stalling ~0.5s per sendBuffer() on a dead bus
  // (~20s added to boot, sluggish loop()). A single-address ACK is NOT enough:
  // a faulted bus (observed on a board with a bad OLED connection) ACKs at
  // *every* address. So require the panel to ACK at 0x3C AND two known-unused
  // addresses to NACK; a stuck/faulted bus ACKs those too and is treated as
  // "no display". Wire is released immediately so u8g2's software I2C can run.
  Wire.begin(OLED_SDA, OLED_SCL);
  Wire.beginTransmission(0x3C);  // SSD1306 default 7-bit address
  bool ack3C = (Wire.endTransmission() == 0);
  Wire.beginTransmission(0x10);  // unused address — must NACK on a healthy bus
  bool ackBogus1 = (Wire.endTransmission() == 0);
  Wire.beginTransmission(0x55);  // unused address — must NACK on a healthy bus
  bool ackBogus2 = (Wire.endTransmission() == 0);
  Wire.end();
  displayPresent = ack3C && !ackBogus1 && !ackBogus2;

  if (!displayPresent) {
    Serial.printf("No usable OLED (0x3C ack=%d, bus-fault/all-ack=%d) -> running headless\n",
                  ack3C, (ackBogus1 || ackBogus2));
    return;
  }

  // Hardware-I2C path: the HW_I2C u8g2 constructor drives the panel over Wire.
  // Bring Wire up on the OLED pins explicitly first (some cores otherwise
  // re-Wire.begin() with default pins inside u8g2.begin()), then 400kHz.
  // If a module misbehaves at 400kHz, drop to setBusClock(100000) (~5x still).
  Wire.begin(OLED_SDA, OLED_SCL);
  u8g2.setBusClock(400000);
  u8g2.begin();
  u8g2.setContrast(255);
  Serial.println("OLED initialized (hardware I2C @400kHz)");

  // Boot animation - train moving across screen
  for (int i = -30; i <= 80; i += 3) {
    u8g2.clearBuffer();

    // Draw tracks
    u8g2.drawHLine(X, Y + 38, 72);
    u8g2.drawHLine(X, Y + 40, 72);

    // Draw train
    u8g2.drawXBMP(X + i, Y + 26, ICON_BOOT_TRAIN_W, ICON_BOOT_TRAIN_H, icon_boot_train);

    // Smoke puffs
    if (i > 0) {
      int smokeX = X + i - 4;
      if ((i / 3) % 2 == 0) {
        u8g2.drawCircle(smokeX, Y + 24, 2);
        u8g2.drawCircle(smokeX - 6, Y + 22, 3);
      } else {
        u8g2.drawCircle(smokeX - 2, Y + 23, 2);
        u8g2.drawCircle(smokeX - 8, Y + 21, 2);
      }
    }

    u8g2.sendBuffer();
    busyWait(30);
  }

  // Show title with fade-in effect
  for (int frame = 0; frame < 5; frame++) {
    u8g2.clearBuffer();
    u8g2.setFont(u8g2_font_6x10_tr);
    drawCentered(Y + 22, "RailCommand", 6);
    u8g2.setFont(u8g2_font_5x7_tr);
    drawCentered(Y + 33, "v2", 5);

    // Draw decorative lines that grow
    int lineLen = frame * 12;
    u8g2.drawHLine(X + 36 - lineLen/2, Y + 12, lineLen);
    u8g2.drawHLine(X + 36 - lineLen/2, Y + 38, lineLen);

    u8g2.sendBuffer();
    busyWait(80);
  }
  busyWait(600);
}

void setupWiFiAP() {
  // Use NODE_NAME for device identification
  deviceName = String(DEVICE_NAME_PREFIX) + NODE_NAME;
  apSSID = deviceName;

  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(apSSID.c_str(), apPassword.c_str());

  Serial.printf("AP Started: %s\n", apSSID.c_str());
  Serial.printf("AP IP: %s\n", WiFi.softAPIP().toString().c_str());
  Serial.printf("Node ID: %d, Name: %s\n", NODE_ID, NODE_NAME);
}

void setupWiFiStation() {
  prefs.begin("wifi", true);
  staSSID = prefs.getString("ssid", "");
  staPassword = prefs.getString("pass", "");
  prefs.end();

  if (staSSID.length() > 0) {
    Serial.printf("Connecting to: %s\n", staSSID.c_str());

    // Configure static IP based on NODE_ID
    IPAddress staticIP(192, 168, 0, STATIC_IP_LAST_OCTET);
    IPAddress gateway(192, 168, 0, 1);
    IPAddress subnet(255, 255, 255, 0);
    IPAddress dns(8, 8, 8, 8);

    if (!WiFi.config(staticIP, gateway, subnet, dns)) {
      Serial.println("Static IP config failed, using DHCP");
    } else {
      Serial.printf("Static IP configured: 192.168.0.%d\n", STATIC_IP_LAST_OCTET);
    }

    WiFi.begin(staSSID.c_str(), staPassword.c_str());

    int attempts = 0;
    while (WiFi.status() != WL_CONNECTED && attempts < 20) {
      if (displayPresent) {
        u8g2.clearBuffer();

        u8g2.drawXBMP(X + 36 - ICON_WIFI_W/2, Y + 12, ICON_WIFI_W, ICON_WIFI_H, icon_wifi);

        u8g2.setFont(u8g2_font_6x10_tr);
        drawCentered(Y + 30, "Connecting", 6);

        u8g2.setFont(u8g2_font_5x7_tr);
        String dots = "";
        for (int d = 0; d < (attempts % 4); d++) dots += ".";
        drawCentered(Y + 38, dots.c_str(), 5);

        u8g2.drawFrame(X + 10, Y + 41, 52, 5);
        u8g2.drawBox(X + 11, Y + 42, (50 * attempts) / 20, 3);

        u8g2.sendBuffer();
      }

      busyWait(500);
      Serial.print(".");
      attempts++;
    }

    if (WiFi.status() == WL_CONNECTED) {
      staConnected = true;
      staIP = WiFi.localIP().toString();
      Serial.printf("\nConnected! IP: %s\n", staIP.c_str());

      if (displayPresent) {
        u8g2.clearBuffer();
        u8g2.drawXBMP(X + 36 - ICON_WIFI_W/2, Y + 12, ICON_WIFI_W, ICON_WIFI_H, icon_wifi);
        u8g2.setFont(u8g2_font_6x10_tr);
        drawCentered(Y + 30, "Connected!", 6);
        u8g2.setFont(u8g2_font_5x7_tr);
        drawCentered(Y + 40, staIP.c_str(), 5);
        u8g2.sendBuffer();
        busyWait(1000);
      }

      setupWebSocketServer();
      // Fetch initial data via HTTP
      fetchAllDataHTTP();
    } else {
      Serial.println("\nConnection failed");
      if (displayPresent) {
        u8g2.clearBuffer();
        u8g2.setFont(u8g2_font_6x10_tr);
        drawCentered(Y + 30, "Failed", 6);
        u8g2.sendBuffer();
        busyWait(1000);
      }
    }
  }
}

void setupBLE() {
  BLEDevice::init(deviceName.c_str());
  pServer = BLEDevice::createServer();
  pServer->setCallbacks(new MyServerCallbacks());

  BLEService* pService = pServer->createService(BLE_SERVICE_UUID);
  pCharacteristic = pService->createCharacteristic(
    BLE_CHARACTERISTIC_UUID,
    BLECharacteristic::PROPERTY_READ |
    BLECharacteristic::PROPERTY_WRITE |
    BLECharacteristic::PROPERTY_NOTIFY
  );

  pCharacteristic->addDescriptor(new BLE2902());
  pCharacteristic->setCallbacks(new MyCharacteristicCallbacks());
  pCharacteristic->setValue("Ready");

  pService->start();

  BLEAdvertising* pAdvertising = BLEDevice::getAdvertising();
  pAdvertising->addServiceUUID(BLE_SERVICE_UUID);
  pAdvertising->setScanResponse(true);
  pAdvertising->setMinPreferred(0x06);
  BLEDevice::startAdvertising();

  Serial.println("BLE Started");
}

void saveWiFiCredentials() {
  prefs.begin("wifi", false);
  prefs.putString("ssid", staSSID);
  prefs.putString("pass", staPassword);
  prefs.end();
  Serial.println("Credentials saved");
}

// ============== WEB SERVER ==============
String getWebPage() {
  unsigned long uptime = (millis() - bootTime) / 1000;
  char uptimeStr[12];
  snprintf(uptimeStr, sizeof(uptimeStr), "%02lu:%02lu:%02lu", uptime/3600, (uptime%3600)/60, uptime%60);

  int memPercent = 100 - (ESP.getFreeHeap() * 100 / 327680);

  String html = R"(<!DOCTYPE html><html><head>
<meta charset="UTF-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<meta http-equiv="refresh" content="10">
<title>)" + deviceName + R"(</title>
<style>
*{margin:0;padding:0;box-sizing:border-box}
body{font-family:-apple-system,sans-serif;background:#0a0a0f;color:#e8e8f0;padding:20px}
.container{max-width:480px;margin:0 auto}
h1{font-size:1.4em;background:linear-gradient(135deg,#00d4ff,#a855f7);-webkit-background-clip:text;-webkit-text-fill-color:transparent;text-align:center;margin-bottom:8px}
.subtitle{text-align:center;color:#8888aa;font-size:0.85em;margin-bottom:20px}
.card{background:rgba(20,25,40,0.8);border:1px solid rgba(255,255,255,0.08);border-radius:12px;padding:16px;margin-bottom:12px}
.card h2{font-size:1em;margin-bottom:12px;display:flex;align-items:center;gap:8px}
.row{display:flex;justify-content:space-between;padding:8px 0;border-bottom:1px solid rgba(255,255,255,0.05)}
.row:last-child{border:none}
.label{color:#8888aa}
.value{font-family:monospace}
.badge{padding:2px 8px;border-radius:10px;font-size:0.8em}
.online{background:rgba(0,255,136,0.15);color:#00ff88}
.offline{background:rgba(255,68,102,0.15);color:#ff4466}
.waiting{background:rgba(255,170,0,0.15);color:#ffaa00}
input{width:100%;padding:12px;background:rgba(255,255,255,0.05);border:1px solid rgba(255,255,255,0.1);border-radius:8px;color:#e8e8f0;margin-bottom:10px}
button{width:100%;padding:12px;border:none;border-radius:8px;font-weight:600;cursor:pointer}
.btn-primary{background:linear-gradient(135deg,#00d4ff,#0099bb);color:#000}
.btn-danger{background:rgba(255,68,102,0.2);color:#ff4466;border:1px solid rgba(255,68,102,0.3);margin-top:10px}
.train-item{background:rgba(0,212,255,0.1);border-radius:8px;padding:10px;margin-bottom:8px}
.train-name{font-weight:600;color:#00d4ff}
.train-status{display:flex;justify-content:space-between;margin-top:4px;font-size:0.85em;color:#8888aa}
</style></head><body>
<div class="container">
<h1>)" + deviceName + R"(</h1>
<div class="subtitle">RailCommand Node • )" + String(uptimeStr) + R"( uptime</div>

<div class="card">
<h2>📶 Network</h2>
<div class="row"><span class="label">AP</span><span class="value">)" + apSSID + R"(</span></div>
<div class="row"><span class="label">AP IP</span><span class="value">)" + WiFi.softAPIP().toString() + R"(</span></div>
<div class="row"><span class="label">Station</span><span class="badge )" + (staConnected ? "online\">Connected" : "offline\">Disconnected") + R"(</span></div>)" +
(staConnected ? "<div class=\"row\"><span class=\"label\">Station IP</span><span class=\"value\">" + staIP + "</span></div>" : "") + R"(
<div class="row"><span class="label">WebSocket</span><span class="badge )" + (wsConnected ? "online\">Connected" : "waiting\">Disconnected") + R"(</span></div>
</div>

<div class="card">
<h2>🚂 Active Trains</h2>)";

  if (trainCount == 0) {
    html += "<div style=\"color:#8888aa;text-align:center;padding:10px\">No active trains</div>";
  } else {
    for (int i = 0; i < trainCount; i++) {
      if (trains[i].active) {
        html += "<div class=\"train-item\"><div class=\"train-name\">" + String(trains[i].name) + "</div>";
        html += "<div class=\"train-status\"><span>" + String(trains[i].direction) + "</span>";
        html += "<span>" + String(trains[i].speed) + "%</span></div></div>";
      }
    }
  }

  html += R"(</div>

<div class="card">
<h2>⚙️ WiFi Setup</h2>
<form action="/save" method="POST">
<input type="text" name="ssid" placeholder="WiFi Network" value=")" + staSSID + R"(">
<input type="password" name="pass" placeholder="Password">
<button type="submit" class="btn-primary">Save & Connect</button>
</form>
<button onclick="location.href='/reboot'" class="btn-danger">Reboot</button>
</div>

<div class="card">
<h2>📊 System</h2>
<div class="row"><span class="label">Memory</span><span class="value">)" + String(memPercent) + R"(%</span></div>
<div class="row"><span class="label">Free Heap</span><span class="value">)" + String(ESP.getFreeHeap()/1024) + R"( KB</span></div>
<div class="row"><span class="label">BLE Clients</span><span class="value">)" + String(bleClientCount) + R"(</span></div>
</div>
</div></body></html>)";

  return html;
}

// isOwnedChannel() is defined on all nodes (returns false where the crossing
// macros aren't set). The crossing-state externs are declared up near the globals.
bool isOwnedChannel(int ch);

void setupWebServer() {
  server.on("/", HTTP_GET, [](AsyncWebServerRequest *request) {
    request->send(200, "text/html", getWebPage());
  });

  server.on("/save", HTTP_POST, [](AsyncWebServerRequest *request) {
    if (request->hasParam("ssid", true)) staSSID = request->getParam("ssid", true)->value();
    if (request->hasParam("pass", true)) staPassword = request->getParam("pass", true)->value();
    saveWiFiCredentials();
    request->send(200, "text/html", "<html><body style='background:#0a0a0f;color:#fff;display:flex;justify-content:center;align-items:center;height:100vh'><h2>Saved! Rebooting...</h2></body></html>");
    // Reboot from loop() once the response has flushed (see pendingRestart).
    restartAt = millis() + 2000;
    pendingRestart = true;
  });

  server.on("/api/status", HTTP_GET, [](AsyncWebServerRequest *request) {
    StaticJsonDocument<768> doc;
    doc["device"] = deviceName;
    doc["uptime"] = (millis() - bootTime) / 1000;
    doc["heap_free"] = ESP.getFreeHeap();
    doc["wifi_connected"] = staConnected;
    doc["wifi_ip"] = staIP;
    doc["ws_connected"] = wsConnected;
    doc["ble_clients"] = bleClientCount;
    doc["train_count"] = trainCount;
    doc["screen"] = currentScreen;
    doc["led_count"] = HOUSE_LED_COUNT;
    JsonArray leds = doc.createNestedArray("leds");
    for (int i = 0; i < HOUSE_LED_COUNT; i++) leds.add(houseLedState[i]);

#if IS_CROSSING_NODE
    JsonObject xing = doc.createNestedObject("crossing");
    xing["occupied"] = gOccupied;
    xing["state"] = (int)gXingState;
    xing["distance_cm"] = lastDistanceCm;
    xing["flashing"] = (gXingState != XING_IDLE);
#endif
#if HAS_SIGNAL
    JsonObject sig = doc.createNestedObject("signal");
    sig["red"] = (gXingState != XING_IDLE);
#endif

    String json;
    serializeJson(doc, json);
    request->send(200, "application/json", json);
  });

  server.on("/api/trains", HTTP_GET, [](AsyncWebServerRequest *request) {
    StaticJsonDocument<512> doc;
    JsonArray arr = doc.createNestedArray("trains");
    for (int i = 0; i < trainCount; i++) {
      JsonObject t = arr.createNestedObject();
      t["name"] = trains[i].name;
      t["speed"] = trains[i].speed;
      t["direction"] = trains[i].direction;
      t["active"] = trains[i].active;
    }
    String json;
    serializeJson(doc, json);
    request->send(200, "application/json", json);
  });

  // GET /api/led → report all 6 LED states
  server.on("/api/led", HTTP_GET, [](AsyncWebServerRequest *request) {
    // AsyncWebServer prefix-matches, so this route also claims GETs on
    // /api/led/<n>/<state>. Those drive paths are POST-only: a GET to them
    // is method-not-allowed, never a read of the state array.
    if (request->url() != "/api/led") {
      request->send(405, "application/json", "{\"error\":\"method not allowed — POST only\"}");
      return;
    }
    StaticJsonDocument<128> d;
    JsonArray a = d.createNestedArray("leds");
    for (int i = 0; i < HOUSE_LED_COUNT; i++) a.add(houseLedState[i]);
    String j; serializeJson(d, j);
    request->send(200, "application/json", j);
  });

  // POST /api/led/<n>/<on|off> → drive one building LED.
  // AsyncWebServer has no built-in path parameters, so onNotFound() acts as a
  // one-line router for this URL family (everything else falls through to 404).
  server.onNotFound([](AsyncWebServerRequest *request) {
    String uri = request->url();
    // Everything else: honest 404.
    if (!uri.startsWith("/api/led/")) {
      request->send(404, "application/json", "{\"error\":\"not found\"}");
      return;
    }
    // Only POST mutates state — GETs on a non-registered /api/led/ path
    // get a method-not-allowed, never a toggle.
    if (request->method() != HTTP_POST) {
      request->send(405, "application/json", "{\"error\":\"method not allowed — POST only\"}");
      return;
    }
    // Expect "/api/led/<n>/<state>"
    int firstSlash = uri.indexOf('/', 9);
    if (firstSlash < 0) {
      request->send(400, "application/json", "{\"error\":\"expected /api/led/<n>/<state>\"}");
      return;
    }
    String idxStr = uri.substring(9, firstSlash);
    if (idxStr.length() == 0) {
      request->send(400, "application/json", "{\"error\":\"missing led index\"}");
      return;
    }
    // toInt() silently returns 0 on non-numeric input; reject explicitly.
    for (size_t i = 0; i < idxStr.length(); i++) {
      if (!isDigit(idxStr[i])) {
        request->send(400, "application/json", "{\"error\":\"led index must be numeric\"}");
        return;
      }
    }
    int n = idxStr.toInt();
    if (n < 0 || n >= HOUSE_LED_COUNT) {
      request->send(400, "application/json", "{\"error\":\"led index out of range\"}");
      return;
    }
    if (isOwnedChannel(n)) {
      request->send(409, "application/json", "{\"error\":\"channel owned by crossing/signal\"}");
      return;
    }
    String state = uri.substring(firstSlash + 1);
    bool on;
    if      (state == "on"  || state == "1" || state == "true")  on = true;
    else if (state == "off" || state == "0" || state == "false") on = false;
    else { request->send(400, "application/json", "{\"error\":\"state must be on|off\"}"); return; }
    digitalWrite(HOUSE_PINS[n], on ? HIGH : LOW);
    houseLedState[n] = on;
    StaticJsonDocument<96> d;
    d["led"] = n;
    d["on"]  = on;
    String j; serializeJson(d, j);
    request->send(200, "application/json", j);
  });

  server.on("/reboot", HTTP_GET, [](AsyncWebServerRequest *request) {
    request->send(200, "text/plain", "Rebooting...");
    restartAt = millis() + 500;
    pendingRestart = true;
  });

  server.begin();
  Serial.println("Web server started");
}

// ============== ANIMATION HELPERS ==============
void drawAnimatedTrain(int x, int y, bool forward, int speed) {
  // Draw train icon based on direction
  (void)forward;  // symmetric bitmap: same bytes both directions
  u8g2.drawXBMP(x, y, ICON_LOCO_W, ICON_LOCO_H, icon_loco_r);

  // Animated smoke puffs when moving
  if (speed > 0) {
    int smokeOffset = (animFrame / 2) % 8;
    int smokeX = forward ? x - 2 - smokeOffset : x + ICON_LOCO_W + 2 + smokeOffset;
    if ((animFrame / 4) % 2 == 0) {
      u8g2.drawXBMP(smokeX, y - 3, ICON_SMOKE_W, ICON_SMOKE_H, icon_smoke);
    }
  }
}

void drawPulsingDot(int x, int y, bool active) {
  if (active) {
    // Pulsing animation for active connection
    int radius = 2 + ((animFrame / 5) % 2);
    u8g2.drawDisc(x, y, radius);
  } else {
    // Blinking for inactive
    if ((animFrame / 8) % 2 == 0) {
      u8g2.drawCircle(x, y, 2);
    }
  }
}

void drawSpeedBar(int x, int y, int width, int speed) {
  // Background
  u8g2.drawFrame(x, y, width, 4);

  // Fill based on speed
  int fillWidth = (width - 2) * speed / 100;
  if (fillWidth > 0) {
    // Animated fill pattern for active trains
    for (int i = 0; i < fillWidth; i++) {
      if ((i + animFrame / 2) % 3 != 0 || speed < 20) {
        u8g2.drawVLine(x + 1 + i, y + 1, 2);
      }
    }
  }
}

void drawScrollingText(int x, int y, const char* text, int maxWidth) {
  int textLen = strlen(text);
  int textWidth = textLen * 5;  // Width with 5x8 font

  if (textWidth <= maxWidth) {
    u8g2.drawStr(x, y, text);
  } else {
    // Scroll animation
    int scrollOffset = (animFrame / 3) % (textWidth + 20);
    u8g2.setClipWindow(x, 0, x + maxWidth, 64);
    u8g2.drawStr(x - scrollOffset + maxWidth, y, text);
    u8g2.setMaxClipWindow();
  }
}

// ============== DISPLAY SCREENS ==============
// Visible-band row baselines (abs 12-52). Nothing may draw below LINE2_Y=Y+40.
#define ICON_Y   (Y + 2)
#define TITLE_Y  (Y + 24)
#define LINE1_Y  (Y + 32)
#define LINE2_Y  (Y + 40)
#define MSG_Y    (Y + 30)   // single centered message (no second line)
#define BAND_W   72         // visible width

// Center text in the 72px band, measuring the ACTIVE font (charWidth ignored,
// kept for call-site compatibility — fixes misalignment with non-5px fonts).
void drawCentered(int y, const char* text, int charWidth) {
  (void)charWidth;
  int xPos = X + (BAND_W - u8g2.getStrWidth(text)) / 2;
  u8g2.drawStr(xPos, y, text);
}

// Truncate s in place with a trailing ".." so it fits maxPx in the active font.
// Caller's buffer must have room for the two dots (all our call sites do).
void fitEllipsis(char* s, int maxPx) {
  if (u8g2.getStrWidth(s) <= maxPx) return;
  for (int n = strlen(s); n > 1; n--) {
    s[n - 1] = '\0';
    char t[40];
    snprintf(t, sizeof(t), "%s..", s);
    if (u8g2.getStrWidth(t) <= maxPx) { s[n - 1] = '.'; s[n] = '.'; s[n + 1] = '\0'; return; }
  }
}

void drawWiFiScreen() {
  u8g2.drawXBMP(X + 36 - ICON_WIFI_W/2, ICON_Y, ICON_WIFI_W, ICON_WIFI_H, icon_wifi);

  u8g2.setFont(u8g2_font_6x10_tr);
  drawCentered(TITLE_Y, "WiFi", 6);

  u8g2.setFont(u8g2_font_5x7_tr);
  if (staConnected) {
    drawCentered(LINE1_Y, staIP.c_str(), 5);
    drawCentered(LINE2_Y, wsConnected ? "Online" : "Offline", 5);
  } else if (staSSID.length() > 0) {
    String dots = "";
    for (int i = 0; i < (animFrame / 8) % 4; i++) dots += ".";
    drawCentered(MSG_Y, ("Connect" + dots).c_str(), 5);
  } else {
    drawCentered(MSG_Y, "Not setup", 5);
  }
}

void drawBLEScreen() {
  u8g2.drawXBMP(X + 36 - ICON_BLE_W/2, ICON_Y, ICON_BLE_W, ICON_BLE_H, icon_ble);

  u8g2.setFont(u8g2_font_6x10_tr);
  drawCentered(TITLE_Y, "Bluetooth", 6);

  u8g2.setFont(u8g2_font_5x7_tr);
  drawCentered(LINE1_Y, deviceName.substring(8).c_str(), 5);  // strip "RailCmd-" (8 chars)

  if (bleClientConnected) {
    char buf[16];
    snprintf(buf, sizeof(buf), "%d paired", bleClientCount);
    drawCentered(LINE2_Y, buf, 5);
  } else {
    drawCentered(LINE2_Y, "Discoverable", 5);
  }
}

void drawTrainScreen() {
  u8g2.drawXBMP(X + 36 - ICON_TRAIN_W/2, ICON_Y, ICON_TRAIN_W, ICON_TRAIN_H, icon_train);

  u8g2.setFont(u8g2_font_6x10_tr);
  char header[16];
  snprintf(header, sizeof(header), "Trains (%d)", trainCount);
  drawCentered(TITLE_Y, header, 6);

  u8g2.setFont(u8g2_font_5x7_tr);

  if (trainCount == 0) {
    drawCentered(MSG_Y, "No active", 5);
  } else {
    char line[24];
    bool fwd = strcmp(trains[0].direction, "forward") == 0;
    snprintf(line, sizeof(line), "%s %s %d%%", fwd ? ">>" : "<<", trains[0].name, trains[0].speed);
    fitEllipsis(line, BAND_W);
    drawCentered(LINE1_Y, line, 5);

    if (trainCount > 1) {
      fwd = strcmp(trains[1].direction, "forward") == 0;
      snprintf(line, sizeof(line), "%s %s %d%%", fwd ? ">>" : "<<", trains[1].name, trains[1].speed);
      fitEllipsis(line, BAND_W);
      drawCentered(LINE2_Y, line, 5);
    }
  }
}

void drawScheduleScreen() {
  u8g2.drawXBMP(X + 36 - ICON_CLOCK_W/2, ICON_Y, ICON_CLOCK_W, ICON_CLOCK_H, icon_clock);

  u8g2.setFont(u8g2_font_6x10_tr);
  drawCentered(TITLE_Y, "Schedule", 6);

  u8g2.setFont(u8g2_font_5x7_tr);

  if (scheduleCount == 0) {
    drawCentered(MSG_Y, "No departures", 5);
  } else {
    int idx = (millis() / 4000) % scheduleCount;  // rotate through all entries
    char line[24];
    snprintf(line, sizeof(line), "%s %s", schedule[idx].time, schedule[idx].destination);
    fitEllipsis(line, BAND_W);
    drawCentered(LINE1_Y, line, 5);

    snprintf(line, sizeof(line), "Plat %d  (%d/%d)", schedule[idx].platform, idx + 1, scheduleCount);
    drawCentered(LINE2_Y, line, 5);
  }
}

void drawStatsScreen() {
  u8g2.drawXBMP(X + 36 - ICON_STATS_W/2, ICON_Y, ICON_STATS_W, ICON_STATS_H, icon_stats);

  u8g2.setFont(u8g2_font_6x10_tr);
  drawCentered(TITLE_Y, "System", 6);

  u8g2.setFont(u8g2_font_5x7_tr);

  int memPercent = 100 - (ESP.getFreeHeap() * 100 / 327680);
  char buf[20];
  snprintf(buf, sizeof(buf), "Memory: %d%%", memPercent);
  drawCentered(LINE1_Y, buf, 5);

  unsigned long up = (millis() - bootTime) / 1000;
  snprintf(buf, sizeof(buf), "Up %02lu:%02lu:%02lu", up/3600, (up%3600)/60, up%60);
  drawCentered(LINE2_Y, buf, 5);
}

void drawNewsScreen() {
  u8g2.drawXBMP(X + 36 - ICON_NEWS_W/2, ICON_Y, ICON_NEWS_W, ICON_NEWS_H, icon_news);

  u8g2.setFont(u8g2_font_6x10_tr);
  drawCentered(TITLE_Y, "News", 6);

  u8g2.setFont(u8g2_font_5x7_tr);
  if (newsCount == 0) {
    drawCentered(MSG_Y, "No headlines", 5);
  } else {
    int newsIdx = (millis() / 4000) % newsCount;
    int w = u8g2.getStrWidth(news[newsIdx].headline);
    if (w <= BAND_W) {
      drawCentered(LINE1_Y, news[newsIdx].headline, 5);
    } else {
      int totalScroll = w - BAND_W;
      int scrollPx = (animFrame * 2) % (totalScroll + 60);
      int offset = scrollPx > 30 ? scrollPx - 30 : 0;
      if (offset > totalScroll) offset = totalScroll;
      u8g2.setClipWindow(X + 1, LINE1_Y - 7, X + 71, LINE1_Y + 2);
      u8g2.drawStr(X + 1 - offset, LINE1_Y, news[newsIdx].headline);
      u8g2.setMaxClipWindow();
    }
    drawCentered(LINE2_Y, news[newsIdx].source, 5);
  }
}

void drawWeatherScreen() {
  bool isSunny = (strcmp(weather.condition, "sunny") == 0 ||
                  strcmp(weather.condition, "clear") == 0 ||
                  strstr(weather.condition, "sun") != NULL);

  if (isSunny) {
    u8g2.drawXBMP(X + 36 - ICON_SUN_W/2, ICON_Y, ICON_SUN_W, ICON_SUN_H, icon_sun);
  } else {
    u8g2.drawXBMP(X + 36 - ICON_CLOUD_W/2, ICON_Y, ICON_CLOUD_W, ICON_CLOUD_H, icon_cloud);
  }

  u8g2.setFont(u8g2_font_6x10_tr);
  // 2e: render the fetched location (previously never drawn); fall back to "Weather".
  drawCentered(TITLE_Y, weather.location[0] ? weather.location : "Weather", 6);

  u8g2.setFont(u8g2_font_5x7_tr);

  if (weather.tempC == 0 && weather.humidity == 0 && strcmp(weather.condition, "unknown") == 0) {
    drawCentered(MSG_Y, "Loading...", 5);
  } else {
    char buf[20];
    snprintf(buf, sizeof(buf), "%dC  %d%%", weather.tempC, weather.humidity);
    drawCentered(LINE1_Y, buf, 5);
    drawCentered(LINE2_Y, weather.condition, 5);
  }
}

#if IS_CROSSING_NODE
// --- v2 Phase 3b: crossing status screen. Read-only on the crossing globals;
// never calls or gates updateCrossing(). ---
void drawCrossingScreen() {
  bool active = (gXingState != XING_IDLE);
  u8g2.setFont(u8g2_font_6x10_tr);
  if (active) {
    if (xingPhase) {                       // flashing banner synced to the flasher
      u8g2.drawBox(X, Y + 1, BAND_W, 13);
      u8g2.setDrawColor(0);
      drawCentered(Y + 11, "TRAIN", 6);
      u8g2.setDrawColor(1);
    } else {
      drawCentered(Y + 11, "TRAIN", 6);
    }
    drawCentered(TITLE_Y, "IN SECTION", 6);
  } else {
    drawCentered(Y + 11, "Crossing", 6);
    drawCentered(TITLE_Y, "clear", 6);
  }
  u8g2.setFont(u8g2_font_5x7_tr);
  char buf[16];
  if (lastDistanceCm >= 0.0f) snprintf(buf, sizeof(buf), "%d cm", (int)lastDistanceCm);
  else                        snprintf(buf, sizeof(buf), "no echo");
  drawCentered(LINE1_Y, buf, 5);
  int pct = 0;                             // distance bar: full when close, empty >=40cm
  if (lastDistanceCm >= 2.0f) { int d = (int)lastDistanceCm; pct = d >= 40 ? 0 : (100 - d * 100 / 40); }
  drawProgressBar(X + 8, Y + 34, BAND_W - 16, pct);
#if HAS_SIGNAL
  if (active) u8g2.drawDisc(X + BAND_W - 5, Y + 6, 3);   // filled = RED
  else        u8g2.drawCircle(X + BAND_W - 5, Y + 6, 3); // hollow = GREEN
#endif
}
bool crossingScreenEnabled() { return true; }
#endif

// --- v2 Phase 3c: rail-city (in-universe) weather. Pi-provided, display-only. ---
void drawCityWeatherScreen() {
  u8g2.drawXBMP(X + 36 - ICON_CLOUD_W/2, ICON_Y, ICON_CLOUD_W, ICON_CLOUD_H, icon_cloud);
  u8g2.setFont(u8g2_font_6x10_tr);
  drawCentered(TITLE_Y, cityWeather.location[0] ? cityWeather.location : "Rail City", 6);
  u8g2.setFont(u8g2_font_5x7_tr);
  char buf[20];
  snprintf(buf, sizeof(buf), "%dC  %d%%", cityWeather.tempC, cityWeather.humidity);
  drawCentered(LINE1_Y, buf, 5);
  drawCentered(LINE2_Y, cityWeather.condition[0] ? cityWeather.condition : "clear", 5);
}
bool cityWeatherEnabled() { return cityWeatherValid; }

// --- v2 Phase 3a: screen registry. Indices 0-6 are FROZEN (the Pi sets
// currentScreen 0-6 over WS and reads it back); appended screens (>=7) are
// cycled locally only when enabled() returns true, never set by the Pi. ---
struct Screen {
  void (*draw)();
  const char* name;
  const unsigned char* icon;
  uint8_t iconW, iconH;
  unsigned long dwellMs;
  bool (*enabled)();   // nullptr => always enabled
};

const Screen SCREENS[] = {
  { drawWiFiScreen,     "WiFi",     icon_wifi,  ICON_WIFI_W,  ICON_WIFI_H,  SCREEN_CYCLE_INTERVAL, nullptr },
  { drawBLEScreen,      "BLE",      icon_ble,   ICON_BLE_W,   ICON_BLE_H,   SCREEN_CYCLE_INTERVAL, nullptr },
  { drawTrainScreen,    "Trains",   icon_train, ICON_TRAIN_W, ICON_TRAIN_H, SCREEN_CYCLE_INTERVAL, nullptr },
  { drawScheduleScreen, "Schedule", icon_clock, ICON_CLOCK_W, ICON_CLOCK_H, SCREEN_CYCLE_INTERVAL, nullptr },
  { drawStatsScreen,    "Stats",    icon_stats, ICON_STATS_W, ICON_STATS_H, SCREEN_CYCLE_INTERVAL, nullptr },
  { drawNewsScreen,     "News",     icon_news,  ICON_NEWS_W,  ICON_NEWS_H,  NEWS_WEATHER_INTERVAL, nullptr },
  { drawWeatherScreen,  "Weather",  icon_sun,   ICON_SUN_W,   ICON_SUN_H,   NEWS_WEATHER_INTERVAL, nullptr },
  // ---- indices 0-6 FROZEN above (Pi contract); appended screens below ----
#if IS_CROSSING_NODE
  { drawCrossingScreen, "Crossing", icon_train, ICON_TRAIN_W, ICON_TRAIN_H, SCREEN_CYCLE_INTERVAL, crossingScreenEnabled },
#endif
  { drawCityWeatherScreen, "RailCity", icon_cloud, ICON_CLOUD_W, ICON_CLOUD_H, NEWS_WEATHER_INTERVAL, cityWeatherEnabled },
};
#define SCREEN_COUNT ((int)(sizeof(SCREENS) / sizeof(SCREENS[0])))

// Next cycle-eligible screen after cur (skips disabled appended screens).
int nextEnabledScreen(int cur) {
  for (int i = 1; i <= SCREEN_COUNT; i++) {
    int c = (cur + i) % SCREEN_COUNT;
    if (!SCREENS[c].enabled || SCREENS[c].enabled()) return c;
  }
  return cur;
}

void drawTransition(int nextScreen) {
  if (!displayPresent) return;
  if (nextScreen < 0 || nextScreen >= SCREEN_COUNT) return;
  const Screen& s = SCREENS[nextScreen];
  int centerX = X + 36;
  for (int frame = 0; frame < 6; frame++) {   // slide in from right
    u8g2.clearBuffer();
    int offsetX = (5 - frame) * 15;
    int ix = centerX + offsetX;
    if (s.icon) u8g2.drawXBMP(ix - s.iconW / 2, ICON_Y, s.iconW, s.iconH, s.icon);
    u8g2.setFont(u8g2_font_6x10_tr);
    u8g2.drawStr(X + (BAND_W - u8g2.getStrWidth(s.name)) / 2 + offsetX, TITLE_Y, s.name);
    u8g2.sendBuffer();
    busyWait(40);
  }
  busyWait(200);
}

// v2 Phase 2c: persistent status strip in the top corners (abs y12-20). The
// centered screen icon sits between the corners, so they don't collide; screens
// that own the top (the crossing banner) simply overdraw it. Revives
// drawSignalBars (WiFi) + drawPulsingDot (WS link).
void drawStatusStrip() {
  int rssi = staConnected ? WiFi.RSSI() : -127;
  int level = !staConnected ? 0 : rssi > -60 ? 4 : rssi > -70 ? 3 : rssi > -78 ? 2 : 1;
  drawSignalBars(X + 1, Y + 0, level);                      // left corner: WiFi signal
  drawPulsingDot(X + BAND_W - 3, Y + 4, wsConnected);       // right corner: WS link
  if (bleClientConnected) u8g2.drawBox(X + BAND_W - 13, Y + 2, 4, 5);  // BLE paired marker
}

void updateDisplay() {
  if (!displayPresent) return;
  u8g2.clearBuffer();
  animFrame = (animFrame + 1) % 60;

  drawStatusStrip();
  if (currentScreen >= 0 && currentScreen < SCREEN_COUNT && SCREENS[currentScreen].draw)
    SCREENS[currentScreen].draw();

  u8g2.sendBuffer();
}

// ============== MAIN ==============
void setup() {
  Serial.begin(115200);
  delay(1000);
  Serial.println("\n=== RailCommand ESP32-C3 ===");

  bootTime = millis();

  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, HIGH);
  pinMode(BOOT_BTN, INPUT_PULLUP);

  // House LED drivers — 6 outputs per node, driven HIGH to light the LED
  // via a 2N3904 low-side switch. All start off.
  for (int i = 0; i < HOUSE_LED_COUNT; i++) {
    pinMode(HOUSE_PINS[i], OUTPUT);
    digitalWrite(HOUSE_PINS[i], LOW);
    houseLedState[i] = false;
  }

#if IS_CROSSING_NODE
  // Crossing sensors: reed (active-low) + HC-SR04 ultrasonic
  pinMode(REED_PIN, INPUT_PULLUP);
  pinMode(SR04_TRIG_PIN, OUTPUT);
  digitalWrite(SR04_TRIG_PIN, LOW);
  pinMode(SR04_ECHO_PIN, INPUT);
  Serial.println("Crossing node: sensors armed");
#endif

  setupOLED();
  setupWiFiAP();
  setupWiFiStation();
  setupBLE();
  setupWebServer();

  digitalWrite(LED_PIN, LOW);
  Serial.println("=== Ready ===");
}

#if IS_CROSSING_NODE
// ============== CROSSING (nodes 2 & 3) ==============
float lastDistanceCm = -1.0f;      // last HC-SR04 reading (-1 = no echo)
unsigned long lastPingMs = 0;
int reedStable = HIGH;             // debounced reed level (HIGH = open)
int reedLastRead = HIGH;
unsigned long reedChangeMs = 0;

// One HC-SR04 ping. Returns distance in cm, or -1.0 on echo timeout.
// pulseIn blocks at most SR04_ECHO_TIMEOUT_US (~15 ms) when there is no echo.
float readDistanceCm() {
  digitalWrite(SR04_TRIG_PIN, LOW);
  delayMicroseconds(2);
  digitalWrite(SR04_TRIG_PIN, HIGH);
  delayMicroseconds(10);
  digitalWrite(SR04_TRIG_PIN, LOW);
  unsigned long us = pulseIn(SR04_ECHO_PIN, HIGH, SR04_ECHO_TIMEOUT_US);
  if (us == 0) return -1.0f;       // no echo -> sensor absent/out of range
  return us / 58.0f;               // µs -> cm
}

// Fused, debounced train detection: reed closed OR object within XING_OCCUPY_CM.
// The ultrasonic ping is throttled to SR04_PING_MS; the reed is debounced.
bool isOccupied() {
  int r = digitalRead(REED_PIN);               // active-low: LOW = magnet/closed
  if (r != reedLastRead) { reedLastRead = r; reedChangeMs = millis(); }
  if (millis() - reedChangeMs >= REED_DEBOUNCE_MS) reedStable = r;
  bool reedActive = (reedStable == LOW);

  if (millis() - lastPingMs >= SR04_PING_MS) {
    lastPingMs = millis();
    lastDistanceCm = readDistanceCm();
  }
  // HC-SR04 valid range starts at ~2cm; readings below that are trigger/echo
  // crosstalk, not a real object, so ignore them.
  bool rangeActive = (lastDistanceCm >= 2.0f && lastDistanceCm < XING_OCCUPY_CM);

  return reedActive || rangeActive;
}

CrossingState gXingState = XING_IDLE;
bool gOccupied = false;            // cached occupancy (reported by /api/status)
unsigned long xingClearMs = 0;     // when the section last went clear (CLEARING)
unsigned long xingFlashMs = 0;     // last flash toggle
bool xingPhase = false;

// Drive one of the 6 LED channels and keep houseLedState in sync.
void setChannel(int ch, bool on) {
  digitalWrite(HOUSE_PINS[ch], on ? HIGH : LOW);
  houseLedState[ch] = on;
}

// Non-blocking crossing state machine; call every loop(). Runs entirely on
// local sensors — no network, so it works with the Pi/WiFi down.
void updateCrossing() {
  bool occ = isOccupied();
  gOccupied = occ;

  switch (gXingState) {
    case XING_IDLE:
      if (occ) { gXingState = XING_ACTIVE; xingFlashMs = 0; }  // start flashing at once
      break;
    case XING_ACTIVE:
      if (!occ) { gXingState = XING_CLEARING; xingClearMs = millis(); }
      break;
    case XING_CLEARING:
      if (occ) gXingState = XING_ACTIVE;
      else if (millis() - xingClearMs >= XING_CLEAR_DELAY_MS) gXingState = XING_IDLE;
      break;
  }

  if (gXingState == XING_IDLE) {
    setChannel(XING_CH_A, false);
    setChannel(XING_CH_B, false);
  } else if (millis() - xingFlashMs >= XING_FLASH_MS) {
    xingFlashMs = millis();
    xingPhase = !xingPhase;
    setChannel(XING_CH_A, xingPhase);
    setChannel(XING_CH_B, !xingPhase);
  }

#if HAS_SIGNAL
  // Signal mast follows the crossing: RED while a train is in section, else GREEN.
  bool trainPresent = (gXingState != XING_IDLE);
  setChannel(SIG_RED_CH, trainPresent);
  setChannel(SIG_GREEN_CH, !trainPresent);
#endif
}
#endif  // IS_CROSSING_NODE

// Channels the crossing/signal state machine owns — Pi writes to these are rejected.
bool isOwnedChannel(int ch) {
#if IS_CROSSING_NODE
  if (ch == XING_CH_A || ch == XING_CH_B) return true;
#endif
#if HAS_SIGNAL
  if (ch == SIG_RED_CH || ch == SIG_GREEN_CH) return true;
#endif
  (void)ch;
  return false;
}

void loop() {
  // Clean up old WebSocket clients
  ws.cleanupClients();

#if IS_CROSSING_NODE
  updateCrossing();   // autonomous local crossing — independent of the Pi/WiFi
#endif

  // Deferred reboot requested by an async handler (/save, /reboot): perform it
  // here once the response has had time to flush. AsyncWebServer serves
  // requests on its own task, so loop() no longer pumps the HTTP server.
  if (pendingRestart && millis() >= restartAt) {
    ESP.restart();
  }

  // Periodic API update
  if (staConnected && millis() - lastApiUpdate > API_UPDATE_INTERVAL) {
    lastApiUpdate = millis();
    sendStatusToAPI();
  }

  // HTTP polling fallback when WebSocket not connected
  if (staConnected && !wsConnected && millis() - lastHttpPoll > HTTP_POLL_INTERVAL) {
    lastHttpPoll = millis();
    fetchAllDataHTTP();
  }

  // Button handling - cycle screens manually (resets auto-cycle timer)
  if (digitalRead(BOOT_BTN) == LOW && millis() - lastButtonPress > 300) {
    lastButtonPress = millis();
    lastScreenCycle = millis();  // Reset auto-cycle timer
    int nextScreen = nextEnabledScreen(currentScreen);
    drawTransition(nextScreen);
    currentScreen = nextScreen;
    Serial.printf("Screen: %d\n", currentScreen);
  }

  // Auto-cycle screens — per-screen dwell from the registry
  unsigned long cycleInterval = (currentScreen >= 0 && currentScreen < SCREEN_COUNT)
    ? SCREENS[currentScreen].dwellMs : SCREEN_CYCLE_INTERVAL;

  if (millis() - lastScreenCycle > cycleInterval) {
    lastScreenCycle = millis();
    int nextScreen = nextEnabledScreen(currentScreen);
    drawTransition(nextScreen);
    currentScreen = nextScreen;
  }

  // Update display
  updateDisplay();

  delay(50);
}
