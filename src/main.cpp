/**
 * NodeMCU runtime pin control
 * Flash once, then assign ON / OFF / TOGGLE / BLINK / TIMER via web, Serial, or MQTT.
 * Settings persist in EEPROM across reboots.
 *
 * SoftAP:  SSID "NodeMCU-Pins"  password "nodemcu123"
 * Open:    http://192.168.4.1
 * Serial:  115200 baud  (type HELP)
 * MQTT:    needs STA WiFi + broker settings below
 */

#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <EEPROM.h>
#include <ArduinoJson.h>
#include <PubSubClient.h>

// ---- WiFi SoftAP (change if you want) ----
static const char* AP_SSID     = "NodeMCU-Pins";
static const char* AP_PASSWORD = "nodemcu123";

// ---- Join home WiFi (required for MQTT) ----
static const char* STA_SSID     = "";
static const char* STA_PASSWORD = "";

// ---- MQTT (leave MQTT_HOST empty to disable) ----
static const char* MQTT_HOST     = "";  // e.g. "192.168.1.10"
static const uint16_t MQTT_PORT  = 1883;
static const char* MQTT_USER     = "";   // optional
static const char* MQTT_PASS     = "";   // optional
static const char* MQTT_DEVICE   = "nodemcu1";  // topic prefix: nodemcu1/...
static const uint32_t MQTT_STATE_MS = 5000;     // state publish interval

static const uint16_t EEPROM_SIZE  = 512;
static const uint8_t  MAGIC        = 0xA5;
static const uint8_t  CONFIG_VER   = 1;
static const uint8_t  MAX_PINS     = 9;

enum PinModeKind : uint8_t {
  MODE_OFF    = 0,
  MODE_ON     = 1,
  MODE_BLINK  = 2,
  MODE_TIMER  = 3,
  // TOGGLE is a one-shot action, not a stored mode
};

struct PinConfig {
  uint8_t  gpio;       // ESP8266 GPIO number
  uint8_t  mode;       // PinModeKind
  uint32_t paramMs;    // blink period or timer duration (ms)
  bool     active;     // slot in use
  char     label[12];  // e.g. "D1"
};

struct RuntimeState {
  bool     level;      // current output
  uint32_t lastToggle; // last blink edge
  uint32_t timerEnd;   // when TIMER expires
};

// NodeMCU silkscreen -> GPIO
// D0=16 D1=5 D2=4 D3=0 D4=2 D5=14 D6=12 D7=13 D8=15
struct PinMap {
  const char* name;
  uint8_t gpio;
};

static const PinMap PIN_MAP[] = {
  {"D0", 16}, {"D1", 5}, {"D2", 4}, {"D3", 0}, {"D4", 2},
  {"D5", 14}, {"D6", 12}, {"D7", 13}, {"D8", 15},
};
static const size_t PIN_MAP_COUNT = sizeof(PIN_MAP) / sizeof(PIN_MAP[0]);

static PinConfig    configs[MAX_PINS];
static RuntimeState states[MAX_PINS];
static ESP8266WebServer server(80);
static String serialLine;

static WiFiClient wifiClient;
static PubSubClient mqtt(wifiClient);
static char topicCmd[48];
static char topicSet[48];
static char topicSave[48];
static char topicState[48];
static char topicStatus[48];
static uint32_t lastMqttAttempt = 0;
static uint32_t lastStatePub = 0;
static bool mqttEnabled = false;

static void publishPinsState();
static bool applyAssign(const String& pin, const String& mode, uint32_t param);

// ---------- helpers ----------

static int findGpioByName(const String& name) {
  String n = name;
  n.trim();
  n.toUpperCase();
  for (size_t i = 0; i < PIN_MAP_COUNT; i++) {
    if (n == PIN_MAP[i].name) return PIN_MAP[i].gpio;
  }
  // also allow "GPIO5" / "5"
  if (n.startsWith("GPIO")) n = n.substring(4);
  int g = n.toInt();
  for (size_t i = 0; i < PIN_MAP_COUNT; i++) {
    if (PIN_MAP[i].gpio == g) return g;
  }
  return -1;
}

static const char* nameForGpio(uint8_t gpio) {
  for (size_t i = 0; i < PIN_MAP_COUNT; i++) {
    if (PIN_MAP[i].gpio == gpio) return PIN_MAP[i].name;
  }
  return "?";
}

static int findSlot(uint8_t gpio) {
  for (int i = 0; i < MAX_PINS; i++) {
    if (configs[i].active && configs[i].gpio == gpio) return i;
  }
  return -1;
}

