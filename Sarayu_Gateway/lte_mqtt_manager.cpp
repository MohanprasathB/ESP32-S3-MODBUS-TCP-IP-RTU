#include "lte_mqtt_manager.h"

// ─── Global instance ─────────────────────────────────────────────────────────
LteMqttManager lteMqttMgr;

// ─────────────────────────────────────────────────────────────────────────────
//  Internal: access the modem serial owned by NetManager
// ─────────────────────────────────────────────────────────────────────────────
HardwareSerial* LteMqttManager::_serial() const {
#if LTE_AVAILABLE
    return netMgr.getLteSerial();
#else
    return nullptr;
#endif
}

// ─────────────────────────────────────────────────────────────────────────────
//  AT command helpers
// ─────────────────────────────────────────────────────────────────────────────

// Send cmd\r\n, return everything received until 'expect' or 'ERROR' appears
// or timeoutMs elapses.
String LteMqttManager::_at(const String& cmd,
                             const String& expect,
                             uint32_t      timeoutMs) {
    return _at2(cmd, expect, "ERROR", timeoutMs);
}

String LteMqttManager::_at2(const String& cmd,
                              const String& expect1,
                              const String& expect2,
                              uint32_t      timeoutMs) {
    HardwareSerial* s = _serial();
    if (!s) return "";

    // Pick up bytes that arrived before this command. Do NOT discard them:
    // they may be incoming MQTT messages (+QMTRECV) that still need handling.
    {
        String stale;
        while (s->available()) stale += (char)s->read();
        if (stale.length()) _stashUrcs(stale);   // keeps any cut-off tail in _lineBuf
    }

    Serial.printf("[LTE-MQTT] >> %s\n", cmd.c_str());
    s->print(cmd);
    s->print("\r\n");

    String resp;
    resp.reserve(256);
    unsigned long t0       = millis();
    unsigned long lastRxMs = t0;
    int           matchAt  = -1;

    while (millis() - t0 < timeoutMs) {
        while (s->available()) {
            char c = (char)s->read();
            resp += c;
            lastRxMs = millis();
        }

        if (matchAt < 0) {
            int i1 = expect1.isEmpty() ? -1 : resp.indexOf(expect1);
            if (i1 >= 0) {
                matchAt = i1;
            } else if (!expect2.isEmpty()) {
                int i2 = resp.indexOf(expect2);
                if (i2 >= 0) matchAt = i2;
            }
        }

        if (matchAt >= 0) {
            // A URC such as "+QMTCONN: 0,0,0" or "+QMTOPEN: 0,0" can be split
            // across UART reads.  Stop only once the matched line is complete
            // (newline seen) or the modem has gone quiet, otherwise the
            // <result>/<ret_code> fields get cut off and a perfectly good
            // connection is reported as a failure.
            if (resp.indexOf('\n', matchAt) >= 0) break;
            if (millis() - lastRxMs >= 250) break;
        }
        delay(5);
    }
    // Keep any incoming MQTT messages that arrived during this exchange.
    _stashUrcs(resp);

    // Trim for clean logging (keep it readable)
    String logResp = resp;
    logResp.trim();
    Serial.printf("[LTE-MQTT] << %s\n", logResp.c_str());
    return resp;
}

// ─────────────────────────────────────────────────────────────────────────────
//  URC queue helpers
// ─────────────────────────────────────────────────────────────────────────────
void LteMqttManager::_pushUrc(const String& line) {
    // Full by count or by byte budget: drop the oldest until the new one fits.
    while (_urcCount > 0 &&
           (_urcCount >= URC_QUEUE_SIZE || _urcBytes + line.length() > URC_QUEUE_MAX_BYTES)) {
        Serial.printf("[LTE-MQTT] URC queue full - dropped oldest message (%u queued, %u bytes)\n",
                      (unsigned)_urcCount, (unsigned)_urcBytes);
        _urcBytes -= _urcQueue[_urcHead].length();
        _urcQueue[_urcHead] = "";
        _urcHead = (_urcHead + 1) % URC_QUEUE_SIZE;
        _urcCount--;
    }
    _urcQueue[(_urcHead + _urcCount) % URC_QUEUE_SIZE] = line;
    _urcBytes += line.length();
    _urcCount++;
}

