#include "net_manager.h"

NetManager netMgr;

#if LTE_AVAILABLE
// Baud rates tried in order during AT probing. The EC200U default is 115200,
// but some firmware/variants ship at 9600 or 38400. Listed fast-to-slow; the
// first entry mirrors LTE_BAUD_RATE from config.h so changing that define still
// works. The 9600 entry covers the 7Semi industrial modem breakout which often
// ships with AT+IPR=0 (auto-baud) or AT+IPR=9600 from the factory.
static const uint32_t LTE_BAUD_TABLE[] = { LTE_BAUD_RATE, 9600, 38400 };
static const uint8_t  LTE_BAUD_COUNT   = sizeof(LTE_BAUD_TABLE) / sizeof(LTE_BAUD_TABLE[0]);
#endif

// ═══════════════════════════════════════════════════════════════════════════════
//  Connection status queries
// ═══════════════════════════════════════════════════════════════════════════════

bool NetManager::wifiUp() const {
    return _useWifi && WiFi.status() == WL_CONNECTED;
}

bool NetManager::ethUp() const {
    return _useEth && _ethStarted && ETH.linkUp() &&
           ETH.localIP() != IPAddress(0, 0, 0, 0);
}

// Physical-link status that ignores the mode flag (_useEth / _useWifi).
// Used for the secondary Modbus-TCP interface alongside LTE.
bool NetManager::ethLinkUp() const {
    return _ethStarted && ETH.linkUp() &&
           ETH.localIP() != IPAddress(0, 0, 0, 0);
}
bool NetManager::wifiLinkUp() const {
    return WiFi.status() == WL_CONNECTED &&
           WiFi.localIP() != IPAddress(0, 0, 0, 0);
}

#if LTE_AVAILABLE
static String lteAtQuery(HardwareSerial& s, const char* cmd, uint32_t timeoutMs);
#endif

bool NetManager::modemReady() const {
#if LTE_AVAILABLE
    if (_modemRebootAt && millis() - _modemRebootAt < 15000UL) return false;   // still booting
    return _lteSerial && _lteState != LTE_ST_PROBE && _lteState != LTE_ST_BOOT_WAIT;
#else
    return false;
#endif
}

void NetManager::dropLte() {
#if LTE_AVAILABLE
    _lteGprsConnected = false;
#endif
}

void NetManager::restartModem() {
#if LTE_AVAILABLE
    if (!_lteSerial) return;
    Serial.println(F("[NET] Rebooting modem (AT+CFUN=1,1)"));
    lteAtQuery(*_lteSerial, "AT+CFUN=1,1", 15000);
    _modemRebootAt    = millis();
    _lteGprsConnected = false;
    _lteModemInited   = false;          // run SIM + init steps again
    _lteState         = LTE_ST_IDLE;
    // No other link up: bring LTE up again from here. Otherwise the normal
    // rotation will do it the next time LTE is needed.
    if (_useLte && !wifiUp() && !ethUp()) {
        _tryingInterface  = "LTE";
        _connectStartTime = millis();
        _lteInitTries = _lteDataTries = _lteHealthFails = 0;
        _lteRecoveries = 0;
        _lteWaitMs = 12000;
        _lteSetState(LTE_ST_BOOT_WAIT);
    }
#endif
}

bool NetManager::lteUp() const {
#if LTE_AVAILABLE
    return _useLte && _lteGprsConnected;
#else
    return false;
#endif
}

IPAddress NetManager::activeIP() const {
    if (strcmp(_active, "Ethernet") == 0) return ETH.localIP();
    if (strcmp(_active, "WiFi") == 0)     return WiFi.localIP();
#if LTE_AVAILABLE
    // TinyGSM doesn't expose localIP() on the client; return 0.0.0.0
    if (strcmp(_active, "LTE") == 0)      return IPAddress(0, 0, 0, 0);
#endif
    return IPAddress(0, 0, 0, 0);
}

// ═══════════════════════════════════════════════════════════════════════════════
//  Interface order — determines which interface to try first / next
// ═══════════════════════════════════════════════════════════════════════════════