static int allocSlot(uint8_t gpio) {
  int s = findSlot(gpio);
  if (s >= 0) return s;
  for (int i = 0; i < MAX_PINS; i++) {
    if (!configs[i].active) return i;
  }
  return -1;
}

static void applyOutput(int slot) {
  PinConfig& c = configs[slot];
  RuntimeState& r = states[slot];
  pinMode(c.gpio, OUTPUT);
  digitalWrite(c.gpio, r.level ? HIGH : LOW);
}

static void setMode(uint8_t gpio, PinModeKind mode, uint32_t paramMs) {
  int slot = allocSlot(gpio);
  if (slot < 0) return;

  PinConfig& c = configs[slot];
  RuntimeState& r = states[slot];

  c.gpio = gpio;
  c.mode = mode;
  c.paramMs = paramMs;
  c.active = true;
  strncpy(c.label, nameForGpio(gpio), sizeof(c.label) - 1);
  c.label[sizeof(c.label) - 1] = '\0';

  pinMode(gpio, OUTPUT);

  switch (mode) {
    case MODE_OFF:
      r.level = false;
      break;
    case MODE_ON:
      r.level = true;
      break;
    case MODE_BLINK:
      if (c.paramMs < 50) c.paramMs = 50;
      r.level = true;
      r.lastToggle = millis();
      break;
    case MODE_TIMER:
      if (c.paramMs < 100) c.paramMs = 100;
      r.level = true;
      r.timerEnd = millis() + c.paramMs;
      break;
  }
  applyOutput(slot);
}

static void doToggle(uint8_t gpio) {
  int slot = findSlot(gpio);
  if (slot < 0) {
    setMode(gpio, MODE_ON, 0);
    return;
  }
  RuntimeState& r = states[slot];
  r.level = !r.level;
  configs[slot].mode = r.level ? MODE_ON : MODE_OFF;
  configs[slot].paramMs = 0;
  applyOutput(slot);
}

static void clearPin(uint8_t gpio) {
  int slot = findSlot(gpio);
  if (slot < 0) return;
  digitalWrite(configs[slot].gpio, LOW);
  pinMode(configs[slot].gpio, INPUT);
  configs[slot].active = false;
  configs[slot].mode = MODE_OFF;
  states[slot] = {};
}

// ---------- EEPROM ----------

static void saveConfig() {
  EEPROM.write(0, MAGIC);
  EEPROM.write(1, CONFIG_VER);
  EEPROM.write(2, MAX_PINS);
  size_t offset = 3;
  for (int i = 0; i < MAX_PINS; i++) {
    EEPROM.put(offset, configs[i]);
    offset += sizeof(PinConfig);
  }
  EEPROM.commit();
  Serial.println(F("OK saved"));
}

static void loadConfig() {
  if (EEPROM.read(0) != MAGIC || EEPROM.read(1) != CONFIG_VER) {
    Serial.println(F("No saved config"));
    return;
  }
  size_t offset = 3;
  for (int i = 0; i < MAX_PINS; i++) {
    EEPROM.get(offset, configs[i]);
    offset += sizeof(PinConfig);
    if (!configs[i].active) continue;
    states[i] = {};
    pinMode(configs[i].gpio, OUTPUT);
    switch (configs[i].mode) {
      case MODE_ON:
        states[i].level = true;
        break;
      case MODE_OFF:
        states[i].level = false;
        break;
      case MODE_BLINK:
        states[i].level = true;
        states[i].lastToggle = millis();
        break;
      case MODE_TIMER:
        // restart timer from now after reboot
        states[i].level = true;
        states[i].timerEnd = millis() + configs[i].paramMs;
        break;
    }
    applyOutput(i);
  }
  Serial.println(F("Config loaded"));
}

// ---------- pin engine ----------

static void servicePins() {
  uint32_t now = millis();
  for (int i = 0; i < MAX_PINS; i++) {
    if (!configs[i].active) continue;
    RuntimeState& r = states[i];
    switch (configs[i].mode) {
      case MODE_BLINK:
        if (now - r.lastToggle >= configs[i].paramMs) {
          r.lastToggle = now;
          r.level = !r.level;
          applyOutput(i);
        }
        break;
      case MODE_TIMER:
        if (r.level && (int32_t)(now - r.timerEnd) >= 0) {
          r.level = false;
          configs[i].mode = MODE_OFF;
          applyOutput(i);
        }
        break;
      default:
        break;
    }
  }
}