// Scan raw modem text: queue every complete +QMTRECV line, act on disconnect
// URCs, and if the text ends in the middle of a +QMTRECV line keep that
// fragment so loop() can finish it from the next UART bytes.
void LteMqttManager::_stashUrcs(const String& chunk) {
    // The UART is ONE continuous stream, but it is read in separate pieces
    // (before a command, during its response, in loop()). A +QMTRECV line can
    // be cut between two pieces. Always glue the carried-over fragment from the
    // previous piece onto the front of this one, otherwise that message is lost
    // (this is what made one group, e.g. G3, vanish every time in a bulk read).
    String text = _lineBuf;
    text += chunk;
    _lineBuf = "";

    static const char* P = "+QMTRECV:";
    const size_t PL = strlen(P);

    int pos = 0;
    const int len = (int)text.length();
    while (pos < len) {
        int nl = text.indexOf('\n', pos);
        if (nl < 0) {
            while (pos < len && text[pos] == '\r') pos++;
            String frag = text.substring(pos);
            // Keep it if it is (the start of) an incoming-message line, even if
            // it was cut inside the "+QMTRECV:" prefix itself.
            if (frag.startsWith(P) ||
                (frag.length() > 0 && frag.length() < PL && String(P).startsWith(frag))) {
                _lineBuf = frag;
            }
            break;
        }
        String line = text.substring(pos, nl);
        pos = nl + 1;
        line.trim();
        if (line.startsWith("+QMTRECV:")) {
            _pushUrc(line);
        } else if (line.startsWith("+QMTSTAT:") || line.startsWith("+QMTDISC:")) {
            Serial.printf("[LTE-MQTT] URC disconnect: %s\n", line.c_str());
            _connected   = false;
            _networkOpen = false;
        }
    }
}

void LteMqttManager::_handleLine(String line) {
    line.trim();
    if (line.length() == 0) return;
    if (line.startsWith("+QMTRECV:")) {
        _pushUrc(line);
    } else if (line.startsWith("+QMTSTAT:") || line.startsWith("+QMTDISC:")) {
        Serial.printf("[LTE-MQTT] URC disconnect: %s\n", line.c_str());
        _connected   = false;
        _networkOpen = false;
    }
}

void LteMqttManager::_drainUrcQueue() {
    while (_urcCount > 0) {
        String line = _urcQueue[_urcHead];      // pop first: the callback may
        _urcBytes -= line.length();             // publish, which can push more
        _urcQueue[_urcHead] = "";
        _urcHead = (_urcHead + 1) % URC_QUEUE_SIZE;
        _urcCount--;
        _dispatchIncoming(line);
    }
}

// ─────────────────────────────────────────────────────────────────────────────
//  Public API
// ─────────────────────────────────────────────────────────────────────────────

void LteMqttManager::configure(const MqttSettings& s) {
    _s          = s;
    _connected  = false;
    _networkOpen = false;
    Serial.printf("[LTE-MQTT] configured: broker=%s:%d mode=%s\n",
                  _s.host.c_str(), _s.port, _s.mode.c_str());
    if (_s.usesTls()) {
        // This path is AT-command MQTT only: QMTCFG "ssl" is forced off below,
        // so a TLS port (usually 8883) will open TCP and then fail to CONNECT.
        Serial.println(F("[LTE-MQTT] WARNING: mode is TLS but LTE MQTT is plain-only "
                        "(port 8883/ssl will fail — use plain or auth on 1883)"));
    }
}

void LteMqttManager::setCallback(LteMqttCallback cb) {
    _cb = cb;
}

