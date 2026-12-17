#ifndef CONFIG_H
#define CONFIG_H

#include <stdio.h>   // snprintf (used by modbusGroupFilePath below)
#include <Arduino.h>
#include <time.h>

// ─── EEPROM MAP (4096 bytes total) ───────────────────────────────────────────
//  Addr    0 –  19  : User SSID        (20 bytes)
//  Addr   20 –  39  : User Password    (20 bytes)
//  Addr   40 –  43  : Publish interval (4 bytes, uint32_t)
//  Addr   44 –  53  : Firmware version (10 bytes)
//  Addr   54 – 3999 : Free / reserved
//  Addr 4000 – 4029 : Location string  (30 bytes)
//  Addr 4030 – 4094 : Free / reserved
//  Addr 4095        : Init flag        (1 byte)
// ─────────────────────────────────────────────────────────────────────────────
// LittleFS (flash filesystem)
//  /Gx.txt : Per-group Modbus tag config (one file per Setconfig/Gx chunk).
//            Number of groups is set by MODBUS_GROUP_COUNT below. Each file
//            stores 8 unquoted comma-separated fields per tag, tags
//            separated by ';'.
//            Files are written in OVERWRITE mode on each Setconfig/Gx chunk.
//            Stream-parsed one tag at a time during queries.
//            Cleared entirely on 8A35D0/Resetconfig.
// ─────────────────────────────────────────────────────────────────────────────

// EEPROM: Validation flag

// EEPROM: WiFi credentials

// EEPROM: Publish interval (uint32_t, milliseconds)
#define DEFAULT_PUBLISH_INTERVAL 5000

// EEPROM: Firmware version string, e.g. "v1", "v2", "v3"...
// Stored/read the same way WiFi credentials are (fixed-size char block).
// Written to flash on every boot (see WiFiManager::begin()) so it always
// reflects whatever firmware is ACTUALLY running — including right after a
// FOTA update — rather than only being set once on first-ever boot.
// Bump FIRMWARE_VERSION below with every release.
#define FIRMWARE_VERSION "v2"

// EEPROM: Location string
// Max length bumped 10 -> 30 chars. Moved from 4070 to 4000 in the process:
// at the old address, 30 bytes would have run 4070-4099, overrunning both
// EEPROM_INIT_FLAG_ADDR (4095) and the 4096-byte EEPROM.begin() size itself.
// 4000 keeps the full 30-byte field safely inside the free/reserved region,
// well clear of the init flag byte.

// LittleFS: Per-group Modbus config files (one file per Setconfig/Gx chunk).
// Each file stores up to (total tags / MODBUS_GROUP_COUNT) tags, 11
// unquoted comma-separated fields per tag, tags separated by ';'.
// Files are written independently; stream-parsed one tag at a time during queries.
//
// ── SINGLE KNOB — this is the only place group count is set ─────────────────
// Was hardcoded to 5 (with G1..G5 individually #define'd by name, and every
// subscribe/dispatch site hand-enumerated to match). Now fully parametric:
// change this one number and file paths, MQTT subscriptions, and topic
// dispatch (mqtt_manager.cpp, wifi_setup.ino) all scale automatically — no
// other hand-edits needed.
// Bumped 10 -> 20 to support 1000 total tags at 50 tags/group — the exact
// same per-group scale already validated in production at 500 tags/10
// groups, just spread across more groups instead of more tags per group.
// MQTT_BUFFER_SIZE (4096 B) headroom, per-group RAM arrays, and the 2 MB
// LittleFS backup budget below are all sized off TOTAL tag count, not
// group count, so none of them need to change for this.

#define MODBUS_GROUP_COUNT 20

// Upper bound on the number of DISTINCT (baudRate,dataBits,parity,stopBits)
// combinations ModbusHandler::_rebuildPollOrder() can track at once across
// the whole device — i.e. how many different slave serial configs can share
// the one physical RS-485 line and still be polled correctly. Generously
// sized: realistic deployments mix a handful of standard bauds (9600,
// 19200, 38400, 57600, 115200, ...) with 1-2 framing variants at most. Not
// a per-slave limit — many slaves can share one bucket if they use the same
// baud/framing; this only caps how many DIFFERENT combos can coexist.

#define MODBUS_MAX_SERIAL_BUCKETS 16

// Returns the LittleFS path for group `groupIndex` (0-based, 0="/G1.txt").
// Replaces the old individually-named MODBUS_CONFIG_FILE_G1..G5 defines and
// the fixed-size MODBUS_GROUP_FILES[] array. `inline` so this header can be
// included from multiple .cpp files without multiple-definition link errors.
// Was: `return "/G" + String(groupIndex + 1) + ".txt";` — a heap-allocated
// String built from concatenation. Harmless-looking, but this function is
// called from updateData() and onModbusResult() — EVERY ~100 ms poll tick,
// all day — plus every config write/reinit/reset/backup pass. That's a
// steady, continuous stream of small malloc+free pairs (a few bytes,
// slightly different size each call as groupIndex varies) running
// indefinitely in the background. On an ESP8266's small, non-compacting
// heap, that steady drip is exactly what chops any larger free run into
// pieces smaller than MIN_SAFE_FREE_BLOCK — this was confirmed in the
// field: freeHeap plateaued around 2.5-2.8 KB after G1/G2 and never
// recovered, while getMaxFreeBlockSize() stayed below the 2048-byte
// safety margin for every subsequent group, permanently, for the rest of
// the boot (a reboot resets the layout; the same fragmentation then
// re-accumulates over time as polling continues).
//
// Fixed-size stack buffer, no allocation, ever. `buf` must be at least
// MODBUS_PATH_BUFLEN bytes (covers "/G" + up to 3 digits + ".txt" + NUL;
// MODBUS_GROUP_COUNT would need to reach 1000 before this needs bumping).
#define MODBUS_PATH_BUFLEN 12

