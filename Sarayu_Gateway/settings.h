#ifndef SETTINGS_H
#define SETTINGS_H
// ─────────────────────────────────────────────────────────────────────────────
//  Persistent settings (NVS via Preferences)
//
//  Namespace "network" : same keys as the original S3 sketch, so settings
//                        saved by the old firmware survive the upgrade.
//  Namespace "server"  : MQTT broker / security mode / credentials
//  Namespace "local"   : Modbus RTU / TCP switches
//  Namespace "edge485" : publish interval, location, firmware version
//                        (these lived in EEPROM on the ESP8266)
//  TLS certificates disabled (no LittleFS partition available)
// ─────────────────────────────────────────────────────────────────────────────
#include <Arduino.h>
#include <Preferences.h>
#include "config.h"

// ---- network (WiFi / Ethernet / LTE) ----------------------------------------
struct NetworkConfig {
    String mode     = "wifi";        // wifi | ethernet | lte | both | wifi_lte | ethernet_lte | all
    String priority = "wifi_first";  // varies by mode (see PRIORITY_OPTIONS in web_handlers.h)
    int    timeout  = 20;

    String wifi_ssid;
    String wifi_security = "closed"; // open | closed
    String wifi_password;

    String eth_ip_mode = "dhcp";     // dhcp | static
    String eth_ip, eth_netmask, eth_gateway, eth_dns;

    // LTE / EC200U
    String lte_apn;                  // e.g. "internet" (blank = modem/operator default)
    String lte_username;             // APN username (optional, for PAP/CHAP)
    String lte_password;             // APN password (optional)
    String lte_auth   = "auto";      // auto | none | pap | chap
    String lte_pin;                  // SIM PIN (blank if not set)
    String lte_network_pref = "auto"; // auto | lte_only
};

// ---- MQTT broker --------------------------------------------------------------
struct MqttSettings {
    String host = IP;
    String mode = "auth";            // plain | auth | tls | tlsauth
    int    port = PORT;
    String username = MQTT_USER_NAME;
    String password = MQTT_PASSWORD;
    bool usesTls()  const { return mode == "tls"  || mode == "tlsauth"; }
    bool usesAuth() const { return mode == "auth" || mode == "tlsauth"; }
};

// ---- local (Modbus) ---------------------------------------------------------------
struct LocalSettings {
    bool     rtu_enabled = true;
    uint8_t  protocol    = 0;    // 0=RTU+TCP  1=RTU only  2=TCP only (AC4A88/protocol)
    uint16_t tcp_port  = 502;    // Modbus TCP port — default 502 until ModbusTCPMode overrides
    uint8_t  tcp_iface = 0;      // 0=ETH (default)  1=WiFi — set via ModbusTCPMode
};

// ---- LTE recharge plan & local usage tracking (NVS "lteplan") -----------------
struct LtePlanConfig {
    uint16_t valid_days       = 0;      // 0 = no recharge plan configured
    uint32_t daily_mb         = 0;      // daily quota in MB (0 = none)
    uint32_t total_mb         = 0;      // total plan quota in MB (0 = none)
    uint32_t start_epoch      = 0;      // UTC unix epoch when plan started (0 = awaiting time sync)
    uint32_t day_num          = 0;      // IST calendar day ((utc + 19800) / 86400)
    uint64_t total_bytes      = 0;      // cumulative cellular bytes since plan start
    uint64_t day_bytes        = 0;      // cumulative cellular bytes today (IST)
    uint64_t last_modem_bytes = 0;      // last AT+QGDCNT? (sent + recv) reading
    bool     reset_pending    = false;  // reset AT+QGDCNT=0 when LTE serial comes up
};

extern NetworkConfig currentConfig;
extern NetworkConfig previousConfig;
extern MqttSettings  mqttSettings;
extern LocalSettings localSettings;
extern LtePlanConfig ltePlan;

// Protocol selection helpers (AC4A88/protocol): 0=both, 1=RTU only, 2=TCP only.
inline bool rtuProtocolOn() { return localSettings.protocol == 0 || localSettings.protocol == 1; }
inline bool tcpProtocolOn() { return localSettings.protocol == 0 || localSettings.protocol == 2; }

