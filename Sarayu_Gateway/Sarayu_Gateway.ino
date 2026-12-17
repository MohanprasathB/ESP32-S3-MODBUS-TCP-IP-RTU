 /*
 * Sarayu Gateway  —  ESP32-S3 (WROOM-1 N16R8) + W5500 Ethernet
 * Edge485: Modbus RTU / RS-485  ->  MQTT gateway
 *
 * Ported from the ESP8266 "Edge485-1000" project. Everything the ESP8266
 * firmware did is here (same MQTT topics, 20 Modbus groups, offline backup +
 * replay, MQTT time sync, GPS lookup, FOTA by URL, status LEDs) and the
 * network can be WiFi, Ethernet or both, chosen in the AP configuration portal.
 *
 * Arduino IDE settings
 *   Board      : ESP32S3 Dev Module   (Arduino-ESP32 core 3.x)
 *   Flash size : 16MB (128Mb)
 *   Partition  : Default 16MB with spiffs (6.25MB APP/3.43MB SPIFFS)
 *   PSRAM      : OPI PSRAM
 * Libraries    : PubSubClient, ArduinoJson (6.21+ or 7.x), modbus-esp8266 (emelianov)
 *
 * AP portal    : hold the button on GPIO47 for 3 s (at boot or while running)
 *                SSID "Sarayu-Gateway" / password "sarayu123" -> http://192.168.4.1
 */

#include <WiFi.h>
#include <WebServer.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <Update.h>
#include <PubSubClient.h>
#include <sys/time.h>
#include <memory>

#include "config.h"
#include "settings.h"
#include "net_manager.h"
#include "mqtt_manager.h"
#include "lte_mqtt_manager.h"
#include "sim_guard.h"
#include "modbus_handler.h"
#include "modbus_tcp_handler.h"
#include "gps_locator.h"
#include "web_handlers.h"  

// ─── Settings instances (declared extern in settings.h) ──────────────────────
NetworkConfig currentConfig, previousConfig;
MqttSettings  mqttSettings;
LocalSettings localSettings;
LtePlanConfig ltePlan;

// ─── Web server (AP portal) ──────────────────────────────────────────────────
WebServer     server(80);
bool          restartPending = false;
unsigned long restartAt      = 0;

// needs `server` and the globals above
// ─── Objects ─────────────────────────────────────────────────────────────────
MQTTManager   mqttManager;
ModbusHandler modbusHandler;
GpsLocator    gpsLocator;
  
// ─── LTE-mode routing helpers ────────────────────────────────────────────────
// When mode == "lte" every MQTT operation is routed through LteMqttManager
// (raw Quectel AT commands: QMTOPEN / QMTCONN / QMTPUBEX).
// All other modes use the existing MQTTManager (PubSubClient path).
// This keeps the rest of the firmware unchanged — just call these wrappers.

// True when the CURRENTLY ACTIVE link is LTE — regardless of whether the mode
// is pure "lte" or a combo (wifi_lte / ethernet_lte / all) that has failed over
// to LTE. The LTE data path uses raw Quectel AT commands (QMTOPEN/QMTCONN/
// QMTPUBEX), so MQTT must route through LteMqttManager whenever LTE is the
// live link; PubSubClient has no usable socket over LTE.
static inline bool _useLteMqtt() {
    // Follow the ACTIVE link chosen by NetManager (priority order), not "is LTE
    // up and nothing else": ETH/WiFi can now be up purely for Modbus TCP while
    // LTE is still the link that carries the cloud MQTT session.
    return strcmp(netMgr.activeName(), "LTE") == 0;
}

// Attempt reconnect for whichever manager is active.
// Returns true when connected.
static bool mqttReconnect() {
    if (_useLteMqtt()) return lteMqttMgr.reconnect();
    return mqttManager.reconnect();
}

// Returns true when MQTT is connected.
static bool mqttConnected() {
    if (_useLteMqtt()) return lteMqttMgr.connected();
    return mqttManager.mqtt.connected();
}

// Pump the active MQTT manager (must be called every loop).
static void mqttLoop() {
    if (_useLteMqtt()) lteMqttMgr.loop();
    else               mqttManager.loop();
}

// Publish on whichever path is active.
static void mqttPublish(const char* topic, const char* message) {
    if (_useLteMqtt()) lteMqttMgr.publish(topic, message);
    else               mqttManager.publish(topic, message);
}

static bool mqttPublishRetained(const char* topic, const char* message) {
    if (_useLteMqtt()) return lteMqttMgr.publishRetained(topic, message);
    return mqttManager.mqtt.publish(topic, message, true);
}

// ─── State ───────────────────────────────────────────────────────────────────
unsigned long publishInterval = DEFAULT_PUBLISH_INTERVAL;
bool          apModeActive    = false;

// Timestamp state (used to timestamp offline backup data)
time_t        lastKnownTime   = 0;   // 0 = never synced
unsigned long lastKnownMillis = 0;

// ─── LEDs ────────────────────────────────────────────────────────────────────
static unsigned long _ledApToggle = 0;
static bool          _ledApState  = false;

void updateLEDs(bool wifiUp, bool ethUp, bool lteUp, bool mqttUp, bool apActive) {
    unsigned long now = millis();
    digitalWrite(LED_WIFI, (!apActive && wifiUp) ? HIGH : LOW);   // solid ON when connected
    digitalWrite(LED_ETH,  (!apActive && ethUp)  ? HIGH : LOW);
    digitalWrite(LED_LTE,  (!apActive && lteUp)  ? HIGH : LOW);
    digitalWrite(LED_MQTT, (!apActive && mqttUp) ? HIGH : LOW);

    if (apActive) {                                                // AP LED blinks 100 ms
        if (now - _ledApToggle >= 100) {
            _ledApToggle = now;
            _ledApState  = !_ledApState;
            digitalWrite(LED_AP, _ledApState ? HIGH : LOW);
        }
        // No Modbus query runs in AP mode, so force the Modbus LED off.
        digitalWrite(LED_MODBUS, LOW);
    } else {
        digitalWrite(LED_AP, LOW);
        _ledApState = false;
    }
}