// ─────────────────────────────────────────────────────────────────────────────
//  Modbus retry policy
//  On a failed query the same tag is retried IMMEDIATELY (no backoff, no
//  queue) up to MODBUS_MAX_RETRY_ATTEMPTS times, then abandoned for this
//  sweep. On a successful query the next tag is also issued immediately
//  (no enforced 100ms gap). The 100ms gate in updateData() only applies
//  when no retry is pending AND the previous query succeeded — it is the
//  normal steady-state inter-query spacing, not a minimum wait after every
//  result. This keeps the bus as busy as it can be while still leaving
//  100ms of breathing room between consecutive sweeps of the full tag set.
// ─────────────────────────────────────────────────────────────────────────────
// Maximum retry attempts on failure before moving to the next tag.
// Attempt 1 = original query; attempts 2..MODBUS_MAX_RETRY_ATTEMPTS = retries.
#define MODBUS_MAX_RETRY_ATTEMPTS   3
inline void modbusGroupFilePath(int groupIndex, char* buf, size_t bufLen) {
    snprintf(buf, bufLen, "/G%d.txt", groupIndex + 1);
}

// LED pins (match Wi-Fi Board Configuration table)
const int LED_MODBUS = 7;   // Modbus query result LED
const int LED_WIFI   = 4;   // WiFi connected LED
const int LED_ETH    = 15;  // Ethernet connected LED
const int LED_LTE    = 40;  // LTE connected LED
const int LED_MQTT   = 5;   // MQTT connected LED
const int LED_AP     = 6;   // AP mode LED

// Button pin
const int BTN_AP     = 47;  // hold > 3 s to enter AP mode (active LOW)

// AP mode settings
#define AP_SSID        "Sarayu-Gateway"
#define AP_PASSWORD    "sarayu123"
#define AP_BTN_HOLD_MS 3000          // hold duration to trigger AP mode

// FOTA password — required to access the firmware upload page in AP mode
#define FOTA_PASSWORD  "AC4A88"

// Static IP for Config_AP — always reachable at this address
#define AP_LOCAL_IP    IPAddress(192, 168, 4,   1)
#define AP_GATEWAY     IPAddress(192, 168, 4,   1)
#define AP_SUBNET      IPAddress(255, 255, 255, 0)

// Modbus RS-485 pins
#define RX_PIN    18   // RS485 RO  -> ESP32-S3 UART1 RX
#define TX_PIN    17   // RS485 DI  -> ESP32-S3 UART1 TX
#define DE_RE_PIN 16   // RS485 DE+RE (tied together)

// PubSubClient's internal RX/TX buffer, held fixed from boot — no more
// growing/shrinking around a Setconfig/Gx batch (that was the old
// ConfigMode=1/0 mechanism; removed since the idle size below is already
// big enough for a full group chunk, so there was nothing left to resize
// for). This is the ONE buffer that must be big enough to hold a full
// Setconfig/Gx packet (topic + MQTT header + payload) for THIS
// deployment's actual tags-per-group, or the library silently drops
// anything over the limit — no error, no callback, nothing on the wire.
// PubSubClient's own built-in default is only 256 bytes.
//
// Sized for ~50 tags/group in practice — confirmed from real traffic:
// Setconfig/Gx chunks arriving at ~2.1 KB for 50 tags. This holds at
// MODBUS_GROUP_COUNT=20 groups / 1000 total tags just as it did at 10
// groups / 500 tags, since the per-group tag count (and therefore the
// buffer math) is unchanged — only the group count doubled.
// Payload math (10 CSV fields/tag, ';'-separated):
//   short names (t1,...)             ~35 B/tag  ->  80 tags ~2.8 KB
//   generous names (15-char tag)     ~50 B/tag  ->  80 tags ~4.0 KB
// +  ~30 B MQTT fixed/variable header + topic string.
// 4096 (4 KB) still covers roughly 15-25% more tags per group than what's
// actually being sent today. It's also enough for every plain
// mqtt.publish() call made during normal operation:
//   - DATA_TOPIC chunks:    DATA_CHUNK_SIZE (100) tags x ~20 B ~ 2.0-2.1 KB
//   - BACKUP_TOPIC chunks:  capped at BACKUP_CHUNK_MAX_CHARS = 3500 B
//   - everything else (WiFi creds, ping, version, location) is well under
//     1 KB
// Small enough to allocate safely during global construction (this is
// requested in MQTTManager's constructor, which runs before setup(),
// before Serial.begin(), before WiFi/lwIP have carved out their own share
// of the ESP8266's heap — a much bigger buffer requested there was the
// original boot-crash cause), large enough that nothing during normal
// operation gets silently dropped. If a single group's tag count grows
// well past ~80, raise this accordingly.
// ─── W5500 Ethernet (SPI) — pins taken from the original S3 sketch ──────────
#define W5500_CS    10
#define W5500_RST   9
#define W5500_INT   -1   // INT not wired -> driver polls the chip
#define SPI_MOSI    11
#define SPI_MISO    13
#define SPI_SCK     12