// ---------- JSON / HTTP ----------

static const char* modeName(uint8_t m) {
  switch (m) {
    case MODE_ON:    return "on";
    case MODE_OFF:   return "off";
    case MODE_BLINK: return "blink";
    case MODE_TIMER: return "timer";
    default:         return "off";
  }
}

static void sendPinsJson() {
  JsonDocument doc;
  JsonArray arr = doc["pins"].to<JsonArray>();
  for (size_t i = 0; i < PIN_MAP_COUNT; i++) {
    JsonObject o = arr.add<JsonObject>();
    o["name"] = PIN_MAP[i].name;
    o["gpio"] = PIN_MAP[i].gpio;
    int slot = findSlot(PIN_MAP[i].gpio);
    if (slot >= 0 && configs[slot].active) {
      o["mode"]   = modeName(configs[slot].mode);
      o["param"]  = configs[slot].paramMs;
      o["level"]  = states[slot].level;
      o["active"] = true;
    } else {
      o["mode"]   = "off";
      o["param"]  = 0;
      o["level"]  = false;
      o["active"] = false;
    }
  }
  String out;
  serializeJson(doc, out);
  server.send(200, "application/json", out);
}

static bool applyAssign(const String& pin, const String& mode, uint32_t param) {
  int gpio = findGpioByName(pin);
  if (gpio < 0) return false;

  String m = mode;
  m.toLowerCase();
  if (m == "on") {
    setMode(gpio, MODE_ON, 0);
  } else if (m == "off") {
    setMode(gpio, MODE_OFF, 0);
  } else if (m == "toggle") {
    doToggle(gpio);
  } else if (m == "blink") {
    setMode(gpio, MODE_BLINK, param ? param : 500);
  } else if (m == "timer") {
    setMode(gpio, MODE_TIMER, param ? param : 5000);
  } else if (m == "clear") {
    clearPin(gpio);
  } else {
    return false;
  }
  publishPinsState();
  return true;
}

// ---------- MQTT ----------

static void buildTopics() {
  snprintf(topicCmd, sizeof(topicCmd), "%s/cmd", MQTT_DEVICE);
  snprintf(topicSet, sizeof(topicSet), "%s/set/+", MQTT_DEVICE);
  snprintf(topicSave, sizeof(topicSave), "%s/save", MQTT_DEVICE);
  snprintf(topicState, sizeof(topicState), "%s/state", MQTT_DEVICE);
  snprintf(topicStatus, sizeof(topicStatus), "%s/status", MQTT_DEVICE);
}

static void publishPinsState() {
  if (!mqttEnabled || !mqtt.connected()) return;

  JsonDocument doc;
  doc["device"] = MQTT_DEVICE;
  JsonArray arr = doc["pins"].to<JsonArray>();
  for (size_t i = 0; i < PIN_MAP_COUNT; i++) {
    JsonObject o = arr.add<JsonObject>();
    o["name"] = PIN_MAP[i].name;
    o["gpio"] = PIN_MAP[i].gpio;
    int slot = findSlot(PIN_MAP[i].gpio);
    if (slot >= 0 && configs[slot].active) {
      o["mode"]  = modeName(configs[slot].mode);
      o["param"] = configs[slot].paramMs;
      o["level"] = states[slot].level;
    } else {
      o["mode"]  = "off";
      o["param"] = 0;
      o["level"] = false;
    }
  }
  char buf[640];
  size_t n = serializeJson(doc, buf, sizeof(buf));
  if (n > 0 && n < sizeof(buf)) {
    mqtt.publish(topicState, buf, false);
  }
  lastStatePub = millis();
}

static bool handleMqttPayload(const String& pinHint, String payload) {
  payload.trim();
  if (payload.length() == 0) return false;

  // JSON: {"pin":"D1","mode":"blink","param":500}  (pin optional if topic has it)
  if (payload.startsWith("{")) {
    JsonDocument doc;
    if (deserializeJson(doc, payload)) return false;
    String pin  = doc["pin"] | pinHint;
    String mode = doc["mode"] | "";
    uint32_t param = doc["param"] | 0;
    if (mode.length() == 0) return false;
    return applyAssign(pin, mode, param);
  }

  // Text: "D1 BLINK 500" or (with pin in topic) "BLINK 500" / "ON" / "TOGGLE"
  payload.toUpperCase();
  String pin = pinHint;
  String rest = payload;

  if (pin.length() == 0) {
    int sp = payload.indexOf(' ');
    if (sp < 0) return false;
    pin = payload.substring(0, sp);
    rest = payload.substring(sp + 1);
    rest.trim();
  }

  if (rest == "SAVE") {
    saveConfig();
    return true;
  }

  int sp = rest.indexOf(' ');
  String mode = (sp < 0) ? rest : rest.substring(0, sp);
  uint32_t param = 0;
  if (sp >= 0) param = rest.substring(sp + 1).toInt();
  mode.toLowerCase();
  return applyAssign(pin, mode, param);
}