void NetManager::_buildInterfaceOrder() {
    _ifaceCount = 0;
    const String& m = currentConfig.mode;
    const String& pri = currentConfig.priority;

    if (m == "wifi") {
        _ifaceOrder[_ifaceCount++] = "WiFi";
    } else if (m == "ethernet") {
        _ifaceOrder[_ifaceCount++] = "Ethernet";
    } else if (m == "lte") {
        _ifaceOrder[_ifaceCount++] = "LTE";
    } else if (m == "both") {
        if (pri == "ethernet_first") {
            _ifaceOrder[_ifaceCount++] = "Ethernet";
            _ifaceOrder[_ifaceCount++] = "WiFi";
        } else {
            _ifaceOrder[_ifaceCount++] = "WiFi";
            _ifaceOrder[_ifaceCount++] = "Ethernet";
        }
    } else if (m == "wifi_lte") {
        if (pri == "lte_first") {
            _ifaceOrder[_ifaceCount++] = "LTE";
            _ifaceOrder[_ifaceCount++] = "WiFi";
        } else {
            _ifaceOrder[_ifaceCount++] = "WiFi";
            _ifaceOrder[_ifaceCount++] = "LTE";
        }
    } else if (m == "ethernet_lte") {
        if (pri == "lte_first") {
            _ifaceOrder[_ifaceCount++] = "LTE";
            _ifaceOrder[_ifaceCount++] = "Ethernet";
        } else {
            _ifaceOrder[_ifaceCount++] = "Ethernet";
            _ifaceOrder[_ifaceCount++] = "LTE";
        }
    } else if (m == "all") {
        if (pri == "ethernet_wifi_lte") {
            _ifaceOrder[_ifaceCount++] = "Ethernet";
            _ifaceOrder[_ifaceCount++] = "WiFi";
            _ifaceOrder[_ifaceCount++] = "LTE";
        } else if (pri == "ethernet_lte_wifi") {
            _ifaceOrder[_ifaceCount++] = "Ethernet";
            _ifaceOrder[_ifaceCount++] = "LTE";
            _ifaceOrder[_ifaceCount++] = "WiFi";
        } else if (pri == "lte_wifi_ethernet") {
            _ifaceOrder[_ifaceCount++] = "LTE";
            _ifaceOrder[_ifaceCount++] = "WiFi";
            _ifaceOrder[_ifaceCount++] = "Ethernet";
        } else if (pri == "lte_ethernet_wifi") {
            _ifaceOrder[_ifaceCount++] = "LTE";
            _ifaceOrder[_ifaceCount++] = "Ethernet";
            _ifaceOrder[_ifaceCount++] = "WiFi";
        } else if (pri == "wifi_lte_ethernet") {
            _ifaceOrder[_ifaceCount++] = "WiFi";
            _ifaceOrder[_ifaceCount++] = "LTE";
            _ifaceOrder[_ifaceCount++] = "Ethernet";
        } else {
            // wifi_ethernet_lte (default)
            _ifaceOrder[_ifaceCount++] = "WiFi";
            _ifaceOrder[_ifaceCount++] = "Ethernet";
            _ifaceOrder[_ifaceCount++] = "LTE";
        }
    }
}

// ═══════════════════════════════════════════════════════════════════════════════
//  Start / stop individual interfaces
// ═══════════════════════════════════════════════════════════════════════════════

void NetManager::_startWifi() {
    if (currentConfig.wifi_ssid.length() == 0) {
        Serial.println(F("[NET] WiFi selected but no SSID stored — WiFi stays off"));
        return;
    }
    // Already associated (e.g. held up for Modbus TCP while another interface
    // was being tried): don't tear the link down by re-running begin().
    if (WiFi.status() == WL_CONNECTED && WiFi.getMode() == WIFI_STA) return;
    WiFi.persistent(false);
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(false);
    WiFi.setSleep(false);

    Serial.printf("[NET] WiFi connecting to \"%s\"\n", currentConfig.wifi_ssid.c_str());
    if (currentConfig.wifi_security == "open" || currentConfig.wifi_password.length() == 0) {
        WiFi.begin(currentConfig.wifi_ssid.c_str());
    } else {
        WiFi.begin(currentConfig.wifi_ssid.c_str(), currentConfig.wifi_password.c_str());
    }
}

void NetManager::_stopWifi() {
    if (WiFi.status() == WL_CONNECTED || WiFi.getMode() != WIFI_OFF) {
        Serial.println(F("[NET] Stopping WiFi"));
        WiFi.disconnect(true);
        WiFi.mode(WIFI_OFF);
    }
}

