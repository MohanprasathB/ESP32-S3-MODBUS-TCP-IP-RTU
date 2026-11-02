# Sarayu Gateway — ESP32-S3 (WROOM-1 N16R8) + W5500

Port of the ESP8266 Edge485 project. NOT yet compiled or run on hardware —
see "First build" below.

## Arduino IDE
- Board: ESP32S3 Dev Module, **Arduino-ESP32 core 3.x** (3.1+ recommended)
- Flash 16MB, Partition "Default 16MB with spiffs", PSRAM "OPI PSRAM"
- Libraries: PubSubClient, ArduinoJson (6.21+ or 7.x), modbus-esp8266 (emelianov)

## Pins (check against your board — the RS-485 / LED pins are guesses)
| Function | GPIO |            | Function | GPIO |
|---|---|---|---|---|
| W5500 CS / RST / INT | 10 / 9 / not wired | | RS-485 RX (RO) | 18 |
| W5500 MOSI / MISO / SCK | 11 / 13 / 12 | | RS-485 TX (DI) | 17 |
| AP button (hold 3 s) | 47 | | RS-485 DE+RE | 16 |
| LED Modbus / WiFi / Eth / MQTT / AP | 7 / 4 / 15 / 5 / 6 | | | |

All pins are in `config.h`.

## Portal
Hold the button 3 s (at boot or while running). SSID `Sarayu-Gateway`,
password `sarayu123`, open http://192.168.4.1.
Network tab: Wi-Fi / Ethernet / Wi-Fi + Ethernet and priority.
Server tab: MQTT host, security mode, credentials, TLS certificates.
Local tab: Modbus RTU on/off (Modbus TCP is stored only).
FOTA tab: .bin upload, password `860E7C`.
Save and Exit both restart the gateway.

## Files
- `Sarayu_Gateway.ino` main sketch: setup/loop, AP button, MQTT callback, FOTA by URL, MQTT time sync, LEDs
- `config.h` ESP8266 config (all topics unchanged) + S3 pins
- `settings.h` NVS settings, TLS cert files in LittleFS (old network keys unchanged)
- `net_manager.*` WiFi + W5500 (core ETH driver), priority/fallback
- `mqtt_manager.*` MQTT over plain/TLS, subscriptions identical to ESP8266
- `modbus_handler.*` ESP8266 engine; SoftwareSerial -> UART1 (Serial1)
- `gps_locator.*` 7 IP-geolocation providers
- `web_handlers.h` your portal UI + backends for /save, /save_server, /save_local, /fota, /cancel, /status
- `compat.h` small LittleFS directory-iterator shim