#define NETWORK_TIMEOUT_MS 20000UL   // per-interface connect timeout (WiFi/Ethernet/LTE)

// ─── EC200U LTE modem (UART2) ──────────────────────────────────────────────
//  7Semi EC200U-CN LTE 4G Cat-1 GNSS Mini Industrial Modem (USB-C)
//  Connected via UART2 on the ESP32-S3.
//
//  EC200U pin → ESP32-S3 pin
//  ─────────────────────────
//  EC200U TX  → GPIO 14  (ESP32-S3 UART2 RX)
//  EC200U RX  ← GPIO 21  (ESP32-S3 UART2 TX)
//  EC200U RST → GPIO 8   (active-LOW reset, if exposed on the breakout)
//  EC200U GND → GND
//  EC200U 5V  → 5V supply (external 5V or ESP32-S3 5V/VIN pin)
//
//  Uses the built-in PPP library from arduino-esp32 core 3.x.
//  Requires "PPP" support enabled in the board configuration
//  (Tools menu → it's on by default in core 3.x).
//  If the PPP library is not available, set ENABLE_LTE to 0.

#define ENABLE_LTE          1
#define LTE_TX_PIN          21    // ESP32-S3 TX → EC200U RX
#define LTE_RX_PIN          14    // ESP32-S3 RX ← EC200U TX
#define LTE_RST_PIN         8     // EC200U reset (active LOW, -1 if not wired)
#define LTE_KEY_PIN         48    // EC200U PWRKEY (pull LOW 2s to power on, -1 if not wired)
#define LTE_UART_NUM        2     // UART2 (UART1 is used by Modbus RS-485)
#define LTE_BAUD_RATE       115200
#define LTE_RST_ACTIVE_LOW  true
#define LTE_RST_DELAY_MS    200   // hold reset pin for this many ms
#define LTE_BOOT_DELAY_MS   3000  // wait for modem to boot after reset
#define LTE_KEY_PULSE_MS    2000  // hold PWRKEY LOW for 2 seconds to power on
#define LTE_KEY_BOOT_MS     5000  // wait for modem to boot after PWRKEY pulse

// Bounded-retry limits for the non-blocking LTE bring-up (net_manager.cpp)
#define LTE_CONNECT_TIMEOUT_MS 90000UL // whole LTE attempt: AT probe + SIM + registration + data
#define LTE_AT_PROBE_MS        12000UL // wait for AT reply before escalating (PWRKEY, then RST)
#define LTE_REG_TIMEOUT_MS     60000UL // max wait for EPS registration (CEREG 1 or 5)
#define LTE_HEALTH_CHECK_MS    15000UL // data-link check interval while LTE is connected

#define MQTT_BUFFER_SIZE 4096

// MQTT broker
#define IP             "sarayuiiot.in"   // use hostname — resolves to IPv6 on Jio LTE
#define PORT            1883
#define MQTT_USER_NAME "Sarayu"
#define MQTT_PASSWORD  "IOTteam@123"

// ─── MQTT topics ──────────────────────────────────────────────────────────────
// Device identifier used as the MQTT topic prefix for this gateway.
// Change this one value to re-target all topics for a different unit —
 #define DEVICE_ID "AC4A88"

// Modbus config chunks — one topic per group (G1…GN, N=MODBUS_GROUP_COUNT)
// Format per tag (8 unquoted comma-separated fields, tags separated by ';'):
//   ParameterName,slaveId,functionCode,address,dataType,length,
//   baudRate,serialConfig
// serialConfig is the combined data-bits/parity/stop-bits string, e.g. "8N1", "8E2".
// No scaleFactor/decimal fields anymore — the gateway publishes the raw
// Modbus register value exactly as read, unscaled, with no decimal
// truncation/rounding applied. This removes a math step (and its latency)
// from every poll: read register -> publish, nothing in between.
//
// Compact wire format (saves bytes per tag over MQTT + on LittleFS):
//   dataType : "i" (int) / "f" (float)      — legacy "int"/"float" still parse fine
//   baudRate : index 1-15 into a fixed lookup table (see _expandBaudRate),
//              e.g. "12"->115200, "7"->9600, "10"->38400
// Supported rates (index : rate):
//    1:110    2:300    3:600    4:1200   5:2400   6:4800   7:9600
//    8:14400  9:19200  10:38400 11:57600 12:115200
//   13:230400 14:460800 15:921600
// Example (two tags):
//   t1,1,4,1024,i,1,12,8N1;t2,1,4,1034,i,1,12,8N1
//
// Was individually #define'd per group (DEVICE_CONFIGURATION_G1..G5). Now
// built from a shared prefix + group number so MODBUS_GROUP_COUNT alone
// controls how many of these exist.

#define DEVICE_CONFIGURATION_PREFIX     DEVICE_ID "/SetconfigRTU/G"

// Returns the Setconfig topic for group `groupIndex` (0-based, 0="...G1").
inline String deviceConfigTopic(int groupIndex) {
    return String(DEVICE_CONFIGURATION_PREFIX) + String(groupIndex + 1);
}