void NetManager::_startEth() {
    // Already running (held up for Modbus TCP while another interface was being
    // tried): keep it, a second ETH.begin() would reset the link.
    if (_ethStarted) return;
    Serial.println(F("[NET] Starting W5500 Ethernet"));
    bool ok;
#if ESP_ARDUINO_VERSION >= ESP_ARDUINO_VERSION_VAL(3, 1, 0)
    SPI.begin(SPI_SCK, SPI_MISO, SPI_MOSI);
    ok = ETH.begin(ETH_PHY_W5500, 1, W5500_CS, W5500_INT, W5500_RST, SPI);
#else
    ok = ETH.begin(ETH_PHY_W5500, 1, W5500_CS, W5500_INT, W5500_RST,
                   SPI2_HOST, SPI_SCK, SPI_MISO, SPI_MOSI);
#endif
    if (!ok) {
        Serial.println(F("[NET] ETH.begin() failed — check W5500 wiring/pins"));
        return;
    }
    _ethStarted = true;
    _ethStartMs = millis();

    if (currentConfig.eth_ip_mode == "static") {
        IPAddress ip, gw, mask, dns;
        if (ip.fromString(currentConfig.eth_ip) && gw.fromString(currentConfig.eth_gateway) &&
            mask.fromString(currentConfig.eth_netmask)) {
            dns.fromString(currentConfig.eth_dns);
            ETH.config(ip, gw, mask, dns);
            Serial.printf("[NET] Ethernet static IP %s\n", ip.toString().c_str());
        } else {
            Serial.println(F("[NET] Ethernet static settings invalid — using DHCP"));
        }
    } else {
        Serial.println(F("[NET] Ethernet DHCP"));
    }
}

void NetManager::_stopEth() {
    if (_ethStarted) {
        Serial.println(F("[NET] Stopping Ethernet"));
        ETH.end();
        _ethStarted = false;
    }
}

#if LTE_AVAILABLE
// Query-only AT helper (used only between TinyGSM calls, never during one).
// Drains stale bytes, sends cmd, returns the reply up to OK/ERROR or timeout.
// For the plain "AT" autobaud command, we send it three times with short gaps
// because modules in autobaud mode (AT+IPR=0) need a few "AT" frames to lock
// in the baud rate before they start echoing OK back.
static String lteAtQuery(HardwareSerial& s, const char* cmd, uint32_t timeoutMs) {
    while (s.available()) s.read();
    // Send the command (repeat 3x for autobaud training if it's a bare "AT")
    bool isAT = (strcmp(cmd, "AT") == 0);
    s.print(cmd); s.print("\r\n");
    if (isAT) { delay(50); s.print(cmd); s.print("\r\n");
                delay(50); s.print(cmd); s.print("\r\n"); }
    String r;
    unsigned long t0 = millis();
    while (millis() - t0 < timeoutMs) {
        while (s.available()) r += (char)s.read();
        if (r.indexOf("OK") >= 0 || r.indexOf("ERROR") >= 0) break;
        delay(5);
    }
    return r;
}

void NetManager::_lteSetState(LteState st) {
    _lteState = st;
    _lteStateStart = millis();
}

// AT+CEREG? -> "+CEREG: <n>,<stat>[,...]" (Quectel AT manual, EPS registration).
int NetManager::_lteQueryCereg() {
    String r = lteAtQuery(*_lteSerial, "AT+CEREG?", 1000);
    int i = r.indexOf("+CEREG:");
    if (i < 0) return -1;
    int c = r.indexOf(',', i);
    if (c < 0) return -1;
    return r.substring(c + 1).toInt();
}
#endif