static void mqttCallback(char* topic, byte* payload, unsigned int length) {
  String msg;
  msg.reserve(length + 1);
  for (unsigned int i = 0; i < length; i++) msg += (char)payload[i];

  String t(topic);
  Serial.printf("MQTT %s <= %s\n", topic, msg.c_str());

  if (t == topicSave) {
    saveConfig();
    publishPinsState();
    return;
  }

  // nodemcu1/set/D1
  String prefix = String(MQTT_DEVICE) + "/set/";
  if (t.startsWith(prefix)) {
    String pin = t.substring(prefix.length());
    handleMqttPayload(pin, msg);
    return;
  }

  // nodemcu1/cmd
  if (t == topicCmd) {
    handleMqttPayload("", msg);
  }
}

static void mqttReconnect() {
  if (!mqttEnabled) return;
  if (WiFi.status() != WL_CONNECTED) return;
  if (mqtt.connected()) return;

  uint32_t now = millis();
  if (now - lastMqttAttempt < 5000) return;
  lastMqttAttempt = now;

  String clientId = String(MQTT_DEVICE) + "-" + String(ESP.getChipId(), HEX);
  Serial.printf("MQTT connect %s:%u as %s ... ", MQTT_HOST, MQTT_PORT, clientId.c_str());

  bool ok;
  if (MQTT_USER[0] != '\0') {
    ok = mqtt.connect(clientId.c_str(), MQTT_USER, MQTT_PASS, topicStatus, 0, true, "offline");
  } else {
    ok = mqtt.connect(clientId.c_str(), topicStatus, 0, true, "offline");
  }

  if (!ok) {
    Serial.printf("fail rc=%d\n", mqtt.state());
    return;
  }

  mqtt.publish(topicStatus, "online", true);
  mqtt.subscribe(topicCmd);
  mqtt.subscribe(topicSet);
  mqtt.subscribe(topicSave);
  Serial.println(F("OK"));
  publishPinsState();
}

static void serviceMqtt() {
  if (!mqttEnabled) return;
  if (!mqtt.connected()) {
    mqttReconnect();
    return;
  }
  mqtt.loop();
  if (millis() - lastStatePub >= MQTT_STATE_MS) {
    publishPinsState();
  }
}