// ── Setconfig Ack topics ────────────────────────────────────────────────────
// On receiving any payload on 8A35D0/Setconfig/Gx, the device stores it
// (see writeGroupConfig) and publishes "1" to 8A35D0/Setconfig/Gx/Ack as an
// acknowledgement that the chunk was received and applied.
#define DEVICE_CONFIGURATION_ACK_SUFFIX "/Ack"

// Returns the Setconfig ACK topic for group `groupIndex` (0-based).
inline String deviceConfigAckTopic(int groupIndex) {
    return String(DEVICE_CONFIGURATION_PREFIX) + String(groupIndex + 1) + DEVICE_CONFIGURATION_ACK_SUFFIX;
}

// ── Setconfig Delete topics ─────────────────────────────────────────────────
// On receiving any payload (including empty) on 8A35D0/Setconfig/Gx/Del,
// the device deletes that group's config file and frees its RAM arrays
// (see ModbusHandler::deleteGroup), then publishes "1" to that SAME group's
// ack topic, 8A35D0/Setconfig/Gx/Del/Ack (e.g. deleting group 5 comes in on
// .../G5/Del and is acked on .../G5/Del/Ack). Other groups are unaffected.
#define DEVICE_CONFIGURATION_DEL_SUFFIX     "/Del"
#define DEVICE_CONFIGURATION_DEL_ACK_SUFFIX "/Del/Ack"

// Returns the Setconfig DELETE topic for group `groupIndex` (0-based).
inline String deviceConfigDelTopic(int groupIndex) {
    return String(DEVICE_CONFIGURATION_PREFIX) + String(groupIndex + 1) + DEVICE_CONFIGURATION_DEL_SUFFIX;
}

// Returns the Setconfig DELETE ACK topic for group `groupIndex` (0-based).
inline String deviceConfigDelAckTopic(int groupIndex) {
    return String(DEVICE_CONFIGURATION_PREFIX) + String(groupIndex + 1) + DEVICE_CONFIGURATION_DEL_ACK_SUFFIX;
}

// There is no batch/Commit gate anymore: each Setconfig/Gx chunk is
// validated, written to its own file, and applied immediately (flat-array
// rebuild + serial reinit + round-robin restart) as soon as it lands.
// Polling/publishing runs off of whatever config currently exists across
// all groups, so a single group landing is enough to start it — you do not
// need to send every group before the device starts polling.

#define PUBLISH_DELAY                   DEVICE_ID "/Delay"              // Set publish interval (seconds)

// Read back the CURRENTLY ACTIVE publish interval as a short human-readable
// string, e.g. "5 Sec" / "10 Min" / "5 Hrs" — the number is left small by
// scaling the unit up (seconds while <60, minutes while <60, hours beyond
// that). Any payload on 8A35D0/Delaydetails triggers a response on
// 8A35D0/Delaydetails/res; the underlying value is still the same
// milliseconds figure 8A35D0/Delay sets and EEPROM_PUBLISH_INTERVAL stores.
#define PUBLISH_DELAY_DETAILS           DEVICE_ID "/Delaydetails"
#define PUBLISH_DELAY_DETAILS_RES       DEVICE_ID "/Delaydetails/res"

// FOTA over MQTT: payload = a plain http(s) URL to a firmware .bin. Only
// meaningful while MQTT is actually connected (i.e. NOT while in AP mode —
// AP mode has no station-side internet uplink to reach either the broker
// or the download URL; AP mode's own FOTA path is the password-gated
// /update/flash web upload in wifi_manager.cpp). On receipt, the device:
//   1. pauses Modbus polling/publishing for the duration,
//   2. checks free heap has enough headroom before touching the network,
//   3. GETs the URL and checks it actually looks like a downloadable,
//      correctly-sized firmware image,
//   4. streams it straight into flash (never buffers the whole file in RAM),
//   5. reports EXACTLY ONE outcome on 8A35D0/FOTA/res: "1" on success
//      (immediately followed by a reboot into the new firmware), or a
//      short human-readable reason (low memory / bad URL / download
//      failed / flash write failed / etc.) on any failure — in which case
//      normal operation simply resumes, nothing was torn down.
#define FOTA_TOPIC                      DEVICE_ID "/FOTA"
#define FOTA_RESPONSE                   DEVICE_ID "/FOTA/res"

// Per-group Readconfig — send anything to Gx topic, get that group's tags back.
// Was individually #define'd per group (CHECK_DEVICE_CONFIGURATION_G1..G5 /
// RESPONSE_DEVICE_CONFIGURATION_G1..G5). Now built from a shared prefix +
// group number, same as DEVICE_CONFIGURATION_PREFIX above.
#define CHECK_DEVICE_CONFIGURATION_PREFIX DEVICE_ID "/ReadconfigRTU/G"

// Returns the Readconfig REQUEST topic for group `groupIndex` (0-based).
inline String checkDeviceConfigTopic(int groupIndex) {
    return String(CHECK_DEVICE_CONFIGURATION_PREFIX) + String(groupIndex + 1);
}

// Returns the Readconfig RESPONSE topic for group `groupIndex` (0-based).
inline String responseDeviceConfigTopic(int groupIndex) {
    return String(CHECK_DEVICE_CONFIGURATION_PREFIX) + String(groupIndex + 1) + "/res";
}