// Returns true when the Modbus TCP interface choice has been configured.
inline bool tcpIfaceConfigured() { return localSettings.tcp_iface <= 1; }

// TLS certificate paths removed (no LittleFS)

// ───────────────────────── helpers ──────────────────────────────────────────────
// fsWriteText / fsReadText removed (no LittleFS)

// ───────────────────────── network ──────────────────────────────────────────────
inline void loadNetworkConfig() {
    Preferences p;
    p.begin("network", true);
    currentConfig.mode          = p.getString("mode", "wifi");
    currentConfig.priority      = p.getString("priority", "wifi_first");
    currentConfig.timeout       = p.getInt("timeout", 20);
    currentConfig.wifi_ssid     = p.getString("wifi_ssid", "");
    currentConfig.wifi_security = p.getString("wifi_sec", "closed");
    currentConfig.wifi_password = p.getString("wifi_pass", "");
    currentConfig.eth_ip_mode   = p.getString("eth_mode", "dhcp");
    currentConfig.eth_ip        = p.getString("eth_ip", "");
    currentConfig.eth_netmask   = p.getString("eth_mask", "");
    currentConfig.eth_gateway   = p.getString("eth_gw", "");
    currentConfig.eth_dns       = p.getString("eth_dns", "");
    currentConfig.lte_apn        = p.getString("lte_apn", "");
    currentConfig.lte_username   = p.getString("lte_user", "");
    currentConfig.lte_password   = p.getString("lte_pass", "");
    currentConfig.lte_auth      = p.getString("lte_auth", "auto");
    currentConfig.lte_pin       = p.getString("lte_pin", "");
    currentConfig.lte_network_pref = p.getString("lte_pref", "auto");

    previousConfig.mode          = p.getString("prev_mode", "");
    previousConfig.priority      = p.getString("prev_pri", "");
    previousConfig.wifi_ssid     = p.getString("prev_ssid", "");
    previousConfig.wifi_security = p.getString("prev_sec", "");
    previousConfig.eth_ip_mode   = p.getString("prev_ethmode", "");
    previousConfig.eth_ip        = p.getString("prev_ip", "");
    previousConfig.eth_netmask   = p.getString("prev_mask", "");
    previousConfig.eth_gateway   = p.getString("prev_gw", "");
    previousConfig.eth_dns       = p.getString("prev_dns", "");
    p.end();
}

// Call BEFORE overwriting currentConfig: stores the settings that are about to
// be replaced as the "Previous" panel (the old code copied after overwriting).
inline void saveNetworkConfig(const NetworkConfig& oldCfg, const NetworkConfig& newCfg) {
    Preferences p;
    p.begin("network", false);
    bool hadSaved = p.isKey("mode");          // nothing to remember on the very first save
    if (hadSaved) {
        p.putString("prev_mode",    oldCfg.mode);
        p.putString("prev_pri",     oldCfg.priority);
        p.putString("prev_ssid",    oldCfg.wifi_ssid);
        p.putString("prev_sec",     oldCfg.wifi_security);
        p.putString("prev_ethmode", oldCfg.eth_ip_mode);
        p.putString("prev_ip",      oldCfg.eth_ip);
        p.putString("prev_mask",    oldCfg.eth_netmask);
        p.putString("prev_gw",      oldCfg.eth_gateway);
        p.putString("prev_dns",     oldCfg.eth_dns);
    }
    p.putString("mode",      newCfg.mode);
    p.putString("priority",  newCfg.priority);
    p.putInt   ("timeout",   newCfg.timeout);
    p.putString("wifi_ssid", newCfg.wifi_ssid);
    p.putString("wifi_sec",  newCfg.wifi_security);
    p.putString("wifi_pass", newCfg.wifi_password);
    p.putString("eth_mode",  newCfg.eth_ip_mode);
    p.putString("eth_ip",    newCfg.eth_ip);
    p.putString("eth_mask",  newCfg.eth_netmask);
    p.putString("eth_gw",    newCfg.eth_gateway);
    p.putString("eth_dns",   newCfg.eth_dns);
    p.putString("lte_apn",   newCfg.lte_apn);
    p.putString("lte_user",  newCfg.lte_username);
    p.putString("lte_pass",  newCfg.lte_password);
    p.putString("lte_auth",  newCfg.lte_auth);
    p.putString("lte_pin",   newCfg.lte_pin);
    p.putString("lte_pref",  newCfg.lte_network_pref);
    p.end();
}