// Starts (or restarts) one LTE attempt. Does NOT block: the work happens in
// _lteStep(), called from update() while LTE is the interface being tried.
void NetManager::_startLte() {
#if LTE_AVAILABLE
    Serial.println(F("[NET] Starting EC200U LTE modem"));

    if (!_lteSerial) {   // create the objects exactly once (no leak on retries)
        Serial.printf("[NET] LTE init: TX=%d RX=%d UART=%d baud=%d APN=\"%s\"\n",
                      LTE_TX_PIN, LTE_RX_PIN, LTE_UART_NUM, LTE_BAUD_RATE,
                      currentConfig.lte_apn.length() ? currentConfig.lte_apn.c_str() : "(none)");
        _lteSerial = new HardwareSerial(LTE_UART_NUM);
        // The default UART RX buffer is only 256 bytes. A burst of incoming MQTT
        // messages (+QMTRECV, up to ~4 KB for a Setconfig) arriving while the
        // main loop is busy overflows it and bytes are silently lost. Must be
        // set BEFORE begin().
        _lteSerial->setRxBufferSize(8192);
        _lteSerial->begin(LTE_BAUD_TABLE[0], SERIAL_8N1, LTE_RX_PIN, LTE_TX_PIN);
        _lteModem  = new TinyGsm(*_lteSerial);
        _lteClient = new TinyGsmClient(*_lteModem);

        // Hold PWRKEY and RST in their idle/inactive states from the start
        // so they don't float and randomly toggle the modem power/reset.
        if (LTE_KEY_PIN >= 0) {
            pinMode(LTE_KEY_PIN, OUTPUT);
            digitalWrite(LTE_KEY_PIN, HIGH);  // PWRKEY idle = HIGH (pulse LOW to power on)
        }
        if (LTE_RST_PIN >= 0) {
            pinMode(LTE_RST_PIN, OUTPUT);
            digitalWrite(LTE_RST_PIN, LTE_RST_ACTIVE_LOW ? HIGH : LOW);  // idle = inactive
        }
    } else {
        // Serial already exists — reset to first baud for a fresh attempt
        // (a previous attempt may have switched to 9600).
        _lteSerial->updateBaudRate(LTE_BAUD_TABLE[0]);
    }

    _lteGprsConnected = false;
    _lteInitTries = 0;
    _lteDataTries = 0;
    _lteHealthFails = 0;
    _lteRecoveries = 0;      // reset so each fresh attempt retries PWRKEY then RST
    _lteBaudIdx    = 0;      // start at the first (fastest) baud rate
    _lastCeregStat = -2;
    _lteNextAction = 0;
    _lteSetState(LTE_ST_PROBE);
#else
    Serial.println(F("[NET] LTE not available (ENABLE_LTE=0 in config.h)"));
#endif
}