// All tag data is published here, split into fixed-size chunks (see
// DATA_CHUNK_SIZE below) sent back-to-back on THIS SAME topic every publish
// cycle — e.g. 1000 tags / 100 per chunk = 10 messages, one after another,
// each shaped like {t1,1.23;t2,450.00;...}. The receiving side just needs to
// merge all messages it gets on this topic within a cycle; no chunk index is
// sent because every tag name is unique, so simple key-based merging works.
#define DATA_TOPIC                      DEVICE_ID "/RTU/Data"               // All tag data published here

// ─── Modbus TCP config topics (parallel to RTU) ─────────────────────────────
// Same group-based structure as RTU but with TCP-specific field layout.
//
// Format per tag (7 unquoted comma-separated fields, tags separated by ';'):
//   tagName,ipAddress,unitId,functionCode,address,dataType,length
//
// Port is NOT in the tag config — it comes from the MODBUS_TCP_TOPIC payload.
// Example (two tags):
//   T1,192.168.1.10,1,4,1024,i,1;T2,192.168.1.10,1,4,1034,i,1
//
// Topics (DEVICE_ID is the prefix, e.g. AC4A88):
//   <prefix>/SetconfigTCP/Gx        config chunk  → ack  <prefix>/SetconfigTCP/Gx/Ack
//   <prefix>/SetconfigTCP/Gx/Del    delete group  → ack  <prefix>/SetconfigTCP/Gx/Del/Ack
//   <prefix>/ReadconfigTCP/Gx       read request  → resp <prefix>/ReadconfigTCP/Gx/res
#define TCP_DEVICE_CONFIGURATION_PREFIX     DEVICE_ID "/SetconfigTCP/G"

inline String tcpDeviceConfigTopic(int groupIndex) {
    return String(TCP_DEVICE_CONFIGURATION_PREFIX) + String(groupIndex + 1);
}
inline String tcpDeviceConfigAckTopic(int groupIndex) {
    return String(TCP_DEVICE_CONFIGURATION_PREFIX) + String(groupIndex + 1) + DEVICE_CONFIGURATION_ACK_SUFFIX;
}
inline String tcpDeviceConfigDelTopic(int groupIndex) {
    return String(TCP_DEVICE_CONFIGURATION_PREFIX) + String(groupIndex + 1) + DEVICE_CONFIGURATION_DEL_SUFFIX;
}
inline String tcpDeviceConfigDelAckTopic(int groupIndex) {
    return String(TCP_DEVICE_CONFIGURATION_PREFIX) + String(groupIndex + 1) + DEVICE_CONFIGURATION_DEL_ACK_SUFFIX;
}

#define TCP_CHECK_DEVICE_CONFIGURATION_PREFIX DEVICE_ID "/ReadconfigTCP/G"

inline String tcpCheckDeviceConfigTopic(int groupIndex) {
    return String(TCP_CHECK_DEVICE_CONFIGURATION_PREFIX) + String(groupIndex + 1);
}
inline String tcpResponseDeviceConfigTopic(int groupIndex) {
    return String(TCP_CHECK_DEVICE_CONFIGURATION_PREFIX) + String(groupIndex + 1) + "/res";
}

#define TCP_DATA_TOPIC                     DEVICE_ID "/TCP/Data"
#define TCP_BACKUP_TOPIC                   DEVICE_ID "/backup/TCP"

// TCP tag config struct — 7 fields (port removed; port comes from MODBUS_TCP_TOPIC)
// CSV format: tagName,ipAddress,unitId,functionCode,address,dataType,length
// Example: T1,192.168.1.10,1,4,1024,i,1;T2,192.168.1.10,1,4,1034,i,1
#define TCP_FIELDS_PER_TAG 7
struct DeviceConfigTCP {
    String   tagName;       // e.g. "T1"
    String   ipAddress;     // e.g. "192.168.1.10"
    uint8_t  unitId;        // Modbus unit/slave ID
    uint8_t  functionCode;  // 3 or 4
    uint16_t address;       // register address
    uint8_t  dataType;      // MB_TYPE_INT or MB_TYPE_FLOAT
    uint16_t length;        // 1 or 2
};

// Tags per 8A35D0/Data publish message. Kept small on purpose: building one
// giant String for all 1000 tags (~15-20 KB) via repeated concatenation was
// fragmenting the ESP8266's ~80 KB heap and silently truncating the payload
// under memory pressure — which is why only a handful of tags were ever
// actually arriving. Publishing in small, fixed-size chunks means each
// String allocation is tiny (~2 KB) and reused, so the full tag set (up to
// 1000 tags) still goes out every cycle, just as several small messages.
#define DATA_CHUNK_SIZE                 100

// UNUSED as of the non-blocking publishData() rewrite — kept only so any
// external reference to it still compiles. It used to be the delay(500)
// inserted between back-to-back DATA_TOPIC chunk publishes within one
// publishData() call, but that call itself was blocking: 5-10 chunks x
// (chunk time + 500 ms) could stall WiFi/MQTT keep-alive and Modbus
// polling for seconds, causing broker disconnects and watchdog resets —
// the exact "hangs and OOM" this constant's old comment was trying to work
// around. publishData() now sends one chunk per call and simply returns —
// the natural spacing between loop() iterations (Modbus queries, mqtt.loop(),
// etc.) gives the wire the same breathing room a delay() used to, without
// blocking anything.
#define DATA_CHUNK_DELAY_MS             500