// ─── AP mode ─────────────────────────────────────────────────────────────────
static bool buttonHeldAtBoot() {
    if (digitalRead(BTN_AP) != LOW) return false;
    Serial.println(F("[AP] Button pressed, checking hold time..."));
    unsigned long start = millis();
    while (digitalRead(BTN_AP) == LOW) {
        if (millis() - start >= AP_BTN_HOLD_MS) {
            Serial.println(F("[AP] Button held for 3 s"));
            while (digitalRead(BTN_AP) == LOW) delay(10);   // wait for release
            return true;
        }
        delay(10);
    }
    Serial.println(F("[AP] Released too early"));
    return false;
}

static void startAPMode() {
    Serial.println(F("\n[AP] Starting Access Point mode"));

    // Stop everything that talks to the network / RS-485.
    if (mqttConnected()) {
        if (_useLteMqtt()) { /* LteMqttManager disconnects internally */ }
        else mqttManager.mqtt.disconnect();
    }
    modbusHandler.abortPublish();

    // WiFi off, then restart as AP. Other interfaces (ETH/LTE) are cleaned
    // up by the reboot that follows after the user saves settings.
    WiFi.disconnect(true);
    delay(100);
    WiFi.mode(WIFI_AP);
    WiFi.softAPConfig(AP_LOCAL_IP, AP_GATEWAY, AP_SUBNET);
    WiFi.softAP(AP_SSID, AP_PASSWORD);

    registerWebRoutes();
    server.begin();
    apModeActive = true;

    Serial.printf("[AP] SSID: %s  Password: %s\n", AP_SSID, AP_PASSWORD);
    Serial.printf("[AP] Open http://%s in your browser\n", WiFi.softAPIP().toString().c_str());
}

// ─── Helpers copied 1:1 from the ESP8266 firmware ────────────────────────────
// Given a topic and its fixed prefix (e.g. "<ID>/Setconfig/G"), returns the
// 0-based group index, or -1 if it isn't a valid group topic.
int _parseGroupIndex(const String& topicStr, const char* prefix) {
    size_t prefixLen = strlen(prefix);
    if (!topicStr.startsWith(prefix)) return -1;

    String tail = topicStr.substring(prefixLen);
    if (tail.length() == 0) return -1;
    for (size_t i = 0; i < tail.length(); i++) {
        if (!isDigit(tail[i])) return -1;   // rejects ".../G1/res" tails
    }
    int groupNum = tail.toInt();            // 1-based
    if (groupNum < 1 || groupNum > MODBUS_GROUP_COUNT) return -1;
    return groupNum - 1;
}

// publishInterval (ms) -> "N Sec" / "N Min" / "N Hrs"
String _formatPublishInterval(unsigned long intervalMs) {
    unsigned long totalSeconds = intervalMs / 1000UL;
    if (totalSeconds < 60UL) return String(totalSeconds) + " Sec";
    unsigned long totalMinutes = totalSeconds / 60UL;
    if (totalMinutes < 60UL) return String(totalMinutes) + " Min";
    return String(totalMinutes / 60UL) + " Hrs";
}

// ─── FOTA from a URL (<ID>/FOTA) ─────────────────────────────────────────────
// Blocking by design: everything else waits until this resolves.
// Exactly one message goes out on FOTA_RESPONSE per call:
//   "1" -> flashed OK, rebooting      any other text -> why it did NOT happen
bool otaInProgress = false;

