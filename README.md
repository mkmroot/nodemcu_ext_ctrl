# NodeMCU runtime pin control

Flash **once**, then assign any pin to **ON / OFF / TOGGLE / BLINK / TIMER** from a phone, Serial, or **MQTT** — no reflash to change behavior. Assignments can be saved to EEPROM and survive reboot.

## Modes

| Mode   | Meaning                                      | Param        |
|--------|----------------------------------------------|--------------|
| ON     | Pin stays HIGH                               | —            |
| OFF    | Pin stays LOW                                | —            |
| TOGGLE | Flip current level once                      | —            |
| BLINK  | Continuously toggle                          | period (ms)  |
| TIMER  | HIGH for N ms, then OFF                      | duration (ms)|

## Flash

Needs [PlatformIO](https://platformio.org/) (VS Code/Cursor extension or CLI).

```bash
cd /home/manoj/manoj_pro/nodemcu
pio run -t upload
pio device monitor
```

Board: **NodeMCU 1.0 (ESP-12E)**. Change `board` in `platformio.ini` if yours differs.

In `src/main.cpp` set:

- `STA_SSID` / `STA_PASSWORD` — home WiFi (required for MQTT)
- `MQTT_HOST` / `MQTT_PORT` / optional `MQTT_USER` / `MQTT_PASS`
- `MQTT_DEVICE` — topic prefix (default `nodemcu1`)

Leave `MQTT_HOST` empty to disable MQTT.

## Control — Web

1. Join WiFi **`NodeMCU-Pins`** (password **`nodemcu123`**).
2. Open **http://192.168.4.1**
3. Pick a pin → mode → Apply. Use **Save to EEPROM** to keep after reboot.

If STA WiFi is configured and connected, use that IP instead (printed on Serial).

## Control — Serial (115200)

```
HELP
LIST
SET D1 BLINK 500
SET D2 TIMER 10000
SET D4 TOGGLE
SET D0 ON
CLEAR D1
SAVE
```

## Control — MQTT

Needs STA WiFi + broker. State is published on change and every 5s.

| Topic | Direction | Payload |
|-------|-----------|---------|
| `{device}/set/D1` | to device | `ON` · `OFF` · `TOGGLE` · `BLINK 500` · `TIMER 10000` · `CLEAR` |
| `{device}/cmd` | to device | `D1 BLINK 500` or JSON `{"pin":"D1","mode":"blink","param":500}` |
| `{device}/save` | to device | any → write EEPROM |
| `{device}/state` | from device | JSON pin snapshot |
| `{device}/status` | from device | retained `online` / `offline` (LWT) |

Examples (device `nodemcu1`):

```bash
mosquitto_pub -h 192.168.1.10 -t nodemcu1/set/D1 -m "BLINK 500"
mosquitto_pub -h 192.168.1.10 -t nodemcu1/cmd -m '{"pin":"D2","mode":"timer","param":10000}'
mosquitto_pub -h 192.168.1.10 -t nodemcu1/save -m 1
mosquitto_sub -h 192.168.1.10 -t nodemcu1/state -v
```

## Pin map (NodeMCU labels)

| Label | GPIO |
|-------|------|
| D0    | 16   |
| D1    | 5    |
| D2    | 4    |
| D3    | 0    |
| D4    | 2    |
| D5    | 14   |
| D6    | 12   |
| D7    | 13   |
| D8    | 15   |

Avoid driving **D3 / D4 / D8** in ways that fight boot straps if you need reliable reboot. **D1 / D2 / D5 / D6 / D7** are the safest for LEDs/relays.