// Gateway's own approximate position, resolved on demand from the
// device's public IP via ip-api.com (see gps_locator.h/.cpp) — plain HTTP,
// no WiFi scan, no TLS. Send anything — "1", empty, whatever — to
// GPS_TOPIC and the current location is published back on GPS_TOPIC_RES as
// "latitude,longitude", e.g. "12.9716,77.5946". Not settable by the user;
// this is a read-only status query, same request/response shape as
// LOCATION_DETAILS below (which is a user-supplied free-text label, e.g.
// "Warehouse-3"). Accuracy is city-level at best (IP geolocation, not GPS)
// — see gps_locator.h for the tradeoff.
#define GPS_TOPIC                       DEVICE_ID "/GPS"
#define GPS_TOPIC_RES                   DEVICE_ID "/GPS/res"

// SIM data balance / validity / plan query over EC200U-CN LTE.
// Send "1" to AC4A88/balance; result is published on AC4A88/balance/res.
// Send "days,dailyMB,totalMB" (e.g. "28,1536,0") to AC4A88/SetPlan (or "0"
// to clear) to track validity & daily/total data usage via AT+QGDCNT?.
#define BALANCE_TOPIC                   DEVICE_ID "/balance"
#define BALANCE_RESPONSE                DEVICE_ID "/balance/res"
#define PLAN_TOPIC                      DEVICE_ID "/SetPlan"
#define PLAN_RESPONSE                   DEVICE_ID "/SetPlan/res"
#define SIM_OTP_TOPIC                   DEVICE_ID "/SIM/OTP"

// ── SIM theft alert ──
#define SIM_ALERT_TOPIC   DEVICE_ID "/SIM/Alert"   // retained JSON events
#define STATUS_TOPIC      DEVICE_ID "/Status"      // retained "online" / "offline" (Last Will)
#define SIM_POLL_MS       3000UL
#define SIM_DET_LEVEL     -1   // -1 = no card-detect switch wired; else 0/1 = USIM_DET level with SIM inserted
#define TAMPER_PIN        -1   // lid switch GPIO -> GND (e.g. 2); -1 = not fitted

#define LOCATION                        DEVICE_ID "/SetLocation"        // Set gateway location
#define LOCATION_DETAILS                DEVICE_ID "/ReadLocationdetails"     // Request location
#define LOCATION_DETAILS_RES            DEVICE_ID "/ReadLocationdetails/res" // Response with location
#define TEST_TOPIC                      DEVICE_ID "/Test"               // Ping topic — any data → ack 1
#define TEST_RESPONSE                   DEVICE_ID "/Test/res"           // Ack response (publishes "1")

// Firmware version query — send anything to 8A35D0/Version, get the
// currently-running firmware's version string (e.g. "v1") back on
// 8A35D0/Version/res. The version itself is not settable over MQTT; it's
// baked in at compile time via FIRMWARE_VERSION and mirrored into flash on
// every boot.
#define VERSION_TOPIC                   DEVICE_ID "/Version"
#define VERSION_RESPONSE                DEVICE_ID "/Version/res"
// Two independent reset operations. Payload "1" triggers each one:
//   Resetconfig/RTU : erase ALL Modbus RTU group configs (RAM + flash)
//   Resetconfig/TCP : erase ALL Modbus TCP group configs + TCP port/interface (RAM + flash)
#define RESET_CONFIG_RTU                DEVICE_ID "/Resetconfig/RTU"
#define RESET_CONFIG_TCP                DEVICE_ID "/Resetconfig/TCP"

// Physical-layer status query — send "1" to get the currently active interface.
// Response: "WiFi,<ip>,<ssid>,<password>" | "ETH,<Static|Dynamic>,<ip>" | "LTE,<apn>" | "none"
#define PHYSTATUS_TOPIC                 DEVICE_ID "/Phystatus"
#define PHYSTATUS_RESPONSE              DEVICE_ID "/Phystatus/res"

// User-choice query — send "1" to get the mode + priority chosen in the AP portal.
// Response format: "<mode>,<priority>"  e.g. "wifi+eth,eth->wifi"
// When no priority applies (single-interface mode) the priority field is omitted.
#define USERCHOICE_TOPIC                DEVICE_ID "/Userchoice"
#define USERCHOICE_RESPONSE             DEVICE_ID "/Userchoice/res"

// Modbus protocol selection — payload "0" | "1" | "2":
//   0 = Modbus RTU + Modbus TCP both enabled
//   1 = RTU only; all Modbus TCP flash data is erased
//   2 = TCP only; all Modbus RTU flash data is erased
// The gateway replies "1" on PROTOCOL_RESPONSE once the change is applied.

#define PROTOCOL_TOPIC                  DEVICE_ID "/protocol"
#define PROTOCOL_RESPONSE               DEVICE_ID "/protocol/res"