void handleFotaUpdate(const String& url) {         
    otaInProgress = true;
    modbusHandler.abortPublish();

    Serial.printf("[FOTA] requested url=%s freeHeap=%u\n", url.c_str(), (unsigned)ESP.getFreeHeap());

    if (url.length() == 0 || !(url.startsWith("http://") || url.startsWith("https://"))) {
        mqttPublish(FOTA_RESPONSE, "Invalid URL");
        otaInProgress = false;
        return;
    }

    // Heap safety margin, checked BEFORE any network activity (TLS needs ~40 KB).
    const uint32_t MIN_FREE_HEAP_FOR_OTA = 50000;
    uint32_t freeHeapNow = ESP.getFreeHeap();
    if (freeHeapNow < MIN_FREE_HEAP_FOR_OTA) {
        char msg[64];
        snprintf(msg, sizeof(msg), "Low memory: freeHeap=%u", (unsigned)freeHeapNow);
        mqttPublish(FOTA_RESPONSE, msg);
        otaInProgress = false;
        return;
    }

    std::unique_ptr<WiFiClientSecure> secureClient;
    WiFiClient plainClient;
    WiFiClient* netClient = &plainClient;

    if (url.startsWith("https://")) {
        secureClient.reset(new WiFiClientSecure());
        secureClient->setInsecure();   // no cert store carried on this device
        netClient = secureClient.get();
    }

    HTTPClient http;
    http.setTimeout(15000);
    http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
    if (!http.begin(*netClient, url)) {
        mqttPublish(FOTA_RESPONSE, "Could not open connection");
        otaInProgress = false;
        return;
    }

    int httpCode = http.GET();
    if (httpCode != HTTP_CODE_OK) {
        char msg[48];
        snprintf(msg, sizeof(msg), "Download failed, HTTP %d", httpCode);
        mqttPublish(FOTA_RESPONSE, msg);
        http.end();
        otaInProgress = false;
        return;
    }

    int contentLength = http.getSize();
    if (contentLength <= 0) {
        mqttPublish(FOTA_RESPONSE, "Unknown or zero file size");
        http.end();
        otaInProgress = false;
        return;
    }

    uint32_t freeSketchSpace = (ESP.getFreeSketchSpace() - 0x1000) & 0xFFFFF000;
    if ((uint32_t)contentLength > freeSketchSpace) {
        char msg[80];
        snprintf(msg, sizeof(msg), "File too large: %d > %u available",
                 contentLength, (unsigned)freeSketchSpace);
        mqttPublish(FOTA_RESPONSE, msg);
        http.end();
        otaInProgress = false;
        return;
    }

    if (!Update.begin((uint32_t)contentLength, U_FLASH)) {
        char msg[80];
        snprintf(msg, sizeof(msg), "Update.begin failed: %s", Update.errorString());
        mqttPublish(FOTA_RESPONSE, msg);
        http.end();
        otaInProgress = false;
        return;
    }

    // Stream the body straight into flash — never buffer the whole image in RAM.
    auto* stream = http.getStreamPtr();
    uint8_t buf[1024];
    int written = 0;
    unsigned long lastData = millis();
    const unsigned long STALL_TIMEOUT_MS = 15000;

    while (http.connected() && written < contentLength) {
        size_t avail = stream->available();
        if (avail > 0) {
            size_t toRead = avail > sizeof(buf) ? sizeof(buf) : avail;
            int n = stream->readBytes(buf, toRead);
            if (n > 0) {
                if (Update.write(buf, n) != (size_t)n) {
                    char msg[80];
                    snprintf(msg, sizeof(msg), "Flash write failed: %s", Update.errorString());
                    mqttPublish(FOTA_RESPONSE, msg);
                    Update.abort();
                    http.end();
                    otaInProgress = false;
                    return;
                }
                written += n;
                lastData = millis();
            }
        } else if (millis() - lastData > STALL_TIMEOUT_MS) {
            mqttPublish(FOTA_RESPONSE, "Download stalled");
            Update.abort();
            http.end();
            otaInProgress = false;
            return;
        }
        delay(1);   // feed the watchdog / let the network stack breathe
    }
    http.end();

    if (written != contentLength) {
        char msg[80];
        snprintf(msg, sizeof(msg), "Incomplete download: %d/%d bytes", written, contentLength);
        mqttPublish(FOTA_RESPONSE, msg);
        Update.abort();
        otaInProgress = false;
        return;
    }

    if (!Update.end(true)) {
        char msg[80];
        snprintf(msg, sizeof(msg), "Update failed: %s", Update.errorString());
        mqttPublish(FOTA_RESPONSE, msg);
        otaInProgress = false;
        return;
    }

    mqttPublish(FOTA_RESPONSE, "1");   // tell the broker BEFORE rebooting
    delay(500);
    ESP.restart();
}

// ─── ISO-8601 UTC string -> unix epoch (reply of Sarayu/Timestamp/res) ───────
static long _daysFromCivilUTC(int y, unsigned m, unsigned d) {
    y -= (m <= 2) ? 1 : 0;
    long     era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097L + (long)doe - 719468L;
}

// "YYYY-MM-DDTHH:MM:SS[.mmm][+00:00]" -> epoch seconds (UTC); 0 on parse failure.
static time_t _parseIsoTimestampToEpoch(const String& iso) {
    int y, mo, d, h, mi, s, ms = 0;
    int n = sscanf(iso.c_str(), "%d-%d-%dT%d:%d:%d.%d", &y, &mo, &d, &h, &mi, &s, &ms);
    if (n < 6) return 0;
    if (mo < 1 || mo > 12 || d < 1 || d > 31 || h < 0 || h > 23 ||
        mi < 0 || mi > 59 || s < 0 || s > 60) {
        return 0;
    }
    long days = _daysFromCivilUTC(y, (unsigned)mo, (unsigned)d);
    return (time_t)(days * 86400L + h * 3600L + mi * 60L + s);
}

// The ESP32 system clock is used by TLS certificate validation. There is no NTP
// in this firmware (time comes over MQTT), so seed the clock from the build
// date until the first MQTT time reply arrives.
static void setSystemClock(time_t epoch) {
    struct timeval tv = { epoch, 0 };
    settimeofday(&tv, NULL);
}

static void seedClockFromBuildTime() {
    if (time(nullptr) > 1600000000) return;
    struct tm t = {};
    if (strptime(__DATE__ " " __TIME__, "%b %d %Y %H:%M:%S", &t)) {
        setSystemClock(mktime(&t));
    }
}