#if LTE_AVAILABLE
void NetManager::_lteStep() {
    if (!_lteModem || !_lteSerial || _lteGprsConnected) return;
    unsigned long now = millis();

    switch (_lteState) {

    // 1. Wait for the modem to answer AT. Only if it stays silent do we
    //    escalate: PWRKEY once, then RST once. Never reset a responsive modem.
    case LTE_ST_PROBE: {
        if (now < _lteNextAction) break;
        _lteNextAction = now + 1000;
        String r = lteAtQuery(*_lteSerial, "AT", 600);
        if (r.indexOf("OK") >= 0) {
            Serial.printf("[NET] LTE: modem answers AT at %u baud\n", LTE_BAUD_TABLE[_lteBaudIdx]);
            _lteSetState(_lteModemInited ? LTE_ST_REG : LTE_ST_INIT);
            _lteNextAction = 0;
            break;
        }
        // Diagnostic: non-zero garbage bytes → baud mismatch; zero bytes → no module/wiring
        if (r.length() > 0)
            Serial.printf("[NET] LTE: got %d non-OK bytes at %u baud (likely baud mismatch)\n",
                          (int)r.length(), LTE_BAUD_TABLE[_lteBaudIdx]);
        if (now - _lteStateStart < LTE_AT_PROBE_MS) break;

        if (_lteRecoveries == 0 && LTE_KEY_PIN >= 0) {
            Serial.println(F("[NET] LTE: no AT reply, pulsing PWRKEY once"));
            digitalWrite(LTE_KEY_PIN, HIGH);
            delay(100);
            digitalWrite(LTE_KEY_PIN, LOW);
            delay(LTE_KEY_PULSE_MS);
            digitalWrite(LTE_KEY_PIN, HIGH);
            _lteRecoveries = 1;
            _lteModemInited = false;
            _lteWaitMs = LTE_KEY_BOOT_MS;
            _lteSetState(LTE_ST_BOOT_WAIT);
        } else if (_lteRecoveries < 2 && LTE_RST_PIN >= 0) {
            Serial.println(F("[NET] LTE: still no AT reply, pulsing RESET once"));
            digitalWrite(LTE_RST_PIN, LTE_RST_ACTIVE_LOW ? LOW : HIGH);
            delay(LTE_RST_DELAY_MS);
            digitalWrite(LTE_RST_PIN, LTE_RST_ACTIVE_LOW ? HIGH : LOW);
            _lteRecoveries = 2;
            _lteModemInited = false;
            _lteWaitMs = LTE_BOOT_DELAY_MS;
            _lteSetState(LTE_ST_BOOT_WAIT);
        } else if (_lteBaudIdx + 1 < LTE_BAUD_COUNT) {
            // PWRKEY+RST exhausted at this baud — try the next baud rate.
            // Module is already powered on, so no need to re-pulse PWRKEY/RST.
            _lteBaudIdx++;
            uint32_t newBaud = LTE_BAUD_TABLE[_lteBaudIdx];
            Serial.printf("[NET] LTE: no AT reply at %u baud, switching to %u\n",
                          LTE_BAUD_TABLE[_lteBaudIdx - 1], newBaud);
            _lteSerial->updateBaudRate(newBaud);
            _lteModemInited = false;
            _lteWaitMs = 2000;   // allow the module to stabilise at the new baud
            _lteSetState(LTE_ST_BOOT_WAIT);
        } else {
            Serial.println(F("[NET] LTE: modem silent after PWRKEY+RESET at all baud rates. "
                             "Check 5V/GND, TX/RX swap, PWRKEY, and that the module is a UART variant."));
            _lteSetState(LTE_ST_FAILED);
        }
        break;
    }

    case LTE_ST_BOOT_WAIT:
        if (now - _lteStateStart >= _lteWaitMs) { _lteNextAction = 0; _lteSetState(LTE_ST_PROBE); }
        break;

    // 2. TinyGSM init (AT, ATE0, SIM check). Pass the PIN INTO init(): it
    //    returns false on a locked SIM, so unlocking afterwards never ran.
    case LTE_ST_INIT: {
        if (now < _lteNextAction) break;
        const char* pin = currentConfig.lte_pin.length() ? currentConfig.lte_pin.c_str() : nullptr;
        if (_lteModem->init(pin)) {
            _lteModemInited = true;
            Serial.println(F("[NET] LTE: modem init OK, SIM ready"));
            _lteSetState(LTE_ST_REG);
            _lteNextAction = 0;
        } else {
            _lteInitTries++;
            Serial.printf("[NET] LTE: init failed (%u/3), SIM status=%d (TinyGSM SimStatus enum; 1=ready)\n",
                          _lteInitTries, (int)_lteModem->getSimStatus());
            if (_lteInitTries >= 3) _lteSetState(LTE_ST_FAILED);
            else _lteNextAction = now + 2000;
        }
        break;
    }

    // 3. Wait for EPS registration: CEREG stat 1 (home) or 5 (roaming).
    case LTE_ST_REG: {
        if (now < _lteNextAction) break;
        _lteNextAction = now + 3000;
        int st = _lteQueryCereg();
        bool reg = (st == 1 || st == 5) || _lteModem->isNetworkConnected();
        if (st != _lastCeregStat || reg) {
            Serial.printf("[NET] LTE: CEREG stat=%d (1/5=registered, 2=searching, 3=denied)  CSQ=%d\n",
                          st, (int)_lteModem->getSignalQuality());
            _lastCeregStat = st;
        }
        if (reg) {
            _lteSetState(LTE_ST_DATA);
            _lteNextAction = 0;
        } else if (now - _lteStateStart >= LTE_REG_TIMEOUT_MS) {
            Serial.println(F("[NET] LTE: registration timeout. Check antenna, SIM, coverage."));
            _lteSetState(LTE_ST_FAILED);
        }
        break;
    }

    // 4. Cellular data: use Quectel's own QICSGP/QIACT path.
    //    Correct order: QIACT? check first (reuse if already up), then
    //    QIDEACT → QICSGP → QIACT.  Configuring (QICSGP) while the context is
    //    active returns ERROR — so we must deactivate before reconfiguring.
    case LTE_ST_DATA: {
        if (now < _lteNextAction) break;

        if (_lteDataTries == 0) {
            // Log current PDP state for diagnostics
            String pdp = lteAtQuery(*_lteSerial, "AT+CGDCONT?", 800);
            pdp.trim();
            Serial.printf("[NET] LTE: PDP contexts: %s\n", pdp.c_str());
            if (!currentConfig.lte_apn.length())
                Serial.println(F("[NET] LTE: WARNING - APN is blank; most SIMs need one."));

            // Fast path: if the context is already active (e.g. the modem
            // auto-connected on boot), accept it and move on immediately.
            String qa = lteAtQuery(*_lteSerial, "AT+QIACT?", 3000);
            if (qa.indexOf("+QIACT:") >= 0) {
                Serial.println(F("[NET] LTE: context already active, reusing"));
                Serial.printf("[NET] LTE: QIACT? -> %s\n", qa.c_str());
                _lteGprsConnected = true;
                _lteRecoveries    = 0;
                _lteHealthFails   = 0;
                _lteLastCheck     = now;
                _lteSetState(LTE_ST_IDLE);
                break;
            }
        }

        const char* apn  = currentConfig.lte_apn.c_str();
        const char* user = currentConfig.lte_username.c_str();
        const char* pass = currentConfig.lte_password.c_str();

        // Step 1 — deactivate any stale context so QICSGP can run.
        Serial.println(F("[NET] LTE: deactivating context before reconfigure..."));
        lteAtQuery(*_lteSerial, "AT+QIDEACT=1", 10000);
        delay(300);

        // Step 2 — configure IP context 1 with the APN.
        //   AT+QICSGP=1,3,"<apn>","<user>","<pass>",<auth>
        //   auth: 0=none  3=PAP+CHAP (use when credentials present)
        String csgpCmd = "AT+QICSGP=1,3,\"";
        csgpCmd += apn;
        csgpCmd += "\",\"";
        csgpCmd += user;
        csgpCmd += "\",\"";
        csgpCmd += pass;
        csgpCmd += "\",";
        csgpCmd += (strlen(user) > 0) ? "3" : "0";
        String r2 = lteAtQuery(*_lteSerial, csgpCmd.c_str(), 5000);
        if (r2.indexOf("OK") < 0) {
            Serial.printf("[NET] LTE: QICSGP failed (%u/3): %s\n",
                          _lteDataTries + 1, r2.c_str());
            _lteDataTries++;
            if (_lteDataTries >= 3) _lteSetState(LTE_ST_FAILED);
            else _lteNextAction = now + 3000;
            break;
        }

        // Step 3 — activate the PDP context.
        String r3 = lteAtQuery(*_lteSerial, "AT+QIACT=1", 150000);
        if (r3.indexOf("OK") < 0) {
            Serial.printf("[NET] LTE: QIACT failed (%u/3): %s\n",
                          _lteDataTries + 1, r3.c_str());
            _lteDataTries++;
            if (_lteDataTries >= 3) _lteSetState(LTE_ST_FAILED);
            else _lteNextAction = now + 5000;
            break;
        }

        // Step 4 — verify and log IP.
        String r4 = lteAtQuery(*_lteSerial, "AT+QIACT?", 5000);
        Serial.printf("[NET] LTE: QIACT? -> %s\n", r4.c_str());

        if (r4.indexOf("+QIACT:") >= 0) {
            _lteGprsConnected = true;
            _lteRecoveries    = 0;
            _lteHealthFails   = 0;
            _lteLastCheck     = now;
            _lteSetState(LTE_ST_IDLE);
            Serial.println(F("[NET] LTE: data connected (QIACT)"));
        } else {
            _lteDataTries++;
            Serial.printf("[NET] LTE: data connect failed (%u/3) - no QIACT response\n",
                          _lteDataTries);
            if (_lteDataTries >= 3) _lteSetState(LTE_ST_FAILED);
            else _lteNextAction = now + 5000;
        }
        break;
    }

    case LTE_ST_FAILED:   // wait; update() rotates/retries when the attempt times out
    case LTE_ST_IDLE:
    default:
        break;
    }
}
#endif