// Only the WiFi credentials (used by the <DEVICE_ID>/Wifi MQTT topic).
inline void saveWifiCredentials(const String& ssid, const String& pass) {
    Preferences p;
    p.begin("network", false);
    p.putString("wifi_ssid", ssid);
    p.putString("wifi_pass", pass);
    p.putString("wifi_sec",  pass.length() ? "closed" : "open");
    p.end();
    currentConfig.wifi_ssid = ssid;
    currentConfig.wifi_password = pass;
    currentConfig.wifi_security = pass.length() ? "closed" : "open";
}

// ───────────────────────── server (MQTT) ────────────────────────────────────────
inline void loadMqttSettings() {
    Preferences p;
    p.begin("server", true);
    if (p.isKey("host")) {
        mqttSettings.host     = p.getString("host", IP);
        mqttSettings.mode     = p.getString("mode", "auth");
        mqttSettings.port     = p.getInt("port", PORT);
        mqttSettings.username = p.getString("user", "");
        mqttSettings.password = p.getString("pass", "");
    }   // else: keep the compile-time defaults from config.h
    p.end();
}
inline void saveMqttSettings(const MqttSettings& s) {
    Preferences p;
    p.begin("server", false);
    p.putString("host", s.host);
    p.putString("mode", s.mode);
    p.putInt   ("port", s.port);
    p.putString("user", s.username);
    p.putString("pass", s.password);
    p.end();
}

// ───────────────────────── local ────────────────────────────────────────────────
inline void loadLocalSettings() {
    Preferences p;
    p.begin("local", true);
    localSettings.rtu_enabled = p.getBool("rtu", true);
    localSettings.protocol    = (uint8_t)p.getUChar("protocol", 0);
    if (localSettings.protocol > 2) localSettings.protocol = 0;
    localSettings.tcp_port    = (uint16_t)p.getUShort("tcp_port", 502);   // default 502
    localSettings.tcp_iface   = (uint8_t)p.getUChar("tcp_iface", 0);      // default ETH
    p.end();
}
inline void saveLocalSettings(const LocalSettings& s) {
    Preferences p;
    p.begin("local", false);
    p.putBool  ("rtu",       s.rtu_enabled);
    p.putUChar ("protocol",  s.protocol);
    p.putUShort("tcp_port",  s.tcp_port);
    p.putUChar ("tcp_iface", s.tcp_iface);
    p.end();
}

// Erase the stored Modbus TCP port/interface and fall back to defaults (502, ETH).
inline void eraseTcpModeSettings() {
    Preferences p;
    p.begin("local", false);
    p.remove("tcp_port");
    p.remove("tcp_iface");
    p.end();
    localSettings.tcp_port  = 502;
    localSettings.tcp_iface = 0;
}

// ───────────────────────── Modbus RTU group configs ─────────────────────────────
// Each group's raw CSV is stored in NVS namespace "mbRTU" under key "g0".."g19".
// Max NVS string value is 4000 bytes (ESP32 limit). Groups larger than that are
// stored across "mbRTU2" namespace with key "g0".."g19" suffixed with overflow.
// For simplicity we store up to 4000 chars per group (same as MQTT chunk limit).

inline void saveRtuGroupConfig(int groupIndex, const String& csv) {
    if (groupIndex < 0 || groupIndex >= MODBUS_GROUP_COUNT) return;
    Preferences p;
    p.begin("mbRTU", false);
    String key = "g" + String(groupIndex);
    if (csv.length() == 0) p.remove(key.c_str());
    else                   p.putString(key.c_str(), csv);
    p.end();
}