// ─────────────────────────────────────────────────────────────────────────────
//  reconnect  (non-blocking, rate-limited)
// ─────────────────────────────────────────────────────────────────────────────
bool LteMqttManager::reconnect() {
    if (_connected) return true;

    // Only try when LTE data link is up
    if (!netMgr.lteUp()) return false;

    unsigned long now = millis();
    if (now - _lastAttempt < RECONNECT_INTERVAL) return false;
    _lastAttempt = now;

    Serial.println(F("[LTE-MQTT] Starting connection sequence..."));

    // Reset any leftover state
    _closeAll();

    // Step 1 – configure Quectel MQTT parameters
    if (!_configureMqttParams()) {
        Serial.println(F("[LTE-MQTT] MQTT param config failed"));
        return false;
    }

    // Step 2 – open TCP connection to broker
    if (!_openNetwork()) {
        Serial.println(F("[LTE-MQTT] Network open failed"));
        return false;
    }

    // Step 3 – MQTT CONNECT
    if (!_connectBroker()) {
        Serial.println(F("[LTE-MQTT] Broker connect failed"));
        _closeAll();
        return false;
    }

    // Step 4 – subscribe to all required topics
    _subscribeAll();

    _connected = true;
    Serial.printf("[LTE-MQTT] Connected to %s:%d\n", _s.host.c_str(), _s.port);
    return true;
}

// ─────────────────────────────────────────────────────────────────────────────
//  loop  — pump incoming data, fire callback
// ─────────────────────────────────────────────────────────────────────────────
void LteMqttManager::loop() {
    if (!_connected) return;
    HardwareSerial* s = _serial();
    if (!s) return;

    // Read everything waiting, queueing complete URC lines. Dispatching happens
    // AFTER the read loop so a callback that publishes (which talks to the
    // modem) never runs in the middle of reading.
    while (s->available()) {
        char c = (char)s->read();
        if (c == '\n') {
            _handleLine(_lineBuf);
            _lineBuf = "";
        } else if (c != '\r') {
            if (_lineBuf.length() < 6000) _lineBuf += c;
            else                          _lineBuf = "";   // runaway noise guard
        }
    }
    _drainUrcQueue();
}

// ─────────────────────────────────────────────────────────────────────────────
//  publish
// ─────────────────────────────────────────────────────────────────────────────
void LteMqttManager::publish(const char* topic, const char* message) {
    if (!_connected) return;
    _publishRaw(topic,
                (const uint8_t*)message,
                strlen(message));
}

// ─────────────────────────────────────────────────────────────────────────────
//  Private helpers
// ─────────────────────────────────────────────────────────────────────────────

bool LteMqttManager::_configureMqttParams() {
    // MQTT version 3.1.1
    if (_at("AT+QMTCFG=\"version\"," + String(QMT_CTX) + ",4",
            "OK", 5000).indexOf("OK") < 0) return false;

    // Bind to PDP context 1 (the QIACT context we activated)
    if (_at("AT+QMTCFG=\"pdpcid\"," + String(QMT_CTX) + ",1",
            "OK", 5000).indexOf("OK") < 0) return false;

    // Keepalive 60 s
    if (_at("AT+QMTCFG=\"keepalive\"," + String(QMT_CTX) + ",60",
            "OK", 5000).indexOf("OK") < 0) return false;

    // SSL off (plain port 1883)
    if (_at("AT+QMTCFG=\"ssl\"," + String(QMT_CTX) + ",0",
            "OK", 5000).indexOf("OK") < 0) return false;

    // Direct-push recv mode — modem delivers +QMTRECV URCs automatically
    // without needing AT+QMTRECV polling (mode 2).
    _at("AT+QMTCFG=\"recv/mode\"," + String(QMT_CTX) + ",0,2", "OK", 3000);

    return true;
}