void NetManager::_stopLte() {
#if LTE_AVAILABLE
    if (_lteGprsConnected && _lteSerial) {
        Serial.println(F("[NET] Stopping LTE (QIDEACT)"));
        lteAtQuery(*_lteSerial, "AT+QIDEACT=1", 10000);
        _lteGprsConnected = false;
    }
    _lteState = LTE_ST_IDLE;
#endif
}

// ═══════════════════════════════════════════════════════════════════════════════
//  Active interface selection — pick the preferred one that is actually up
// ═══════════════════════════════════════════════════════════════════════════════

void NetManager::_selectDefault() {
    // STICKY: while the current data link is still connected, keep it. Another
    // interface that comes up later (e.g. Ethernet held up only for Modbus TCP
    // while LTE carries the cloud session) must NOT take over data publishing.
    // The priority order is applied only when there is no usable active link:
    // at power-on, or after the active link was lost.
    if (strcmp(_active, "none") != 0 && _isInterfaceConnected(_active)) return;

    const char* chosen = "none";

    for (int i = 0; i < _ifaceCount; i++) {
        if (_isInterfaceConnected(_ifaceOrder[i])) {
            chosen = _ifaceOrder[i];
            break;
        }
    }

    if (strcmp(chosen, _active) != 0) {
        if (strcmp(chosen, "Ethernet") == 0)  ETH.setDefault();
        else if (strcmp(chosen, "WiFi") == 0) WiFi.STA.setDefault();
        _active = chosen;
        Serial.printf("[NET] Active link: %s", _active);
        if (strcmp(_active, "none") != 0) Serial.printf("  IP=%s", activeIP().toString().c_str());
        Serial.println();
    }
}