// ─── MQTT callback ───────────────────────────────────────────────────────────
void mqttCallback(char* topic, uint8_t* payload, unsigned int length) {
    String topicStr = String(topic);

    Serial.printf("[MQTT] rx topic=%s len=%u freeHeap=%u\n", topic, length, (unsigned)ESP.getFreeHeap());

    // 1a. Modbus config DELETE — any group (<ID>/Setconfig/G<N>/Del).
    //     Acks "1" on THAT group's own .../Del/Ack topic.
    if (topicStr.startsWith(DEVICE_CONFIGURATION_PREFIX) &&
        topicStr.endsWith(DEVICE_CONFIGURATION_DEL_SUFFIX)) {
        String baseTopic = topicStr.substring(
            0, topicStr.length() - strlen(DEVICE_CONFIGURATION_DEL_SUFFIX));
        int g = _parseGroupIndex(baseTopic, DEVICE_CONFIGURATION_PREFIX);
        if (g >= 0) {
            modbusHandler.deleteGroup(g);
            mqttPublish(deviceConfigDelAckTopic(g).c_str(), "1");
        }
        return;
    }

    // 2. Modbus config chunk — any group (<ID>/Setconfig/G<N>).
    //    Handled FIRST and WITHOUT copying the payload into a String.
    if (topicStr.startsWith(DEVICE_CONFIGURATION_PREFIX)) {
        int g = _parseGroupIndex(topicStr, DEVICE_CONFIGURATION_PREFIX);
        if (g >= 0 && rtuProtocolOn()) {
            modbusHandler.writeGroupConfig(g, (const char*)payload, length);
            mqttPublish(deviceConfigAckTopic(g).c_str(), "1");
        }
        return;
    }

    // 2a. Modbus TCP config DELETE — any group (<ID>/SetconfigTCP/G<N>/Del).
    if (topicStr.startsWith(TCP_DEVICE_CONFIGURATION_PREFIX) &&
        topicStr.endsWith(DEVICE_CONFIGURATION_DEL_SUFFIX)) {
        String baseTopic = topicStr.substring(
            0, topicStr.length() - strlen(DEVICE_CONFIGURATION_DEL_SUFFIX));
        int g = _parseGroupIndex(baseTopic, TCP_DEVICE_CONFIGURATION_PREFIX);
        if (g >= 0) {
            modbusTcpHandler.deleteGroup(g);
            mqttPublish(tcpDeviceConfigDelAckTopic(g).c_str(), "1");
        }
        return;
    }

    // 2b. Modbus TCP config chunk — any group (<ID>/SetconfigTCP/G<N>).
    if (topicStr.startsWith(TCP_DEVICE_CONFIGURATION_PREFIX)) {
        int g = _parseGroupIndex(topicStr, TCP_DEVICE_CONFIGURATION_PREFIX);
        if (g >= 0 && tcpProtocolOn()) {
            modbusTcpHandler.writeGroupConfig(g, (const char*)payload, length);
            mqttPublish(tcpDeviceConfigAckTopic(g).c_str(), "1");
        }
        return;
    }

    // Every other topic carries a short payload.
    String message;
    message.reserve(length);
    for (unsigned int i = 0; i < length; i++) message += (char)payload[i];

    // 3. Publish interval (seconds)
    if (topicStr == PUBLISH_DELAY) {
        publishInterval = (unsigned long)message.toInt() * 1000UL;
        savePublishInterval(publishInterval);

    // 3a. Publish interval, human-readable
    } else if (topicStr == PUBLISH_DELAY_DETAILS) {
        String details = _formatPublishInterval(publishInterval);
        mqttPublish(PUBLISH_DELAY_DETAILS_RES, details.c_str());

    // 4. Per-group Readconfig (<ID>/Readconfig/G<N>)
    } else if (topicStr.startsWith(CHECK_DEVICE_CONFIGURATION_PREFIX)) {
        int g = _parseGroupIndex(topicStr, CHECK_DEVICE_CONFIGURATION_PREFIX);
        if (g >= 0) {
            if (_useLteMqtt()) {
                modbusHandler.publishGroupConfig(mqttPublish, g);
            } else {
                modbusHandler.publishGroupConfig(mqttManager.mqtt, g);
            }
        }

    // 4a. Per-group TCP Readconfig (<ID>/ReadconfigTCP/G<N>)
    } else if (topicStr.startsWith(TCP_CHECK_DEVICE_CONFIGURATION_PREFIX)) {
        int g = _parseGroupIndex(topicStr, TCP_CHECK_DEVICE_CONFIGURATION_PREFIX);
        if (g >= 0) {
            if (_useLteMqtt()) {
                modbusTcpHandler.publishGroupConfig(mqttPublish, g);
            } else {
                modbusTcpHandler.publishGroupConfig(mqttManager.mqtt, g);
            }
        }

    // 6. Set location
    } else if (topicStr == LOCATION) {
        saveLocation(message);

    // 7. Read location
    } else if (topicStr == LOCATION_DETAILS) {
        String loc = loadLocation();
        mqttPublish(LOCATION_DETAILS_RES, loc.c_str());

    // 8. Ping / Test
    } else if (topicStr == TEST_TOPIC) {
        mqttPublish(TEST_RESPONSE, "1");

    // 8a. Firmware version query
    } else if (topicStr == VERSION_TOPIC) {
        String ver = loadVersion();
        mqttPublish(VERSION_RESPONSE, ver.c_str());

    // 9a. Reset Modbus RTU data only (payload "1")
    } else if (topicStr == RESET_CONFIG_RTU) {
        if (message == "1") {
            modbusHandler.resetConfig();          // all RTU groups: RAM + flash
        }

    // 9b. Reset Modbus TCP data only (payload "1")
    } else if (topicStr == RESET_CONFIG_TCP) {
        if (message == "1") {
            modbusTcpHandler.resetConfig();       // all TCP groups: RAM + flash, closes socket
            eraseTcpModeSettings();               // stored TCP port/interface -> defaults
        }

    // 8b. Modbus TCP connection config — payload "port,iface"  (iface: 0=ETH 1=WiFi)
    } else if (topicStr == MODBUS_TCP_TOPIC) {
        // Accepted payloads: "512,0" "512,1" "512,ETH" "512,WIFI" (case-insensitive).
        // The ack "1" is sent ONLY when the payload was valid and stored.
        int comma = message.indexOf(',');
        if (comma > 0) {
            String portStr  = message.substring(0, comma);
            String ifaceStr = message.substring(comma + 1);
            portStr.trim();
            ifaceStr.trim();
            ifaceStr.toUpperCase();

            long port  = portStr.toInt();
            int  iface = -1;
            if (ifaceStr == "0" || ifaceStr == "ETH" || ifaceStr == "ETHERNET")      iface = 0;
            else if (ifaceStr == "1" || ifaceStr == "WIFI" || ifaceStr == "WI-FI")   iface = 1;

            if (port >= 1 && port <= 65535 && iface >= 0) {
                localSettings.tcp_port  = (uint16_t)port;
                localSettings.tcp_iface = (uint8_t)iface;
                saveLocalSettings(localSettings);
                mqttPublish(MODBUS_TCP_ACK, "1");
            }
        }

    // 8c. Modbus TCP mode read — reply with current stored config
    } else if (topicStr == MODBUS_TCP_READ_TOPIC) {
        // Reply "<port>,<0|1>" (0 = Ethernet, 1 = WiFi) — the active values,
        // i.e. the stored ones or the defaults 502,0.
        String resp = String(localSettings.tcp_port) + "," + String(localSettings.tcp_iface);
        mqttPublish(MODBUS_TCP_READ_RESPONSE, resp.c_str());

    // 9a. GPS location request (IP-based lookup, replied on GPS_TOPIC_RES)
    } else if (topicStr == GPS_TOPIC) {
        if (_useLteMqtt()) gpsLocator.handleRequest(mqttPublish);
        else               gpsLocator.handleRequest(mqttManager);

    // 9a-2. LTE SIM data balance / plan / validity (BALANCE_TOPIC -> BALANCE_RESPONSE)
    } else if (topicStr == BALANCE_TOPIC) {
        String m = message;
        m.trim();
        Serial.printf("[Balance] rx payload=\"%s\" active=%s lteMqtt=%d\n",
                      m.c_str(), netMgr.activeName(), _useLteMqtt() ? 1 : 0);
        if (m == "1" || (m.startsWith("*") && m.endsWith("#"))) {
            if (!_useLteMqtt()) {
                mqttPublish(BALANCE_RESPONSE, "LTE not active");
            } else {
                const char* customCode = (m == "1") ? nullptr : m.c_str();
                lteMqttMgr.startBalanceQuery(customCode);
            }
        }

    // 9a-3. Configure LTE recharge plan (PLAN_TOPIC -> PLAN_RESPONSE)
    // Format: "days,dailyMB,totalMB" (e.g. "28,1536,0"), "days,dailyMB", "days", or "0"/"clear".
    } else if (topicStr == PLAN_TOPIC) {
        String m = message;
        m.trim();
        String lo = m;
        lo.toLowerCase();
        if (lo == "0" || lo == "clear") {
            clearLtePlanConfig();
            lteMqttMgr.resetPlanCounters();
            mqttPublish(PLAN_RESPONSE, "Plan cleared");
        } else {
            // Parse up to 3 comma-separated unsigned integers
            long vals[3] = { 0, 0, 0 };
            int count = 0;
            bool valid = m.length() > 0;
            bool done = false;
            int pos = 0;
            while (valid && count < 3) {
                int comma = m.indexOf(',', pos);
                String tok = (comma < 0) ? m.substring(pos) : m.substring(pos, comma);
                tok.trim();
                if (tok.length() == 0) { valid = false; break; }
                for (size_t i = 0; i < tok.length(); i++) {
                    if (!isDigit((unsigned char)tok[i])) { valid = false; break; }
                }
                if (!valid) break;
                vals[count++] = tok.toInt();
                if (comma < 0) { done = true; break; }
                pos = comma + 1;
            }
            if (valid && done && count >= 1 &&
                vals[0] >= 1 && vals[0] <= 3650) {
                uint32_t utcNow = (lastKnownTime > 1600000000)
                    ? (uint32_t)(lastKnownTime + ((millis() - lastKnownMillis) / 1000UL))
                    : 0;
                ltePlan.valid_days       = (uint16_t)vals[0];
                ltePlan.daily_mb         = (count >= 2 && vals[1] >= 0) ? (uint32_t)vals[1] : 0;
                ltePlan.total_mb         = (count >= 3 && vals[2] >= 0) ? (uint32_t)vals[2] : 0;
                ltePlan.start_epoch      = utcNow;
                ltePlan.day_num          = utcNow ? ((utcNow + 19800UL) / 86400UL) : 0;
                ltePlan.total_bytes      = 0;
                ltePlan.day_bytes        = 0;
                ltePlan.last_modem_bytes = 0;
                lteMqttMgr.resetPlanCounters();
                saveLtePlanConfig();

                String ack = "Plan saved: " + String(ltePlan.valid_days) + " days";
                if (ltePlan.daily_mb > 0) ack += ", " + String(ltePlan.daily_mb) + " MB/day";
                if (ltePlan.total_mb > 0) ack += ", " + String(ltePlan.total_mb) + " MB total";
                mqttPublish(PLAN_RESPONSE, ack.c_str());
            } else {
                mqttPublish(PLAN_RESPONSE,
                            "Invalid format. Send days,dailyMB,totalMB (e.g. 28,1536,0) or 0 to clear");
            }
        }

    // 9b. Timestamp sync response (Sarayu/Timestamp/res)
    } else if (topicStr == TIMESTAMP_TOPIC_RES) {
        time_t epoch = _parseIsoTimestampToEpoch(message);
        if (epoch > 1600000000) {
            lastKnownTime   = epoch;
            lastKnownMillis = millis();
            setSystemClock(epoch);          // keeps TLS certificate checks happy
            Serial.printf("[Timestamp] synced via MQTT, epoch=%lu (from \"%s\")\n",
                          (unsigned long)epoch, message.c_str());
        } else {
            Serial.printf("[Timestamp] ignored unparseable/implausible reply on %s: \"%s\"\n",
                          TIMESTAMP_TOPIC_RES, message.c_str());
        }

    // 10. FOTA update from a URL
    } else if (topicStr == FOTA_TOPIC) {
        handleFotaUpdate(message);

    // 11. Physical-layer status — reply with currently active interface
    } else if (topicStr == PHYSTATUS_TOPIC) {
        // Reply formats:
        //   WiFi -> WiFi,<ip>,<ssid>,<password>
        //   ETH  -> ETH,<Static|Dynamic>,<ip>
        //   LTE  -> LTE,<apn>
        //   none -> none
        const char* phy = netMgr.activeName();   // "WiFi" | "Ethernet" | "LTE" | "none"
        String reply;
        if (strcmp(phy, "WiFi") == 0) {
            reply = "WiFi," + WiFi.localIP().toString() + "," +
                    currentConfig.wifi_ssid + "," + currentConfig.wifi_password;
        } else if (strcmp(phy, "Ethernet") == 0) {
            reply = String("ETH,") +
                    (currentConfig.eth_ip_mode == "static" ? "Static" : "Dynamic") +
                    "," + ETH.localIP().toString();
        } else if (strcmp(phy, "LTE") == 0) {
            reply = "LTE," + currentConfig.lte_apn;
        } else {
            reply = "none";
        }
        mqttPublish(PHYSTATUS_RESPONSE, reply.c_str());

    // 12. User-choice query — reply with mode + priority from AP config
    } else if (topicStr == USERCHOICE_TOPIC) {
        // Build a human-readable "<mode>,<priority>" string.
        // Mode comes from currentConfig.mode; priority from currentConfig.priority.
        // For single-interface modes the priority field is blank, so omit it.
        String reply = currentConfig.mode;
        if (currentConfig.priority.length() > 0) {
            // Convert internal key (e.g. "ethernet_first") to display form.
            // The portal stores values like "ethernet_first", "lte_first",
            // "wifi_first", "ethernet_wifi_lte", etc.  Map them to arrow notation.
            String pri = currentConfig.priority;
            pri.replace("ethernet_first",    "eth->wifi");
            pri.replace("lte_first",         "lte->wifi");
            pri.replace("wifi_first",        "wifi->eth");
            pri.replace("ethernet_wifi_lte", "eth->wifi->lte");
            pri.replace("ethernet_lte_wifi", "eth->lte->wifi");
            pri.replace("lte_wifi_ethernet", "lte->wifi->eth");
            pri.replace("lte_ethernet_wifi", "lte->eth->wifi");
            pri.replace("wifi_lte_ethernet", "wifi->lte->eth");
            pri.replace("wifi_ethernet_lte", "wifi->eth->lte");
            reply += "," + pri;
        }
        mqttPublish(USERCHOICE_RESPONSE, reply.c_str());

    // 13. Protocol selection: 0 = RTU+TCP, 1 = RTU only, 2 = TCP only
    } else if (topicStr == PROTOCOL_TOPIC) {
        String m = message;
        m.trim();
        if (m == "0" || m == "1" || m == "2") {
            uint8_t proto = (uint8_t)m.toInt();
            if (proto == 1) {
                // RTU only -> erase every Modbus TCP detail from RAM + flash
                modbusTcpHandler.resetConfig();   // groups (RAM + NVS), closes socket
                eraseTcpModeSettings();           // port / interface back to defaults
            } else if (proto == 2) {
                // TCP only -> erase every Modbus RTU detail from RAM + flash
                modbusHandler.resetConfig();
            }
            localSettings.protocol = proto;
            saveLocalSettings(localSettings);
            mqttPublish(PROTOCOL_RESPONSE, "1");
        }
    }
}