// Modbus TCP connection config — set via MQTT at runtime.
// New payload format:
//   "port,0"  → use Ethernet  (e.g. "502,0")
//   "port,1"  → use WiFi      (e.g. "502,1")
//
// The port stored here is used for ALL Modbus TCP tags regardless of
// individual tag config.  IP addresses come from the tag configs
// (SetconfigTCP/Gx).  When main network mode is LTE the gateway brings
// up the selected secondary interface (ETH or WiFi) just for Modbus TCP.
// When main mode already matches (WiFi→1, ETH→0) the existing connection
// is reused with no extra setup.
// The gateway replies "1" on the Ack topic after storing.
#define MODBUS_TCP_TOPIC                DEVICE_ID "/ModbusTCPMode"          // Set Modbus TCP port + interface
#define MODBUS_TCP_ACK                  DEVICE_ID "/ModbusTCPMode/Ack"      // Ack after storing
#define MODBUS_TCP_READ_TOPIC           DEVICE_ID "/ModbusTCPModeRead"       // Request current TCP mode
#define MODBUS_TCP_READ_RESPONSE        DEVICE_ID "/ModbusTCPModeRead/res"   // Response: "port,0" (ETH) | "port,1" (WiFi)

// ─── DeviceConfig ─────────────────────────────────────────────────────────────
// Received on 8A35D0/Setconfig/G1..G5 as 8 unquoted comma-separated fields
// per tag, tags separated by ';':
//   ParameterName,slaveId,functionCode,address,dataType,length,
//   baudRate,serialConfig
//
// serialConfig combines dataBits + parity + stopBits in standard Modbus notation:
//   "8N1"  → 8 data bits, No parity,   1 stop bit   (most common)
//   "8E1"  → 8 data bits, Even parity, 1 stop bit
//   "8O1"  → 8 data bits, Odd parity,  1 stop bit
//   "8N2"  → 8 data bits, No parity,   2 stop bits
//   "7E1"  → 7 data bits, Even parity, 1 stop bit
//   etc.
//
// No scaleFactor/decimal fields — the raw register value read from the
// slave is published exactly as-is (int tags as a whole number, float tags
// as the raw IEEE-754 value), same in live publishes and in offline backup.
//
// Example (two tags):
//   t1,1,4,1024,i,1,12,8N1;t2,1,4,1034,i,1,12,8N1
//   (baudRate field "12" -> 115200; see the Compact wire format note above
//   for the full 1-15 index table)
//
// Memory strategy: config is stored ONLY in LittleFS; never fully loaded into RAM.
// ModbusHandler stream-parses one tag at a time from the file during updateData().
// RAM usage for 1000 tags: ~200 bytes (one DeviceConfig on stack) vs ~60 KB (vector).
// ─────────────────────────────────────────────────────────────────────────────
// dataType wire values: 'i' (int) / 'f' (float) — also accepts legacy
// "int"/"float" since only the first character is ever inspected.
enum : uint8_t { MB_TYPE_INT = 0, MB_TYPE_FLOAT = 1 };

struct DeviceConfig {
    String   tagName;       // e.g. "t1"  (CSV field 0 — "ParameterName")
    uint8_t  slaveId;
    uint8_t  functionCode;
    uint16_t address;
    uint8_t  dataType;       // MB_TYPE_INT or MB_TYPE_FLOAT — was `String`.
                             // A String field here meant _parseTagFromFile
                             // did a heap malloc+free for it on EVERY
                             // successful Modbus poll (not just at config
                             // load), since onModbusResult() re-parses the
                             // tag from flash each time. A 1-byte enum
                             // removes that recurring alloc entirely.
    uint16_t length;
    uint32_t baudRate;
    // Combined serial config parsed from field 7, e.g. "8N1"
    uint8_t  dataBits;      // 5-8
    uint8_t  parity;        // 0=none 1=even 2=odd 3=mark 4=space
    uint8_t  stopBits;      // 1 or 2
};

// ─── Field counts ─────────────────────────────────────────────────────────────
// 8 unquoted fields per tag (tags separated by ';', fields by ',').
// This constant is used in _countTagsInFile and _parseTagFromFile.
#define MODBUS_FIELDS_PER_TAG 8

// ─── Offline backup (LittleFS) ────────────────────────────────────────────────
// While MQTT is disconnected, each tag's value is appended to its own
// fixed-size ring-buffer file:  /Bkp/<tagName>.dat   e.g. /Bkp/P1.dat
//
// File layout (20-byte header + N x 4-byte float records, all native-endian):
//   uint32_t writeIdx     - next ring slot to write (wraps at BACKUP_RECORDS_PER_TAG)
//   uint32_t count        - valid records currently stored (<= BACKUP_RECORDS_PER_TAG)
//   uint32_t baseEpoch    - unix time (UTC) of the very first record ever written
//                           to this file (0 if the MQTT timestamp sync,
//                           Sarayu/Timestamp/res, had never succeeded yet)
//   uint32_t intervalSec  - seconds between records (mirrors publishInterval)
//   uint32_t totalWrites  - cumulative record count ever written (used to compute
//                           the true timestamp of the OLDEST record after wraps)
//   float    records[BACKUP_RECORDS_PER_TAG]
//
// File size = 20 + 4*BACKUP_RECORDS_PER_TAG bytes.
// BACKUP_RECORDS_PER_TAG=400 -> ~1.6 KB/tag file. At 1000 tags that is a
// THEORETICAL ~1.6 MB of raw data, sized to fit comfortably inside an
// FS:2MB LittleFS partition alongside the ~60-70 KB used by G1..G5 config
// and LittleFS's own metadata overhead.
// IMPORTANT: actual usable space depends on LittleFS block size and the
// per-file overhead of having ~1000 separate files in one directory, which
// varies by core version. Verify real headroom on your hardware with
// LittleFS.info(fs_info) (totalBytes / usedBytes) rather than trusting this
// number blindly — reduce BACKUP_RECORDS_PER_TAG if FS usage runs too high.
#define BACKUP_DIR              "/Bkp"
#define BACKUP_RECORDS_PER_TAG  400
#define BACKUP_HEADER_BYTES     20