// ═══════════════════════════════════════════════════════════════════════════════
//  Sequential connection engine
// ═══════════════════════════════════════════════════════════════════════════════

void NetManager::begin() {
    const String& m = currentConfig.mode;
    _useWifi = (m == "wifi" || m == "both" || m == "wifi_lte" || m == "all");
    _useEth  = (m == "ethernet" || m == "both" || m == "ethernet_lte" || m == "all");
    _useLte  = (m == "lte" || m == "wifi_lte" || m == "ethernet_lte" || m == "all") && LTE_AVAILABLE;

    Serial.println(F("\n[NET] Applying network configuration"));
    Serial.printf("[NET] mode=%s priority=%s timeout=%ds  wifi=%d eth=%d lte=%d\n",
                  m.c_str(), currentConfig.priority.c_str(), currentConfig.timeout,
                  _useWifi, _useEth, _useLte);

    _buildInterfaceOrder();

    // Set to last index so _tryNextInterface() wraps to 0 on the first call
    _ifaceCurrentIdx = _ifaceCount - 1;
    _tryingInterface = "none";
    _tryNextInterface();
}

void NetManager::_tryNextInterface() {
    // If we were trying an interface, stop it first
    if (strcmp(_tryingInterface, "none") != 0) {
        if (strcmp(_tryingInterface, "WiFi") == 0)          _releaseWifi();
        else if (strcmp(_tryingInterface, "Ethernet") == 0) _releaseEth();
        else if (strcmp(_tryingInterface, "LTE") == 0)       _stopLte();
    }

    // Advance to the next interface in the order (wrap around)
    _ifaceCurrentIdx++;
    if (_ifaceCurrentIdx >= _ifaceCount) _ifaceCurrentIdx = 0;

    if (_ifaceCount == 0) {
        Serial.println(F("[NET] No interfaces configured"));
        _tryingInterface = "none";
        return;
    }

    const char* next = _ifaceOrder[_ifaceCurrentIdx];
    _tryingInterface = next;
    _connectStartTime = millis();

    Serial.printf("[NET] Trying %s (timeout=%ds)...\n",
                  next, (int)(NETWORK_TIMEOUT_MS / 1000));

    // STOP all other interfaces before starting this one
    // _releaseEth()/_releaseWifi() skip an interface that Modbus TCP is holding
    // up (see holdSecondary), so the rotation no longer kills it.
    if (strcmp(next, "WiFi") == 0) {
        _releaseEth();
        _stopLte();
        _startWifi();
        _lastWifiTry = _connectStartTime;
    } else if (strcmp(next, "Ethernet") == 0) {
        _releaseWifi();
        _stopLte();
        _startEth();
        _lastEthTry = _connectStartTime;
    } else if (strcmp(next, "LTE") == 0) {
        _releaseWifi();
        _releaseEth();
        _startLte();
        _lastLteTry = _connectStartTime;
    }
}

bool NetManager::_isInterfaceConnected(const char* iface) const {
    if (strcmp(iface, "WiFi") == 0)         return wifiUp();
    else if (strcmp(iface, "Ethernet") == 0) return ethUp();
    else if (strcmp(iface, "LTE") == 0)      return lteUp();
    return false;
}