bool LteMqttManager::_openNetwork() {
    // AT+QMTOPEN=<context>,<host>,<port>
    // URC: +QMTOPEN: <context>,<result>
    //   0 = opened successfully
    //   2 = already open / identifier occupied (a live TCP session exists)
    String cmd = "AT+QMTOPEN=" + String(QMT_CTX) +
                 ",\"" + _s.host + "\"," + String(_s.port);

    // Allow up to 120 s for DNS + TCP open (spec says "network determined")
    String resp = _at(cmd, "+QMTOPEN:", 120000UL);

    String prefix = "+QMTOPEN: " + String(QMT_CTX) + ",";
    int    p      = resp.indexOf(prefix);
    if (p < 0) {
        Serial.printf("[LTE-MQTT] no +QMTOPEN URC from modem (raw: %s)\n", resp.c_str());
        return false;
    }
    int result = resp.substring(p + prefix.length()).toInt();

    switch (result) {
        case 0:
            Serial.printf("[LTE-MQTT] network open to %s:%d\n",
                          _s.host.c_str(), _s.port);
            _networkOpen = true;
            return true;

        case 2:
            // TCP layer is already open — there may also be a stale MQTT
            // session.  Disconnect it so QMTCONN can start fresh.
            Serial.println(F("[LTE-MQTT] network already open — dropping stale MQTT session"));
            _at("AT+QMTDISC=" + String(QMT_CTX), "OK", 5000UL);
            delay(200);
            _networkOpen = true;
            return true;

        case -1:
            Serial.println(F("[LTE-MQTT] QMTOPEN -1: modem could not open TCP "
                             "(DNS failure, broker host unreachable, or no PDP data)"));
            return false;
        case 1:
            // Manual says "wrong parameter", but seen in the field for an
            // identical command that succeeds a few attempts later: the modem
            // was still holding the previous socket/session, or DNS had not
            // resolved yet.  Just retry — do not treat it as a config error.
            Serial.println(F("[LTE-MQTT] QMTOPEN 1: module not ready to open "
                             "(previous socket/DNS still settling) — will retry"));
            return false;
        case 3:
            Serial.println(F("[LTE-MQTT] QMTOPEN 3: no network — PDP context is not active"));
            return false;
        default:
            Serial.printf("[LTE-MQTT] QMTOPEN unexpected result %d (raw: %s)\n",
                          result, resp.c_str());
            return false;
    }
}

bool LteMqttManager::_connectBroker() {
    // Build a short unique client ID from the chip MAC
    String clientId = "SarayuGW-" + String((uint32_t)(ESP.getEfuseMac() >> 16), HEX);

    String cmd;
    if (_s.usesAuth()) {
        cmd = "AT+QMTCONN=" + String(QMT_CTX) +
              ",\"" + clientId + "\"" +
              ",\"" + _s.username + "\"" +
              ",\"" + _s.password + "\"";
    } else {
        cmd = "AT+QMTCONN=" + String(QMT_CTX) +
              ",\"" + clientId + "\"";
    }

    Serial.printf("[LTE-MQTT] QMTCONN host=%s port=%d clientId=%s auth=%s\n",
                  _s.host.c_str(), _s.port, clientId.c_str(),
                  _s.usesAuth() ? "yes" : "no");

    // URC: +QMTCONN: <ctx>,<result>[,<ret_code>]
    //   result 0 + ret_code 0 = connected
    //   result 1 = retransmitting, 2 = failed to send packet, 3 = timeout
    //   ret_code is the MQTT CONNACK code (see table below)
    String resp   = _at2(cmd, "+QMTCONN:", "ERROR", 20000UL);
    String prefix = "+QMTCONN: " + String(QMT_CTX) + ",";
    int    p      = resp.indexOf(prefix);
    if (p < 0) {
        Serial.printf("[LTE-MQTT] QMTCONN got no URC (raw: %s)\n", resp.c_str());
        return false;
    }

    String fields = resp.substring(p + prefix.length());
    int    comma  = fields.indexOf(',');
    int    result = (comma < 0) ? fields.toInt() : fields.substring(0, comma).toInt();
    bool   ok     = (result == 0 &&
                     (comma < 0 || fields.substring(comma + 1).toInt() == 0));
    if (ok) return true;

    if (result != 0) {
        const char* why = (result == 1) ? "packet retransmission"
                        : (result == 2) ? "failed to send CONNECT packet (TCP broken)"
                        : (result == 3) ? "CONNECT timed out — broker did not answer"
                        :                 "unknown result";
        Serial.printf("[LTE-MQTT] QMTCONN result %d: %s\n", result, why);
    } else {
        // CONNACK return codes, MQTT 3.1.1 spec section 3.2.2.3
        int rc = (comma < 0) ? 0 : fields.substring(comma + 1).toInt();
        const char* why = (rc == 1) ? "broker: unacceptable protocol version"
                        : (rc == 2) ? "broker: client identifier rejected"
                        : (rc == 3) ? "broker: server unavailable"
                        : (rc == 4) ? "broker: bad username or password"
                        : (rc == 5) ? "broker: not authorized"
                        :             "broker: unknown refusal";
        Serial.printf("[LTE-MQTT] QMTCONN refused, ret_code %d: %s\n", rc, why);
    }
    Serial.printf("[LTE-MQTT] QMTCONN raw response: %s\n", resp.c_str());

    // Ask the modem what it thinks: +QMTCONN: <ctx>,<state>
    //   0 = initial  1 = connecting  2 = connected  3 = disconnecting
    String st = _at("AT+QMTCONN?", "OK", 3000UL);
    st.trim();
    Serial.printf("[LTE-MQTT] modem state: %s\n", st.c_str());
    return false;
}