inline String loadRtuGroupConfig(int groupIndex) {
    if (groupIndex < 0 || groupIndex >= MODBUS_GROUP_COUNT) return "";
    Preferences p;
    p.begin("mbRTU", true);
    String key = "g" + String(groupIndex);
    String csv = p.getString(key.c_str(), "");
    p.end();
    return csv;
}

// ───────────────────────── Modbus TCP group configs ─────────────────────────────

inline void saveTcpGroupConfig(int groupIndex, const String& csv) {
    if (groupIndex < 0 || groupIndex >= MODBUS_GROUP_COUNT) return;
    Preferences p;
    p.begin("mbTCP", false);
    String key = "g" + String(groupIndex);
    if (csv.length() == 0) p.remove(key.c_str());
    else                   p.putString(key.c_str(), csv);
    p.end();
}

inline String loadTcpGroupConfig(int groupIndex) {
    if (groupIndex < 0 || groupIndex >= MODBUS_GROUP_COUNT) return "";
    Preferences p;
    p.begin("mbTCP", true);
    String key = "g" + String(groupIndex);
    String csv = p.getString(key.c_str(), "");
    p.end();
    return csv;
}

// ───────────────────────── edge485 (was EEPROM) ─────────────────────────────────
inline unsigned long loadPublishInterval() {
    Preferences p;
    p.begin("edge485", true);
    uint32_t v = p.getUInt("pubint", DEFAULT_PUBLISH_INTERVAL);
    p.end();
    return (v >= 1000 && v <= 600000) ? v : DEFAULT_PUBLISH_INTERVAL;
}
inline void savePublishInterval(unsigned long ms) {
    Preferences p; p.begin("edge485", false); p.putUInt("pubint", (uint32_t)ms); p.end();
}

inline String loadLocation() {
    Preferences p; p.begin("edge485", true);
    String s = p.getString("location", "company"); p.end(); return s;
}

inline void saveLocation(const String& loc) {
    if (loc.length() > 30) return;           // same 30-char limit as the EEPROM version
    Preferences p; p.begin("edge485", false); p.putString("location", loc); p.end();
}

inline String loadVersion() {
    Preferences p; p.begin("edge485", true);
    String s = p.getString("version", ""); p.end(); return s;
}

inline void saveVersion(const String& v) {
    Preferences p; p.begin("edge485", false); p.putString("version", v); p.end();
}

// ───────────────────────── lteplan (AT+QGDCNT? tracker) ───────────────────────
inline void loadLtePlanConfig() {
    Preferences p;
    p.begin("lteplan", true);
    ltePlan.valid_days       = p.getUShort("vdays", 0);
    ltePlan.daily_mb         = p.getUInt("dmb", 0);
    ltePlan.total_mb         = p.getUInt("tmb", 0);
    ltePlan.start_epoch      = p.getUInt("sepoch", 0);
    ltePlan.day_num          = p.getUInt("dnum", 0);
    ltePlan.total_bytes      = p.getULong64("tbytes", 0);
    ltePlan.day_bytes        = p.getULong64("dbytes", 0);
    ltePlan.last_modem_bytes = p.getULong64("lmb", 0);
    ltePlan.reset_pending    = p.getBool("rstp", false);
    p.end();
}

inline void saveLtePlanConfig() {
    Preferences p;
    p.begin("lteplan", false);
    p.putUShort ("vdays",  ltePlan.valid_days);
    p.putUInt   ("dmb",    ltePlan.daily_mb);
    p.putUInt   ("tmb",    ltePlan.total_mb);
    p.putUInt   ("sepoch", ltePlan.start_epoch);
    p.putUInt   ("dnum",   ltePlan.day_num);
    p.putULong64("tbytes", ltePlan.total_bytes);
    p.putULong64("dbytes", ltePlan.day_bytes);
    p.putULong64("lmb",    ltePlan.last_modem_bytes);
    p.putBool   ("rstp",   ltePlan.reset_pending);
    p.end();
}

inline void clearLtePlanConfig() {
    ltePlan = LtePlanConfig();
    Preferences p;
    p.begin("lteplan", false);
    p.clear();
    p.end();
}

#endif