void NetManager::update() {
    unsigned long now = millis();

    // ── Phase 1: currently trying an interface ────────────────────────────
    if (strcmp(_tryingInterface, "none") != 0) {
#if LTE_AVAILABLE
        if (strcmp(_tryingInterface, "LTE") == 0) _lteStep();   // advance bring-up, non-blocking
#endif
        // Check if the current interface connected
        if (_isInterfaceConnected(_tryingInterface)) {
            Serial.printf("[NET] %s connected successfully!\n", _tryingInterface);
            _tryingInterface = "none";
            _selectDefault();
            return;
        }

        // LTE needs power-up + SIM + registration + data, so it gets a longer budget
        unsigned long limitMs = (strcmp(_tryingInterface, "LTE") == 0)
                                ? (unsigned long)LTE_CONNECT_TIMEOUT_MS : (unsigned long)NETWORK_TIMEOUT_MS;
        if (now - _connectStartTime >= limitMs) {
            Serial.printf("[NET] %s connection timeout (%lus elapsed)\n",
                         _tryingInterface, limitMs / 1000);
            _tryNextInterface();
        }
        return;
    }

    // ── Phase 2: connected — monitor and failover ────────────────────────
#if LTE_AVAILABLE
    // Detect a dropped cellular data link.
    // Use AT+QIACT? instead of TinyGSM isGprsConnected() — the latter relies
    // on AT+CGACT which doesn't reflect the QIACT-based context correctly.
    if (!_lteBusy && _lteGprsConnected && _lteSerial && now - _lteLastCheck >= LTE_HEALTH_CHECK_MS) {
        _lteLastCheck = now;
        String r = lteAtQuery(*_lteSerial, "AT+QIACT?", 3000);
        bool up = (r.indexOf("+QIACT:") >= 0);
        if (up) {
            _lteHealthFails = 0;
        } else if (++_lteHealthFails >= 2) {
            Serial.println(F("[NET] LTE: data link lost (QIACT? empty)"));
            _lteGprsConnected = false;
            _lteHealthFails   = 0;
        }
    }
#endif
    if (now - _lastSelect >= 1000) {
        _lastSelect = now;

        if (!wifiUp() && !ethUp() && !lteUp()) {
            Serial.println(F("[NET] Connection lost, restarting sequential retry..."));
            _ifaceCurrentIdx = _ifaceCount - 1;
            _tryNextInterface();
        } else {
            _selectDefault();
        }
    }
}

void NetManager::reconnectWifi() {
    if (!_useWifi) return;
    WiFi.disconnect();
    delay(200);
    _startWifi();
    _lastWifiTry = millis();
}

// ─── Secondary interface helpers (for Modbus TCP alongside LTE) ──────────────

void NetManager::ensureWifi() {
    // Use physical-link status (not wifiUp(), which is gated by _useWifi).
    if (wifiLinkUp()) return;
    // The connection engine is already bringing WiFi up as the main link.
    if (strcmp(_tryingInterface, "WiFi") == 0) return;
    if (currentConfig.wifi_ssid.length() == 0) {
        Serial.println(F("[NET] ensureWifi: no SSID stored, skipping"));
        return;
    }
    // (Re)start the association. The caller rate-limits this to every 10s,
    // so calling _startWifi() again on a failed/pending attempt simply
    // re-issues WiFi.begin() with the stored credentials — safe and recovers
    // from a stuck association.
    Serial.println(F("[NET] ensureWifi: starting WiFi for Modbus TCP"));
    _startWifi();
}

void NetManager::ensureEth() {
    // Use physical-link status (not ethUp(), which is gated by _useEth).
    if (ethLinkUp()) return;
    // The connection engine is already bringing Ethernet up as the main link.
    if (strcmp(_tryingInterface, "Ethernet") == 0) return;

    if (!_ethStarted) {
        // Not started yet — start it.
        Serial.println(F("[NET] ensureEth: starting ETH for Modbus TCP"));
        _startEth();
    } else if ((millis() - _ethStartMs > 15000UL) &&
               (!ETH.linkUp() || ETH.localIP() == IPAddress(0, 0, 0, 0))) {
        // (>15 s since ETH.begin(): give DHCP time before declaring it stuck.)
        // Started but stuck with no link / no DHCP lease — tear down and
        // restart so a replugged cable or late DHCP can recover.
        Serial.println(F("[NET] ensureEth: ETH started but no IP — restarting"));
        ETH.end();
        _ethStarted = false;
        _startEth();
    }
}