bool LteMqttManager::_subscribe(const char* topic) {
    // AT+QMTSUB=<ctx>,<msgId>,<topic>,<QoS>
    // We use msgId=1 for all (QoS 0 so de-dup doesn't matter)
    String cmd = "AT+QMTSUB=" + String(QMT_CTX) +
                 ",1,\"" + topic + "\",0";
    String resp = _at(cmd, "+QMTSUB:", 10000UL);
    bool ok = (resp.indexOf("+QMTSUB:") >= 0 &&
               resp.indexOf("ERROR") < 0);
    if (!ok) {
        Serial.printf("[LTE-MQTT] subscribe failed: %s\n", topic);
    }
    return ok;
}

void LteMqttManager::_subscribeAll() {
    Serial.printf("[LTE-MQTT] Subscribing %d group topics + system topics\n",
                  MODBUS_GROUP_COUNT * 3);

    // RTU group topics
    for (int g = 0; g < MODBUS_GROUP_COUNT; g++) {
        _subscribe(deviceConfigTopic(g).c_str());       yield();
    }
    for (int g = 0; g < MODBUS_GROUP_COUNT; g++) {
        _subscribe(checkDeviceConfigTopic(g).c_str());  yield();
    }
    for (int g = 0; g < MODBUS_GROUP_COUNT; g++) {
        _subscribe(deviceConfigDelTopic(g).c_str());    yield();
    }

    // TCP group topics
    for (int g = 0; g < MODBUS_GROUP_COUNT; g++) {
        _subscribe(tcpDeviceConfigTopic(g).c_str());       yield();
    }
    for (int g = 0; g < MODBUS_GROUP_COUNT; g++) {
        _subscribe(tcpCheckDeviceConfigTopic(g).c_str());  yield();
    }
    for (int g = 0; g < MODBUS_GROUP_COUNT; g++) {
        _subscribe(tcpDeviceConfigDelTopic(g).c_str());    yield();
    }

    _subscribe(PUBLISH_DELAY);         yield();
    _subscribe(PUBLISH_DELAY_DETAILS); yield();
    _subscribe(LOCATION);              yield();
    _subscribe(LOCATION_DETAILS);      yield();
    _subscribe(TEST_TOPIC);            yield();
    _subscribe(VERSION_TOPIC);         yield();
    _subscribe(RESET_CONFIG_RTU);      yield();
    _subscribe(RESET_CONFIG_TCP);      yield();
    _subscribe(MODBUS_TCP_TOPIC);       yield();
    _subscribe(MODBUS_TCP_READ_TOPIC);  yield();
    _subscribe(PHYSTATUS_TOPIC);        yield();
    _subscribe(USERCHOICE_TOPIC);       yield();
    _subscribe(PROTOCOL_TOPIC);         yield();
    _subscribe(GPS_TOPIC);             yield();
    _subscribe(TIMESTAMP_TOPIC_RES);   yield();
    _subscribe(FOTA_TOPIC);            yield();

    Serial.println(F("[LTE-MQTT] All subscriptions done"));
}