static const char INDEX_HTML[] PROGMEM = R"HTML(
<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8"/>
<meta name="viewport" content="width=device-width,initial-scale=1"/>
<title>NodeMCU Pins</title>
<style>
  :root { --bg:#0f1419; --card:#1a2332; --text:#e7ecf3; --muted:#8b9bb4; --acc:#3d9cf0; --ok:#3ecf8e; }
  * { box-sizing:border-box; }
  body { margin:0; font-family: system-ui,sans-serif; background:var(--bg); color:var(--text); }
  header { padding:1.25rem 1rem .5rem; }
  h1 { margin:0; font-size:1.35rem; font-weight:650; }
  p.sub { margin:.35rem 0 0; color:var(--muted); font-size:.9rem; }
  main { padding:1rem; max-width:720px; margin:0 auto; display:grid; gap:.75rem; }
  .pin { background:var(--card); border-radius:12px; padding:1rem; display:grid; gap:.65rem; }
  .row { display:flex; flex-wrap:wrap; gap:.5rem; align-items:center; }
  .name { font-weight:700; min-width:2.5rem; }
  .gpio { color:var(--muted); font-size:.8rem; }
  .badge { margin-left:auto; font-size:.75rem; padding:.2rem .5rem; border-radius:999px; background:#243044; color:var(--muted); }
  .badge.on { background:#163528; color:var(--ok); }
  select, input, button {
    font:inherit; border-radius:8px; border:1px solid #2c3a50; background:#121a26; color:var(--text);
    padding:.45rem .6rem;
  }
  input { width:6.5rem; }
  button { cursor:pointer; background:var(--acc); border-color:transparent; color:#fff; font-weight:600; }
  button.sec { background:#2a364a; }
  button:active { transform:scale(.98); }
  footer { text-align:center; color:var(--muted); font-size:.8rem; padding:1.5rem 1rem; }
</style>
</head>
<body>
<header>
  <h1>NodeMCU Pins</h1>
  <p class="sub">Assign toggle / blink / timer without reflashing. Web, Serial, or MQTT. Tap Save to keep after reboot.</p>
</header>
<main id="list"></main>
<footer>
  <button class="sec" onclick="save()">Save to EEPROM</button>
  <div style="margin-top:.75rem">SoftAP · Serial HELP · MQTT {device}/set/Dx</div>
</footer>
<script>
async function refresh(){
  const r = await fetch('/api/pins');
  const data = await r.json();
  const root = document.getElementById('list');
  root.innerHTML = '';
  for (const p of data.pins){
    const el = document.createElement('div');
    el.className = 'pin';
    el.innerHTML = `
      <div class="row">
        <span class="name">${p.name}</span>
        <span class="gpio">GPIO ${p.gpio}</span>
        <span class="badge ${p.level?'on':''}">${p.level?'HIGH':'LOW'} · ${p.mode}</span>
      </div>
      <div class="row">
        <select data-pin="${p.name}" class="mode">
          <option value="off">OFF</option>
          <option value="on">ON</option>
          <option value="toggle">TOGGLE</option>
          <option value="blink">BLINK</option>
          <option value="timer">TIMER</option>
        </select>
        <input type="number" min="50" step="50" value="${p.param||500}" class="param" title="ms (blink period / timer duration)" placeholder="ms"/>
        <button onclick="apply(this)">Apply</button>
        <button class="sec" onclick="quick('${p.name}','toggle')">Toggle</button>
      </div>`;
    el.querySelector('.mode').value = (p.mode==='on'||p.mode==='off'||p.mode==='blink'||p.mode==='timer') ? p.mode : 'off';
    root.appendChild(el);
  }
}
async function apply(btn){
  const row = btn.closest('.pin');
  const pin = row.querySelector('.mode').dataset.pin;
  const mode = row.querySelector('.mode').value;
  const param = Number(row.querySelector('.param').value)||0;
  await fetch('/api/assign',{method:'POST',headers:{'Content-Type':'application/json'},
    body:JSON.stringify({pin,mode,param})});
  refresh();
}
async function quick(pin,mode){
  await fetch('/api/assign',{method:'POST',headers:{'Content-Type':'application/json'},
    body:JSON.stringify({pin,mode,param:0})});
  refresh();
}
async function save(){
  await fetch('/api/save',{method:'POST'});
  alert('Saved');
}
refresh();
setInterval(refresh, 2000);
</script>
</body>
</html>
)HTML";

static void handleRoot() {
  server.send_P(200, "text/html", INDEX_HTML);
}

static void handleAssign() {
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, server.arg("plain"));
  if (err) {
    server.send(400, "application/json", "{\"ok\":false,\"error\":\"bad json\"}");
    return;
  }
  String pin  = doc["pin"] | "";
  String mode = doc["mode"] | "";
  uint32_t param = doc["param"] | 0;
  if (!applyAssign(pin, mode, param)) {
    server.send(400, "application/json", "{\"ok\":false,\"error\":\"bad pin/mode\"}");
    return;
  }
  server.send(200, "application/json", "{\"ok\":true}");
}

static void handleSave() {
  saveConfig();
  server.send(200, "application/json", "{\"ok\":true}");
}

static void setupWeb() {
  server.on("/", HTTP_GET, handleRoot);
  server.on("/api/pins", HTTP_GET, sendPinsJson);
  server.on("/api/assign", HTTP_POST, handleAssign);
  server.on("/api/save", HTTP_POST, handleSave);
  server.begin();
}

// ---------- Serial CLI ----------

static void printHelp() {
  Serial.println(F("Commands:"));
  Serial.println(F("  LIST"));
  Serial.println(F("  SET <Dx> ON|OFF|TOGGLE|BLINK <ms>|TIMER <ms>"));
  Serial.println(F("  CLEAR <Dx>"));
  Serial.println(F("  SAVE"));
  Serial.println(F("  HELP"));
  Serial.println(F("Examples:"));
  Serial.println(F("  SET D1 BLINK 500"));
  Serial.println(F("  SET D2 TIMER 10000"));
  Serial.println(F("  SET D4 TOGGLE"));
  if (mqttEnabled) {
    Serial.printf("MQTT topics: %s/cmd  %s/set/<Dx>  %s/save  %s/state\n",
                  MQTT_DEVICE, MQTT_DEVICE, MQTT_DEVICE, MQTT_DEVICE);
  }
}

static void printList() {
  for (size_t i = 0; i < PIN_MAP_COUNT; i++) {
    int slot = findSlot(PIN_MAP[i].gpio);
    Serial.printf("%s GPIO%-2u ", PIN_MAP[i].name, PIN_MAP[i].gpio);
    if (slot >= 0 && configs[slot].active) {
      Serial.printf("%-6s param=%lu level=%d\n",
                    modeName(configs[slot].mode),
                    (unsigned long)configs[slot].paramMs,
                    states[slot].level ? 1 : 0);
    } else {
      Serial.println(F("idle"));
    }
  }
}

static void handleSerialLine(String line) {
  line.trim();
  if (line.length() == 0) return;
  line.toUpperCase();

  if (line == "HELP" || line == "?") {
    printHelp();
    return;
  }
  if (line == "LIST") {
    printList();
    return;
  }
  if (line == "SAVE") {
    saveConfig();
    return;
  }

  // SET D1 BLINK 500
  if (line.startsWith("SET ")) {
    line = line.substring(4);
    line.trim();
    int sp1 = line.indexOf(' ');
    if (sp1 < 0) { Serial.println(F("ERR usage")); return; }
    String pin = line.substring(0, sp1);
    String rest = line.substring(sp1 + 1);
    rest.trim();
    int sp2 = rest.indexOf(' ');
    String mode = (sp2 < 0) ? rest : rest.substring(0, sp2);
    uint32_t param = 0;
    if (sp2 >= 0) param = rest.substring(sp2 + 1).toInt();

    // restore case-insensitive modes for applyAssign
    mode.toLowerCase();
    pin.toUpperCase();
    if (!applyAssign(pin, mode, param)) {
      Serial.println(F("ERR bad pin/mode"));
    } else {
      Serial.println(F("OK"));
    }
    return;
  }

  if (line.startsWith("CLEAR ")) {
    String pin = line.substring(6);
    pin.trim();
    int gpio = findGpioByName(pin);
    if (gpio < 0) { Serial.println(F("ERR pin")); return; }
    clearPin(gpio);
    publishPinsState();
    Serial.println(F("OK"));
    return;
  }

  Serial.println(F("ERR unknown (HELP)"));
}

static void serviceSerial() {
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\n' || c == '\r') {
      if (serialLine.length()) {
        handleSerialLine(serialLine);
        serialLine = "";
      }
    } else {
      serialLine += c;
      if (serialLine.length() > 120) serialLine = "";
    }
  }
}

// ---------- setup / loop ----------

void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println();
  Serial.println(F("NodeMCU pin controller"));

  for (int i = 0; i < MAX_PINS; i++) {
    configs[i] = {};
    states[i] = {};
  }

  EEPROM.begin(EEPROM_SIZE);
  loadConfig();

  WiFi.mode(WIFI_AP_STA);
  bool apOk = WiFi.softAP(AP_SSID, AP_PASSWORD);
  Serial.printf("SoftAP %s  %s  IP %s\n",
                AP_SSID, apOk ? "OK" : "FAIL",
                WiFi.softAPIP().toString().c_str());

  if (STA_SSID[0] != '\0') {
    WiFi.begin(STA_SSID, STA_PASSWORD);
    Serial.printf("Joining WiFi %s", STA_SSID);
    for (int i = 0; i < 40 && WiFi.status() != WL_CONNECTED; i++) {
      delay(250);
      Serial.print('.');
    }
    Serial.println();
    if (WiFi.status() == WL_CONNECTED) {
      Serial.printf("STA IP %s\n", WiFi.localIP().toString().c_str());
    } else {
      Serial.println(F("STA not connected (SoftAP still available)"));
    }
  }

  mqttEnabled = (MQTT_HOST[0] != '\0' && STA_SSID[0] != '\0');
  if (mqttEnabled) {
    buildTopics();
    mqtt.setServer(MQTT_HOST, MQTT_PORT);
    mqtt.setCallback(mqttCallback);
    mqtt.setBufferSize(768);
    Serial.printf("MQTT broker %s:%u device=%s\n", MQTT_HOST, MQTT_PORT, MQTT_DEVICE);
    mqttReconnect();
  } else {
    Serial.println(F("MQTT disabled (set STA_SSID + MQTT_HOST)"));
  }

  setupWeb();
  printHelp();
}

void loop() {
  server.handleClient();
  servicePins();
  serviceSerial();
  serviceMqtt();
}