// ─── Time sync over MQTT (no NTP) ────────────────────────────────────────────
// Publishes "1" on TIMESTAMP_TOPIC; the server answers on TIMESTAMP_TOPIC_RES.
// Never blocks. Retry once/minute while unsynced, once/hour once synced.
bool requestTimeSync() {
    if (!netMgr.isConnected()) {
        Serial.println(F("[Timestamp] requestTimeSync(): no network, skipping"));
        return (lastKnownTime != 0);
    }

    static unsigned long lastRequestAt = 0;
    static bool          everRequested = false;
    const unsigned long  syncInterval  = 3600000UL;
    const unsigned long  retryInterval = 60000UL;

    unsigned long requiredGap = (lastKnownTime != 0) ? syncInterval : retryInterval;
    if (everRequested && (millis() - lastRequestAt < requiredGap)) {
        return (lastKnownTime != 0);
    }
    everRequested = true;
    lastRequestAt = millis();

    mqttPublish(TIMESTAMP_TOPIC, "1");
    Serial.printf("[Timestamp] requestTimeSync(): published request on %s, lastKnownTime=%lu\n",
                  TIMESTAMP_TOPIC, (unsigned long)lastKnownTime);
    return (lastKnownTime != 0);
}

String getTimestamp(time_t baseTime, unsigned long elapsedMillis) {
    time_t currentTime = (baseTime > 1600000000)
        ? baseTime + (elapsedMillis / 1000)
        : millis() / 1000;

    struct tm* timeinfo = gmtime(&currentTime);
    char buffer[30];
    strftime(buffer, sizeof(buffer), TIMESTAMP_FORMAT, timeinfo);
    return String(buffer);
}