bool LteMqttManager::_publishRaw(const char*    topic,
                                   const uint8_t* data,
                                   size_t         length) {
    HardwareSerial* s = _serial();
    if (!s || length == 0) return false;

    // AT+QMTPUBEX=<ctx>,<msgId>,<QoS>,<retain>,<topic>,<length>
    // QoS=0, retain=0, msgId=0 (required for QoS 0)
    String cmd = "AT+QMTPUBEX=" + String(QMT_CTX) +
                 ",0,0,0,\"" + topic + "\"," + String((unsigned)length);

    // Modem replies with ">" prompt before accepting payload
    String resp = _at(cmd, ">", 10000UL);
    if (resp.indexOf(">") < 0) {
        Serial.printf("[LTE-MQTT] publish prompt not received for topic: %s\n", topic);
        return false;
    }

    // Send exactly <length> payload bytes — no trailing newline or Ctrl+Z
    s->write(data, length);

    // Wait for +QMTPUBEX: <ctx>,0,0  (sent + server ACK for QoS 0)
    String result;
    result.reserve(64);
    unsigned long t0 = millis();
    while (millis() - t0 < 20000UL) {
        while (s->available()) result += (char)s->read();
        if (result.indexOf("+QMTPUBEX:") >= 0) break;
        delay(5);
    }
    _stashUrcs(result);   // keep incoming messages that arrived while publishing

    bool ok = (result.indexOf("+QMTPUBEX: " + String(QMT_CTX) + ",0,0") >= 0);
    if (!ok) {
        Serial.printf("[LTE-MQTT] publish result: %s\n", result.c_str());
    }
    return ok;
}

void LteMqttManager::_closeAll() {
    HardwareSerial* s = _serial();
    if (!s) { _connected = false; _networkOpen = false; return; }

    // Always disconnect first, then close the socket, regardless of our local
    // flags: a stale session left by a previous boot lives only in the modem.
    // QMTCLOSE refuses (ERROR) while MQTT is still connected, so skipping the
    // DISC was leaving such sessions in place.
    String disc  = _at("AT+QMTDISC=" + String(QMT_CTX), "OK", 5000UL);
    String close = _at("AT+QMTCLOSE=" + String(QMT_CTX), "OK", 10000UL);

    // Both commands answer ERROR when nothing is open — normal on a fresh
    // start, not a fault.  Say so once so the log stops looking alarming.
    static bool _explained = false;
    if (!_explained && (disc.indexOf("ERROR") >= 0 || close.indexOf("ERROR") >= 0)) {
        _explained = true;
        Serial.println(F("[LTE-MQTT] QMTDISC/QMTCLOSE ERROR = no open session yet (expected)"));
    }

    _connected   = false;
    _networkOpen = false;
}

// ─────────────────────────────────────────────────────────────────────────────
//  Parse +QMTRECV and fire the callback
//
//  Quectel URC format (AT Commands Manual §10):
//    +QMTRECV: <ctx>,<msgId>,<topic>,<payload>
//
//  The payload runs from the comma after <topic> to the end of the line.
//  Because topic or payload can contain commas we split only the first three
//  fields by comma-counting, then take the remainder as payload.
// ─────────────────────────────────────────────────────────────────────────────
void LteMqttManager::_dispatchIncoming(const String& line) {
    if (!_cb) return;

    // Skip "+QMTRECV: "
    int start = line.indexOf("+QMTRECV:");
    if (start < 0) return;
    start += 9;   // length of "+QMTRECV:"
    while (start < (int)line.length() && line[start] == ' ') start++;

    // Field 0: context index  (skip)
    int c1 = line.indexOf(',', start);
    if (c1 < 0) return;
    // Field 1: message ID     (skip)
    int c2 = line.indexOf(',', c1 + 1);
    if (c2 < 0) return;
    // Field 2: topic
    int c3 = line.indexOf(',', c2 + 1);
    if (c3 < 0) return;

    String topic   = line.substring(c2 + 1, c3);
    String payload = line.substring(c3 + 1);

    // The modem wraps the payload in quotes: +QMTRECV: 0,0,"topic","payload".
    // Strip them, otherwise a config like T1,...;T2,...; reaches the parser as
    // "T1,...;T2,...;" (extra leading/trailing quote), which corrupts the first
    // tag name and makes validation fail with a "trailing fragment".
    if (payload.length() >= 2 && payload[0] == '"' &&
        payload[payload.length() - 1] == '"') {
        payload = payload.substring(1, payload.length() - 1);
    }

    // Strip enclosing quotes from topic if present
    topic.trim();
    if (topic.length() >= 2 && topic[0] == '"') {
        topic = topic.substring(1, topic.length() - 1);
    }

    Serial.printf("[LTE-MQTT] rx topic=%s len=%u\n",
                  topic.c_str(), (unsigned)payload.length());

    // Deliver to the callback with the same signature as PubSubClient
    _cb(const_cast<char*>(topic.c_str()),
        (uint8_t*)payload.c_str(),
        (unsigned int)payload.length());
}