// Replay of the /Bkp backlog (once MQTT reconnects) goes out on a SINGLE
// shared topic instead of one topic per tag. All tags are packed together
// into each message, oldest sample first:
//
//   <isoTimestampOfFirstValueInThisChunk>,t1,v1,v2,...,t2,v1,v2,...,...
//
// i.e. one leading ISO-8601 timestamp (the time of the very first value in
// THIS chunk), followed by repeating (tagName, value, value, ...) groups —
// one group per tag whose samples are included in the chunk. Example:
//   2026-07-07T09:15:00.000+00:00,t1,12.234,12.341,t2,11.113,12.080,...
//
// Tags are appended, oldest sample first, until adding another value would
// push the message past BACKUP_CHUNK_MAX_CHARS — at that point the chunk is
// published as-is and a NEW chunk (new leading timestamp, matching the
// timestamp of whatever value comes next) is started for the remaining
// data. If a single tag's own backlog doesn't fit in one chunk, its data is
// simply split across consecutive chunks; the tag name is repeated at the
// top of every continuation chunk so each message is self-describing.
#define BACKUP_TOPIC             DEVICE_ID "/backup"
#define BACKUP_CHUNK_MAX_CHARS   3500

// Backup-replay status flag. Published "1" the moment publishBackupData()
// starts replaying the /Bkp backlog (right after an MQTT reconnect, BEFORE
// the first BACKUP_TOPIC chunk goes out), and "0" once the ENTIRE backlog
// has been replayed successfully — so a listener can tell "device is
// currently draining its offline backup" apart from normal live-data flow
// on DATA_TOPIC. If a chunk publish fails partway through, this stays at
// "1" (replay is NOT finished — see publishBackupData()/_replayBackupBacklog()
// in modbus_handler.cpp) and the next reconnect's retry will eventually
// send "0" once it actually completes.
// NOTE: this uses prefix "8A38AD" as given — every OTHER topic in this
// firmware (including BACKUP_TOPIC just above) uses prefix "8A35D0".
// Double-check this is intentional before shipping; "8A38AD" does not
// otherwise appear anywhere in this codebase except in a few leftover
// comment typos.
#define BACKUP_STATUS_TOPIC      DEVICE_ID "/backupdates"

// Never let LittleFS usage (config + backup + metadata, the WHOLE partition)
// exceed this percentage. When a NEW tag's backup file needs to be created
// and usage is already at/above this limit, the oldest existing backup file
// is evicted (FIFO, file-level) to make room before creating the new one.
// If eviction still can't bring usage below the limit, that tag is simply
// skipped for the current backup round rather than risking a failed write.
#define BACKUP_FS_USAGE_LIMIT_PCT 90

// How often offline backup samples are written to LittleFS while MQTT is
// disconnected. Fixed at 1 minute regardless of publishInterval — backup
// granularity is intentionally coarser than live-publish granularity so
// that LittleFS write wear and per-interval file overhead stay bounded even
// with 1000 tags. Change this one value to adjust the backup sample rate.
#define BACKUP_INTERVAL_MS  60000UL   // 1 minute

// ─── MQTT-based time sync (needed to timestamp backup data) ──────────────────
// Replaces NTP/SNTP entirely — there is no SNTP client anywhere in this
// firmware. Whenever MQTT is connected, requestTimeSync() publishes "1" on
// TIMESTAMP_TOPIC; a server-side listener is expected to reply on
// TIMESTAMP_TOPIC_RES with the current time as an ISO-8601 UTC string,
// e.g. "2026-07-24T13:16:34.267+00:00". mqttCallback() (Edge485-1000.ino)
// parses that reply (_parseIsoTimestampToEpoch()) into a plain unix epoch
// and captures it into lastKnownTime / lastKnownMillis, same role the old
// NTP path filled — everything downstream (getTimestamp(), the backup FIFO
// logic in modbus_handler.cpp) is unchanged.
#define TIMESTAMP_TOPIC                 "Sarayu/Timestamp"
#define TIMESTAMP_TOPIC_RES             "Sarayu/Timestamp/res"

#define TIMESTAMP_FORMAT "%Y-%m-%dT%H:%M:%S.000+00:00"   // ISO-8601-ish, matches old firmware

extern time_t       lastKnownTime;     // last synced unix time (0 = never synced)
extern unsigned long lastKnownMillis;  // millis() value when lastKnownTime was captured
bool   requestTimeSync();              // publishes a timestamp request over MQTT, rate-limited internally, never blocks
String getTimestamp(time_t baseTime, unsigned long elapsedMillis); // formats a unix time as TIMESTAMP_FORMAT

#endif