// ─────────────────────────────────────────────────────────────────────────────
//  setup
// ─────────────────────────────────────────────────────────────────────────────
void setup() {
    Serial.begin(115200);
    delay(500);
    Serial.println();
    Serial.println(F("=== Sarayu Gateway (ESP32-S3) booting ==="));
    Serial.printf("[BOOT %lu ms] Firmware: %s | Free heap: %u bytes | PSRAM: %u bytes\n",
                  millis(), FIRMWARE_VERSION, (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getPsramSize());
    Serial.printf("[BOOT %lu ms] MQTT buffer: requested %u bytes, alloc %s, actual size now %u\n",
                  millis(), (unsigned)MQTT_BUFFER_SIZE,
                  mqttManager.bufferAllocated ? "OK" : "FAILED",
                  (unsigned)mqttManager.mqtt.getBufferSize());
    // GPIO
    pinMode(LED_WIFI,   OUTPUT); digitalWrite(LED_WIFI,   LOW);
    pinMode(LED_ETH,    OUTPUT); digitalWrite(LED_ETH,    LOW);
    pinMode(LED_LTE,    OUTPUT); digitalWrite(LED_LTE,    LOW);
    pinMode(LED_MQTT,   OUTPUT); digitalWrite(LED_MQTT,   LOW);
    pinMode(LED_AP,     OUTPUT); digitalWrite(LED_AP,     LOW);
    pinMode(LED_MODBUS, OUTPUT); digitalWrite(LED_MODBUS, LOW);
    pinMode(BTN_AP, INPUT_PULLUP);                    // active LOW

    // Filesystem NO LONGER NEEDED (RAM-only config storage)
    Serial.println(F("[BOOT] Using RAM-only config storage (no LittleFS)"));

    // Settings
    loadNetworkConfig();
    loadMqttSettings();
    loadLocalSettings();
    loadLtePlanConfig();
    publishInterval = loadPublishInterval();
    if (loadVersion() != String(FIRMWARE_VERSION)) saveVersion(FIRMWARE_VERSION);   // keeps <ID>/Version honest after FOTA
    Serial.printf("[BOOT %lu ms] Settings loaded: net=%s pri=%s, broker=%s:%d (%s), interval=%lu ms, RTU=%s\n",
                  millis(), currentConfig.mode.c_str(), currentConfig.priority.c_str(),
                  mqttSettings.host.c_str(), mqttSettings.port,
                  mqttSettings.mode.c_str(), publishInterval, localSettings.rtu_enabled ? "on" : "off");

    // Button held at power-up -> configuration portal only
    if (buttonHeldAtBoot()) {
        startAPMode();
        return;
    }

    // Normal operation
    if (mqttSettings.usesTls()) seedClockFromBuildTime();

    modbusHandler.begin();
    // Load RTU group configs from NVS
    for (int g = 0; g < MODBUS_GROUP_COUNT; g++) {
        String csv = loadRtuGroupConfig(g);
        if (csv.length() > 0) {
            modbusHandler.writeGroupConfig(g, csv.c_str(), csv.length());
        }
    }

    modbusTcpHandler.begin();
    // Load TCP group configs from NVS
    for (int g = 0; g < MODBUS_GROUP_COUNT; g++) {
        String csv = loadTcpGroupConfig(g);
        if (csv.length() > 0) {
            modbusTcpHandler.writeGroupConfig(g, csv.c_str(), csv.length());
        }
    }

    // Configure whichever MQTT manager will be active.
    // Both are configured so a mode change via AP portal takes effect on reboot.
    mqttManager.configure(mqttSettings);
    mqttManager.setCallback(mqttCallback);
    lteMqttMgr.configure(mqttSettings);
    lteMqttMgr.setCallback(mqttCallback);

    simGuardBegin();
    netMgr.begin();                                   // non-blocking: WiFi/Ethernet/LTE come up via sequential priority
    Serial.printf("[BOOT %lu ms] setup() complete\n", millis());
}

// ─────────────────────────────────────────────────────────────────────────────
//  loop
// ─────────────────────────────────────────────────────────────────────────────
void loop() {
    // The portal asked for a restart (after Save / Exit / FOTA); wait until the
    // HTTP reply has been sent.
    if (restartPending && millis() >= restartAt) {
        Serial.println(F("[SYS] Restarting..."));
        delay(100);
        ESP.restart();
    }

    // ── AP button: hold > 3 s while running -> enter AP mode ─────────────────
    // GPIO47 on ESP32-S3 has weak/absent internal pulls, so sample a few times
    // and require a consistent LOW to avoid float noise. A periodic diagnostic
    // prints the raw pin state so you can confirm wiring.
    static unsigned long btnPressStart = 0;
    static bool          btnWasPressed = false;
    static unsigned long _lastBtnDiag  = 0;

    // Debounced read: 3 samples must all be LOW
    bool btnPressed = (digitalRead(BTN_AP) == LOW);
    if (btnPressed) {
        delayMicroseconds(200);
        btnPressed = (digitalRead(BTN_AP) == LOW) && btnPressed;
        delayMicroseconds(200);
        btnPressed = (digitalRead(BTN_AP) == LOW) && btnPressed;
    }

    // Diagnostic every 5s so you can see the button state in the serial monitor
    if (millis() - _lastBtnDiag > 5000) {
        _lastBtnDiag = millis();
        Serial.printf("[AP] BTN_AP(GPIO%d) raw=%d pressed=%d heldFor=%lums\n",
                      BTN_AP, digitalRead(BTN_AP), btnPressed,
                      btnWasPressed ? (millis() - btnPressStart) : 0);
    }

    if (btnPressed) {
        if (!btnWasPressed) {
            btnPressStart = millis();
            btnWasPressed = true;
            Serial.println(F("[AP] Button press detected, hold 3s for AP mode..."));
        } else if (!apModeActive && (millis() - btnPressStart >= AP_BTN_HOLD_MS)) {
            Serial.println(F("\n[AP] Button held — stopping all operations and entering AP mode"));
            startAPMode();
        }
    } else {
        btnWasPressed = false;
    }

    // ── AP mode: only the web server + LEDs run ──────────────────────────────
    if (apModeActive) {
        server.handleClient();
        updateLEDs(false, false, false, false, true);
        return;
    }

    // ── Normal operation ─────────────────────────────────────────────────────
    netMgr.update();
    simGuardUpdate();
    bool wifiOK = netMgr.wifiUp();
    bool ethOK  = netMgr.ethUp();
    bool lteOK  = netMgr.lteUp();
    bool linkOK = wifiOK || ethOK || lteOK;
    bool mqttOK = mqttConnected();
    bool rtuOn  = localSettings.rtu_enabled && rtuProtocolOn();
    bool tcpOn  = tcpProtocolOn();

    // Modbus RTU: runs regardless of network/MQTT state
    if (rtuOn && modbusHandler.hasConfig()) {
        modbusHandler.updateData();
        modbusHandler.processModbusTasks();
    }

    // Modbus TCP polling.
    // Defaults: port 502, interface Ethernet (0) — used immediately when a
    // SetconfigTCP/Gx config arrives, no ModbusTCPMode needed.  ModbusTCPMode
    // overrides port + interface and is persisted to flash.
    //
    // Interface selection: ALWAYS the one chosen by tcp_iface (0=ETH default,
    // 1=WiFi), whatever the main data link is (WiFi / ETH / LTE, any mode
    // incl. "all"). The chosen interface is held up independently of the main
    // sequential WiFi -> ETH -> LTE rotation, which would otherwise shut it
    // down whenever another interface is being tried or is the active link.
    // Physical-link status (ethLinkUp/wifiLinkUp) is used because ethUp()/
    // wifiUp() are gated by the main-mode flags.
    bool tcpIfaceUp = false;
    if (tcpOn && modbusTcpHandler.hasConfig()) {
        const bool useWifi = (localSettings.tcp_iface == 1);
        netMgr.holdSecondary(!useWifi, useWifi);
        tcpIfaceUp = useWifi ? netMgr.wifiLinkUp() : netMgr.ethLinkUp();
        if (!tcpIfaceUp) {
            static unsigned long _lastTcpIfaceTry = 0;
            if (millis() - _lastTcpIfaceTry > 10000) {
                _lastTcpIfaceTry = millis();
                if (useWifi) netMgr.ensureWifi();
                else         netMgr.ensureEth();
            }
        }
    } else {
        netMgr.holdSecondary(false, false);   // nothing needs it any more
    }
    // No interface to poll over (cable pulled, WiFi off, TCP disabled): the
    // last readings are stale, so stop them being published.
    if (!tcpIfaceUp && modbusTcpHandler.hasConfig()) {
        modbusTcpHandler.invalidateAll();
    }
    if (tcpIfaceUp) {
        modbusTcpHandler.updateData();
    }

    // MQTT + data publish
    static bool wasDisconnected = false;   // tracks whether a backup flush is owed

    if (linkOK) {
        if (mqttReconnect()) {
            mqttOK = true;

            // Backup disabled (requires LittleFS)
            wasDisconnected = false;

            mqttLoop();
            simGuardFlush(mqttPublishRetained);
            // Non-blocking publish: handles its own timing and resumes a
            // multi-chunk cycle across iterations.
            // LTE path: publishData uses PubSubClient — not available on LTE.
            // Instead we use the overload that takes a publish function pointer.
            if (rtuOn && modbusHandler.hasConfig()) {
                if (_useLteMqtt()) {
                    modbusHandler.publishData(mqttPublish, publishInterval);
                } else {
                    modbusHandler.publishData(mqttManager.mqtt, publishInterval);
                }
            }
            if (tcpOn && modbusTcpHandler.hasConfig()) {
                if (_useLteMqtt()) {
                    modbusTcpHandler.publishData(mqttPublish, publishInterval);
                } else {
                    modbusTcpHandler.publishData(mqttManager.mqtt, publishInterval);
                }
            }
        } else {
            wasDisconnected = true;
            modbusHandler.abortPublish();
            modbusTcpHandler.abortPublish();
        }
    } else {
        wasDisconnected = true;
        modbusHandler.abortPublish();
        modbusTcpHandler.abortPublish();
    }

    // Offline backup disabled (requires LittleFS)

    updateLEDs(wifiOK, ethOK, lteOK, mqttOK, false);

    // Timestamp sync — only after MQTT is connected
    if (mqttOK) {
        requestTimeSync();
    }

    // Periodic link/heap diagnostic
    static unsigned long lastDiagLog = 0;
    if (linkOK && millis() - lastDiagLog > 30000) {
        lastDiagLog = millis();
        Serial.printf("[Diag] uptime=%lus link=%s", millis() / 1000, netMgr.activeName());
        if (wifiOK) Serial.printf(" RSSI=%ddBm", WiFi.RSSI());
        if (lteOK) Serial.printf(" LTE=up");
        Serial.printf(" freeHeap=%u maxFreeBlock=%u\n",
                      (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
    }
}
