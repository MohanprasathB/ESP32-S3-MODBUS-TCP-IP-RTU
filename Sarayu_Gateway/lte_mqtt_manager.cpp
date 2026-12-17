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
        } else {
            _captureBalanceLine(line, false);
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
    } else {
        _captureBalanceLine(line, true);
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
    publishRetained(STATUS_TOPIC, "online");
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
    _stepBalance();
    if (_connected && _balState == BAL_IDLE) {
        _stepOtpForwarding();
        if (millis() - _lastDataPollMs >= 60000UL) {
            _lastDataPollMs = millis();
            _sampleDataCounter(false);
        }
    }
    _drainUrcQueue();
}

// ─────────────────────────────────────────────────────────────────────────────
//  publish
// ─────────────────────────────────────────────────────────────────────────────
void LteMqttManager::publish(const char* topic, const char* message) {
    if (!_connected) return;
    if (_balState == BAL_WAIT_SMS_SEND) return;   // AT UART busy inside AT+CMGS
    _publishRaw(topic,
                (const uint8_t*)message,
                strlen(message));
}

bool LteMqttManager::publishRetained(const char* topic, const char* message) {
    if (!_connected || _balState == BAL_WAIT_SMS_SEND) return false;
    return _publishRaw(topic, (const uint8_t*)message, strlen(message), true);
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

    // Keepalive 20 s (broker sends the Last Will after about 30 s of silence)
    if (_at("AT+QMTCFG=\"keepalive\"," + String(QMT_CTX) + ",20",
            "OK", 5000).indexOf("OK") < 0) return false;

    // Last Will: broker publishes "offline" (QoS 1, retained) if we vanish
    _at("AT+QMTCFG=\"will\"," + String(QMT_CTX) + ",1,1,1,\"" STATUS_TOPIC "\",\"offline\"",
        "OK", 5000);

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
    _subQueue[_subCount++] = topic;
    if (_subCount == SUB_BATCH) _flushSubs();
    return true;
}

// AT+QMTSUB=<ctx>,<msgId>,<topic1>,<qos1>[,<topic2>,<qos2>...]
bool LteMqttManager::_sendSub(const String& pairs) {
    String ok   = "+QMTSUB: " + String(QMT_CTX) + ",1,0";
    String resp = _at("AT+QMTSUB=" + String(QMT_CTX) + ",1" + pairs, "+QMTSUB:", 10000UL);
    return resp.indexOf(ok) >= 0;
}

void LteMqttManager::_flushSubs() {
    if (_subCount == 0) return;
    String pairs;
    for (int i = 0; i < _subCount; i++) pairs += ",\"" + _subQueue[i] + "\",0";

    if (!_sendSub(pairs)) {
        // Batch refused: fall back to one topic at a time
        for (int i = 0; i < _subCount; i++) {
            if (!_sendSub(",\"" + _subQueue[i] + "\",0"))
                Serial.printf("[LTE-MQTT] subscribe failed: %s\n", _subQueue[i].c_str());
        }
    }
    _subCount = 0;
}

void LteMqttManager::_subscribeAll() {
    unsigned long started = millis();
    _subCount = 0;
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
    _subscribe(BALANCE_TOPIC);         yield();
    _subscribe(PLAN_TOPIC);            yield();
    _subscribe(TIMESTAMP_TOPIC_RES);   yield();
    _subscribe(FOTA_TOPIC);            yield();

    _flushSubs();
    Serial.printf("[LTE-MQTT] All subscriptions done in %lu ms\n", millis() - started);
    _initSmsForwarding();
}

bool LteMqttManager::_publishRaw(const char*    topic,
                                   const uint8_t* data,
                                   size_t         length,
                                   bool           retain) {
    HardwareSerial* s = _serial();
    if (!s || length == 0) return false;

    // AT+QMTPUBEX=<ctx>,<msgId>,<QoS>,<retain>,<topic>,<length>
    // QoS=0, retain=0, msgId=0 (required for QoS 0)
    String cmd = "AT+QMTPUBEX=" + String(QMT_CTX) +
                 ",0,0," + String(retain ? 1 : 0) + ",\"" + topic + "\"," + String((unsigned)length);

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

// ─────────────────────────────────────────────────────────────────────────────
//  SIM Balance / Plan / Validity Query (USSD + SMS fallback, operator-aware)
// ─────────────────────────────────────────────────────────────────────────────

namespace {

enum LteOperator : uint8_t {
    OP_UNKNOWN = 0,
    OP_JIO,
    OP_AIRTEL,
    OP_VI,
    OP_BSNL
};

bool _hasLineToken(const String& text, const char* tok, bool prefixMatch) {
    const int len = (int)text.length();
    int pos = 0;
    while (pos < len) {
        int nl = text.indexOf('\n', pos);
        int end = (nl < 0) ? len : nl;
        String line = text.substring(pos, end);
        line.trim();
        if (prefixMatch ? line.startsWith(tok) : (line == tok)) {
            return true;
        }
        if (nl < 0) break;
        pos = nl + 1;
    }
    return false;
}

bool _hasAtErrorLine(const String& text) {
    return _hasLineToken(text, "ERROR", false) ||
           _hasLineToken(text, "+CME ERROR:", true) ||
           _hasLineToken(text, "+CMS ERROR:", true);
}

bool _looksLikeUcs2Hex(const String& s) {
    size_t n = s.length();
    if (n < 8 || (n % 4) != 0) return false;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        bool isHex = (c >= '0' && c <= '9') ||
                     (c >= 'A' && c <= 'F') ||
                     (c >= 'a' && c <= 'f');
        if (!isHex) return false;
    }
    return true;
}

uint16_t _hex4ToU16(const char* p) {
    uint16_t v = 0;
    for (int i = 0; i < 4; i++) {
        char c = p[i];
        uint16_t d = (c >= '0' && c <= '9') ? (uint16_t)(c - '0')
                   : (c >= 'A' && c <= 'F') ? (uint16_t)(c - 'A' + 10)
                   :                          (uint16_t)(c - 'a' + 10);
        v = (uint16_t)((v << 4) | d);
    }
    return v;
}

String _decodeUcs2HexIfNeeded(const String& s) {
    String t = s;
    t.trim();
    if (!_looksLikeUcs2Hex(t)) return s;

    String out;
    out.reserve(t.length() / 2);
    const char* p = t.c_str();
    size_t n = t.length();
    for (size_t i = 0; i + 4 <= n; i += 4) {
        uint16_t u = _hex4ToU16(p + i);
        if (u == 0x000D) continue;   // drop \r
        if (u < 0x80) {
            out += (char)u;
        } else if (u < 0x800) {
            out += (char)(0xC0 | (u >> 6));
            out += (char)(0x80 | (u & 0x3F));
        } else {
            out += (char)(0xE0 | (u >> 12));
            out += (char)(0x80 | ((u >> 6) & 0x3F));
            out += (char)(0x80 | (u & 0x3F));
        }
    }
    return out;
}

String _normalizeBalanceText(String s) {
    s.replace("\r", "");
    s.trim();
    if (s.length() > 900) {
        s = s.substring(0, 897) + "...";
    }
    return s;
}

LteOperator _classifyOperator(const String& oper) {
    String lo = oper;
    lo.toLowerCase();
    if (lo.indexOf("jio") >= 0 ||
        lo.startsWith("405840") || lo.startsWith("40585") ||
        lo.startsWith("40586")  || lo.startsWith("40587")) {
        return OP_JIO;
    }
    if (lo.indexOf("airtel") >= 0 ||
        lo.startsWith("40402") || lo.startsWith("40403") ||
        lo.startsWith("40410") || lo.startsWith("40445") ||
        lo.startsWith("40449") || lo.startsWith("4049")  ||
        lo.startsWith("4055")) {
        return OP_AIRTEL;
    }
    if (lo.indexOf("vodafone") >= 0 || lo.indexOf("idea") >= 0 ||
        lo == "vi" || lo.startsWith("vi ") || lo.indexOf("-vi") >= 0 ||
        lo.indexOf("vi india") >= 0) {
        return OP_VI;
    }
    if (lo.indexOf("bsnl") >= 0 || lo.indexOf("cellone") >= 0) {
        return OP_BSNL;
    }
    return OP_UNKNOWN;
}

void _addUniqueIdx(int* arr, int& count, int maxCount, int val) {
    if (val < 0 || count >= maxCount) return;
    for (int i = 0; i < count; i++) {
        if (arr[i] == val) return;
    }
    arr[count++] = val;
}

bool _containsIdx(const int* arr, int count, int val) {
    for (int i = 0; i < count; i++) {
        if (arr[i] == val) return true;
    }
    return false;
}

void _parseCmtiIndices(const String& text, int* outIdx, int& count, int maxCount) {
    int pos = 0;
    while (true) {
        int p = text.indexOf("+CMTI:", pos);
        if (p < 0) break;
        int comma = text.indexOf(',', p);
        int nl = text.indexOf('\n', p);
        if (comma >= 0 && (nl < 0 || comma < nl)) {
            int idx = text.substring(comma + 1, nl < 0 ? text.length() : nl).toInt();
            _addUniqueIdx(outIdx, count, maxCount, idx);
        }
        pos = p + 6;
    }
}

void _parseCmglIndices(const String& text, int* outIdx, int& count, int maxCount) {
    int pos = 0;
    while (true) {
        int p = text.indexOf("+CMGL:", pos);
        if (p < 0) break;
        int comma = text.indexOf(',', p);
        int nl = text.indexOf('\n', p);
        if (comma >= 0 && (nl < 0 || comma < nl)) {
            String numStr = text.substring(p + 6, comma);
            numStr.trim();
            if (numStr.length() > 0 && isDigit((unsigned char)numStr[0])) {
                _addUniqueIdx(outIdx, count, maxCount, numStr.toInt());
            }
        }
        pos = p + 6;
    }
}

String _extractCmgrBody(const String& resp) {
    int p = resp.indexOf("+CMGR:");
    if (p < 0) return "";
    int nl = resp.indexOf('\n', p);
    if (nl < 0) return "";

    String body;
    int pos = nl + 1;
    const int len = (int)resp.length();
    while (pos < len) {
        int nextNl = resp.indexOf('\n', pos);
        int end = (nextNl < 0) ? len : nextNl;
        String line = resp.substring(pos, end);
        String trimmed = line;
        trimmed.trim();
        if (trimmed == "OK" || trimmed == "ERROR" ||
            trimmed.startsWith("+CMS ERROR:") || trimmed.startsWith("+CME ERROR:")) {
            break;
        }
        if (trimmed.startsWith("+QMTRECV:") || trimmed.startsWith("+QMTSTAT:") ||
            trimmed.startsWith("+QMTDISC:")) {
            // Skip any interleaved MQTT URC (already queued by _stashUrcs)
        } else {
            if (body.length() > 0) body += '\n';
            line.replace("\r", "");
            body += line;
        }
        if (nextNl < 0) break;
        pos = nextNl + 1;
    }
    body.trim();
    return _decodeUcs2HexIfNeeded(body);
}

String _extractCmgrSender(const String& resp) {
    int p = resp.indexOf("+CMGR:");
    if (p < 0) return "";
    int nl = resp.indexOf('\n', p);
    String hdr = (nl < 0) ? resp.substring(p) : resp.substring(p, nl);
    int q1 = hdr.indexOf('"');
    if (q1 < 0) return "";
    int q2 = hdr.indexOf('"', q1 + 1);
    if (q2 < 0) return "";
    int q3 = hdr.indexOf('"', q2 + 1);
    if (q3 < 0) return "";
    int q4 = hdr.indexOf('"', q3 + 1);
    if (q4 < 0) return "";
    String sender = hdr.substring(q3 + 1, q4);
    sender.trim();
    return sender;
}

bool _parseSingleCmti(const String& line, char memOut[4], int& idxOut) {
    memOut[0] = '\0';
    idxOut = -1;
    int p = line.indexOf("+CMTI:");
    if (p < 0) return false;
    int q1 = line.indexOf('"', p);
    int q2 = (q1 >= 0) ? line.indexOf('"', q1 + 1) : -1;
    if (q1 >= 0 && q2 > q1) {
        String m = line.substring(q1 + 1, q2);
        m.trim();
        strncpy(memOut, m.c_str(), 3);
        memOut[3] = '\0';
    }
    int comma = line.indexOf(',', (q2 > 0) ? q2 : p);
    if (comma < 0) return false;
    idxOut = line.substring(comma + 1).toInt();
    return idxOut >= 0;
}

bool _isCusdComplete(const String& resp, int cusdPos) {
    if (cusdPos < 0) return false;
    int q1 = resp.indexOf('"', cusdPos);
    int nlAfter = resp.indexOf('\n', cusdPos);
    if (q1 < 0) {
        // Unquoted short URC like "+CUSD: 2\r\n" or "+CUSD: 4\r\n"
        return nlAfter >= 0;
    }
    // Quoted response: wait until the closing quote + ",<dcs>\n" arrives
    int q2 = resp.indexOf('"', q1 + 1);
    while (q2 >= 0) {
        int endNl = resp.indexOf('\n', q2 + 1);
        if (endNl >= 0) {
            String tail = resp.substring(q2 + 1, endNl);
            tail.trim();
            if (tail.length() == 0 || tail.startsWith(",")) {
                return true;
            }
        }
        q2 = resp.indexOf('"', q2 + 1);
    }
    return false;
}

} // namespace

void LteMqttManager::_captureBalanceLine(const String& line, bool fromLoop) {
    if (line.startsWith("+CMTI:")) {
        if (_balState == BAL_IDLE) {
            char mem[4] = {};
            int idx = -1;
            if (_parseSingleCmti(line, mem, idx) && _otpSmsCount < MAX_OTP_SMS_SLOTS) {
                bool dup = false;
                for (int i = 0; i < _otpSmsCount; i++) {
                    if (_otpSmsIdx[i] == idx && strcmp(_otpSmsMem[i], mem) == 0) {
                        dup = true;
                        break;
                    }
                }
                if (!dup) {
                    _otpSmsIdx[_otpSmsCount] = idx;
                    strncpy(_otpSmsMem[_otpSmsCount], mem, 3);
                    _otpSmsMem[_otpSmsCount][3] = '\0';
                    _otpSmsCount++;
                }
            }
            return;
        }
        if (_balState != BAL_PUBLISH_RESULT) {
            int prev = _balSmsCount;
            _parseCmtiIndices(line, _balSmsIdx, _balSmsCount, MAX_BAL_SMS_SLOTS);
            if (prev == 0 && _balSmsCount > 0 && _balFirstSmsAt == 0) {
                _balFirstSmsAt = millis();
            }
        }
        return;
    }

    if (_balState == BAL_IDLE || _balState == BAL_PUBLISH_RESULT) return;

    bool isUssdLine = line.startsWith("+CUSD:");
    if ((fromLoop || isUssdLine) && !_inBalAt &&
        (_balState == BAL_WAIT_USSD || _balState == BAL_WAIT_SMS_SEND ||
         _balState == BAL_WAIT_MISSED_CALL)) {
        _balRxBuf += line;
        _balRxBuf += '\n';
        _balLastRxMs = millis();
    }
}

void LteMqttManager::_initSmsForwarding() {
    _otpSmsCount = 0;
    _lastOtpPollMs = millis();
    _atWaitOk("AT+CMGF=1", 2000UL);
    _atWaitOk("AT+CSCS=\"GSM\"", 2000UL);
    _atWaitOk("AT+CNMI=2,1,0,0,0", 2000UL);
    _atWaitOk("AT+CPMS?", 2000UL);
}

void LteMqttManager::_publishSmsIndex(int idx, const char* mem) {
    if (idx < 0 || !_connected) return;
    if (mem && mem[0] != '\0') {
        String cpms = String("AT+CPMS=\"") + mem + "\",\"" + mem + "\",\"" + mem + "\"";
        _atWaitOk(cpms, 2000UL);
    }

    String r = _atWaitOk("AT+CMGR=" + String(idx), 3000UL);
    String sender = _extractCmgrSender(r);
    String body   = _extractCmgrBody(r);
    _atWaitOk("AT+CMGD=" + String(idx), 2000UL);

    if (body.length() == 0) return;
    String msg = sender.length() ? (sender + ": " + body) : body;
    msg = _normalizeBalanceText(msg);

    bool ok = _publishRaw(SIM_OTP_TOPIC,
                          (const uint8_t*)msg.c_str(),
                          msg.length());
    Serial.printf("[LTE-MQTT] Incoming SMS -> %s (%s): %s\n",
                  SIM_OTP_TOPIC, ok ? "OK" : "FAILED", msg.c_str());
}

void LteMqttManager::_stepOtpForwarding() {
    if (!_connected || _balState != BAL_IDLE || !_serial()) return;

    if (_otpSmsCount > 0) {
        int count = _otpSmsCount;
        int idxs[MAX_OTP_SMS_SLOTS];
        char mems[MAX_OTP_SMS_SLOTS][4];
        for (int i = 0; i < count; i++) {
            idxs[i] = _otpSmsIdx[i];
            strncpy(mems[i], _otpSmsMem[i], 4);
        }
        _otpSmsCount = 0;
        for (int i = 0; i < count; i++) {
            _publishSmsIndex(idxs[i], mems[i]);
        }
        return;
    }

    if (millis() - _lastOtpPollMs >= 15000UL) {
        _lastOtpPollMs = millis();
        String unreadResp = _atWaitOk("AT+CMGL=\"REC UNREAD\"", 3000UL);
        int idxs[MAX_OTP_SMS_SLOTS];
        int count = 0;
        _parseCmglIndices(unreadResp, idxs, count, MAX_OTP_SMS_SLOTS);
        for (int i = 0; i < count; i++) {
            _publishSmsIndex(idxs[i], nullptr);
        }
    }
}

String LteMqttManager::_atWaitOk(const String& cmd, uint32_t timeoutMs) {
    HardwareSerial* s = _serial();
    if (!s) return "";

    _inBalAt = true;
    {
        String stale;
        while (s->available()) stale += (char)s->read();
        if (stale.length()) _stashUrcs(stale);
    }

    Serial.printf("[LTE-MQTT] >> %s\n", cmd.c_str());
    s->print(cmd);
    s->print("\r\n");

    String resp;
    resp.reserve(512);
    unsigned long t0 = millis();
    bool checkPending = false;

    while (millis() - t0 < timeoutMs) {
        while (s->available()) {
            char c = (char)s->read();
            resp += c;
            if (c == '\n') checkPending = true;
        }
        if (checkPending) {
            checkPending = false;
            if (_hasLineToken(resp, "OK", false) || _hasAtErrorLine(resp)) {
                break;
            }
        }
        delay(5);
    }
    _stashUrcs(resp);
    _inBalAt = false;

    String logResp = resp;
    logResp.trim();
    if (logResp.length() > 160) logResp = logResp.substring(0, 157) + "...";
    Serial.printf("[LTE-MQTT] << %s\n", logResp.c_str());
    return resp;
}

String LteMqttManager::_detectOperator() {
    String resp = _atWaitOk("AT+COPS?", 3000UL);
    int p = resp.indexOf("+COPS:");
    if (p < 0) return "";
    int nl = resp.indexOf('\n', p);
    String line = (nl < 0) ? resp.substring(p) : resp.substring(p, nl);
    int q1 = line.indexOf('"');
    if (q1 < 0) return "";
    int q2 = line.indexOf('"', q1 + 1);
    if (q2 < 0) return "";
    String oper = line.substring(q1 + 1, q2);
    oper.trim();
    return oper;
}

static uint32_t _currentUtcEpoch() {
    if (lastKnownTime <= 1600000000) return 0;
    return (uint32_t)(lastKnownTime + ((millis() - lastKnownMillis) / 1000UL));
}

static uint32_t _istDayFromUtc(uint32_t utc) {
    return (utc + 19800UL) / 86400UL;   // IST = UTC+05:30
}

static const char* _parseUint64Str(const char* p, uint64_t& out, bool& ok) {
    ok = false;
    out = 0;
    if (!p) return nullptr;
    while (*p == ' ' || *p == '\t') p++;
    if (!isDigit((unsigned char)*p)) return p;
    ok = true;
    while (isDigit((unsigned char)*p)) {
        out = out * 10ULL + (uint64_t)(*p - '0');
        p++;
    }
    return p;
}

bool LteMqttManager::_readModemDataCounter(uint64_t& sentBytes, uint64_t& recvBytes) {
    String resp = _atWaitOk("AT+QGDCNT?", 2000UL);
    int p = resp.indexOf("+QGDCNT:");
    if (p < 0) return false;
    const char* cur = resp.c_str() + p + 8;
    bool ok1 = false, ok2 = false;
    cur = _parseUint64Str(cur, sentBytes, ok1);
    if (!ok1 || !cur) return false;
    while (*cur == ' ' || *cur == ',') cur++;
    _parseUint64Str(cur, recvBytes, ok2);
    return ok2;
}

void LteMqttManager::resetPlanCounters() {
    _lastDataSaveMs = millis();
    _lastSavedBytes = 0;
    if (_serial()) {
        netMgr.setLteBusy(true);
        _atWaitOk("AT+QGDCNT=0", 2000UL);
        _atWaitOk("AT+QGDCNT=1", 2000UL);
        netMgr.setLteBusy(false);
        ltePlan.reset_pending = false;
    } else {
        ltePlan.reset_pending = true;
    }
}

bool LteMqttManager::_sampleDataCounter(bool forceSave, uint64_t* sentOut, uint64_t* recvOut) {
    if (!_serial()) return false;

    bool dirty = false;
    if (ltePlan.reset_pending) {
        _atWaitOk("AT+QGDCNT=0", 2000UL);
        _atWaitOk("AT+QGDCNT=1", 2000UL);
        ltePlan.reset_pending = false;
        ltePlan.last_modem_bytes = 0;
        dirty = true;
    }

    uint32_t utcNow = _currentUtcEpoch();
    if (ltePlan.valid_days > 0 && ltePlan.start_epoch == 0 && utcNow > 0) {
        ltePlan.start_epoch = utcNow;
        ltePlan.day_num = _istDayFromUtc(utcNow);
        dirty = true;
    }

    uint64_t sent = 0, recv = 0;
    if (!_readModemDataCounter(sent, recv)) {
        if (dirty || forceSave) saveLtePlanConfig();
        return false;
    }
    if (sentOut) *sentOut = sent;
    if (recvOut) *recvOut = recv;

    uint64_t cur = sent + recv;
    uint64_t delta = (cur >= ltePlan.last_modem_bytes)
                     ? (cur - ltePlan.last_modem_bytes)
                     : cur;
    ltePlan.last_modem_bytes = cur;
    ltePlan.total_bytes += delta;

    if (utcNow > 0) {
        uint32_t curDay = _istDayFromUtc(utcNow);
        if (ltePlan.day_num == 0) {
            ltePlan.day_num = curDay;
            dirty = true;
        } else if (curDay != ltePlan.day_num) {
            ltePlan.day_num = curDay;
            ltePlan.day_bytes = 0;
            dirty = true;
        }
    }
    ltePlan.day_bytes += delta;

    bool byteThresh = (ltePlan.total_bytes >= _lastSavedBytes) &&
                      (ltePlan.total_bytes - _lastSavedBytes >= 524288ULL);
    bool timeThresh = (delta > 0) && (millis() - _lastDataSaveMs >= 300000UL);
    if (forceSave || dirty || byteThresh || timeThresh) {
        _atWaitOk("AT+QGDCNT=1", 2000UL);
        saveLtePlanConfig();
        _lastSavedBytes = ltePlan.total_bytes;
        _lastDataSaveMs = millis();
    }
    return true;
}

String LteMqttManager::_buildLocalBalanceText(const String& oper, bool modemOk,
                                              uint64_t modemSent, uint64_t modemRecv) {
    String out = oper.length() ? oper : String("LTE");
    uint32_t utcNow = _currentUtcEpoch();

    if (ltePlan.valid_days > 0) {
        if (ltePlan.start_epoch > 0 && utcNow > 0) {
            uint32_t startDay = _istDayFromUtc(ltePlan.start_epoch);
            uint32_t curDay   = _istDayFromUtc(utcNow);
            uint32_t elapsed  = (curDay >= startDay) ? (curDay - startDay) : 0;
            uint32_t left     = (ltePlan.valid_days > elapsed) ? (ltePlan.valid_days - elapsed) : 0;
            if (left == 0) {
                out += " | Expired (0/" + String(ltePlan.valid_days) + " days left)";
            } else {
                out += " | Days left: " + String(left) + "/" + String(ltePlan.valid_days);
            }
        } else {
            out += " | Plan: " + String(ltePlan.valid_days) + " days (awaiting time sync)";
        }

        double dayUsedMB = (double)ltePlan.day_bytes / 1048576.0;
        if (ltePlan.daily_mb > 0) {
            double dayLeftMB = (double)ltePlan.daily_mb - dayUsedMB;
            if (dayLeftMB < 0.0) dayLeftMB = 0.0;
            out += " | Today: " + String(dayUsedMB, 2) + "/" + String(ltePlan.daily_mb) +
                   " MB (" + String(dayLeftMB, 2) + " MB left)";
        } else {
            out += " | Today: " + String(dayUsedMB, 2) + " MB";
        }

        double totUsedMB = (double)ltePlan.total_bytes / 1048576.0;
        if (ltePlan.total_mb > 0) {
            double totLeftMB = (double)ltePlan.total_mb - totUsedMB;
            if (totLeftMB < 0.0) totLeftMB = 0.0;
            out += " | Total: " + String(totUsedMB, 2) + "/" + String(ltePlan.total_mb) +
                   " MB (" + String(totLeftMB, 2) + " MB left)";
        } else {
            out += " | Total used: " + String(totUsedMB, 2) + " MB";
        }
    } else if (modemOk) {
        double totMB = (double)(modemSent + modemRecv) / 1048576.0;
        double txMB  = (double)modemSent / 1048576.0;
        double rxMB  = (double)modemRecv / 1048576.0;
        out += " | Session data: " + String(totMB, 2) + " MB (TX " +
               String(txMB, 2) + ", RX " + String(rxMB, 2) +
               ") | No plan set (send days,dailyMB,totalMB to " PLAN_TOPIC ")";
    } else {
        out += " | No plan set (send days,dailyMB,totalMB to " PLAN_TOPIC ")";
    }
    return out;
}

bool LteMqttManager::_startUssdAsync(const char* code, String& outErr) {
    _atWaitOk("AT+CSCS=\"GSM\"", 2000UL);

    String cmd = String("AT+CUSD=1,\"") + code + "\",15";
    String resp = _atWaitOk(cmd, 4000UL);
    if (_hasAtErrorLine(resp)) {
        outErr = "USSD rejected by network/modem";
        return false;
    }

    _balRxBuf = "";
    int cusdPos = resp.indexOf("+CUSD:");
    if (cusdPos >= 0) {
        // +CUSD already arrived inside the initial command response
        _balRxBuf = resp.substring(cusdPos);
    }
    _balState = BAL_WAIT_USSD;
    _balStateStart = millis();
    _balLastRxMs = millis();
    return true;
}

bool LteMqttManager::_prepSmsReceive(String& outErr) {
    if (_atWaitOk("AT+CMGF=1", 2000UL).indexOf("OK") < 0) {
        outErr = "SMS text mode failed";
        return false;
    }
    _atWaitOk("AT+CSCS=\"GSM\"", 2000UL);
    _atWaitOk("AT+CNMI=2,1,0,0,0", 2000UL);

    // Snapshot already-unread SMS indices so fallback CMGL only reads new replies
    _balPreCount = 0;
    String pre = _atWaitOk("AT+CMGL=\"REC UNREAD\"", 3000UL);
    _parseCmglIndices(pre, _balPreUnread, _balPreCount, MAX_BAL_SMS_SLOTS);
    return true;
}

bool LteMqttManager::_startSmsAsync(const char* number, const char* body, String& outErr) {
    HardwareSerial* s = _serial();
    if (!s) {
        outErr = "LTE serial unavailable";
        return false;
    }

    if (!_prepSmsReceive(outErr)) return false;

    _inBalAt = true;
    String cmd = String("AT+CMGS=\"") + number + "\"";
    String prompt = _at(cmd, ">", 5000UL);
    _inBalAt = false;
    if (prompt.indexOf(">") < 0) {
        outErr = "SMS prompt failed (SIM may block SMS)";
        return false;
    }

    Serial.printf("[LTE-MQTT] >> SMS to %s: %s\n", number, body);
    s->print(body);
    s->write((uint8_t)0x1A);

    _balRxBuf = "";
    _balSmsCount = 0;
    _balFirstSmsAt = 0;
    _balState = BAL_WAIT_SMS_SEND;
    _balStateStart = millis();
    _balLastRxMs = millis();
    return true;
}

bool LteMqttManager::_startMissedCallAsync(const char* number, String& outErr) {
    // Ensure AT port is responsive before dialing
    if (_atWaitOk("AT", 2000UL).indexOf("OK") < 0) {
        outErr = "modem busy";
        return false;
    }

    String cmd = String("ATD") + number + ";";
    String resp = _atWaitOk(cmd, 5000UL);
    if (_hasAtErrorLine(resp) ||
        (resp.indexOf("NO CARRIER") >= 0 && resp.indexOf("OK") < 0)) {
        outErr = "missed call rejected (VoLTE unavailable)";
        return false;
    }

    _balRxBuf = "";
    _balState = BAL_WAIT_MISSED_CALL;
    _balStateStart = millis();
    _balLastRxMs = millis();
    return true;
}

void LteMqttManager::_finishBalance(const String& result) {
    _balResult = _normalizeBalanceText(result);
    if (_balResult.length() == 0) _balResult = "Empty balance response";
    _balRxBuf = "";
    _balState = BAL_PUBLISH_RESULT;
    _balStateStart = millis();
    Serial.printf("[LTE-MQTT] Balance ready (%u bytes): %s\n",
                  (unsigned)_balResult.length(), _balResult.c_str());
}

void LteMqttManager::startBalanceQuery(const char* customUssd) {
    if (_balState != BAL_IDLE) {
        Serial.println(F("[LTE-MQTT] Balance query already in progress"));
        return;
    }
    if (!_connected || !_serial()) {
        _finishBalance("LTE not connected");
        return;
    }

    netMgr.setLteBusy(true);
    _balRxBuf = "";
    _balResult = "";
    _balUssdErr = "";
    _balUssdSecondary = nullptr;
    _balUseSmsFallback = false;
    _balIsJio = false;
    _balTriedMissedCall = false;
    _balSmsCount = 0;
    _balPreCount = 0;
    _balFirstSmsAt = 0;

    String err;
    if (customUssd && customUssd[0] != '\0') {
        if (!_startUssdAsync(customUssd, err)) {
            _finishBalance(err);
        }
        return;
    }

    String oper = _detectOperator();
    LteOperator op = _classifyOperator(oper);
    Serial.printf("[LTE-MQTT] Balance query: operator=\"%s\" class=%d\n",
                  oper.c_str(), (int)op);

    // On Jio (no USSD, IMS SMS/1299 blocked on EC200U-CN) or whenever a local
    // recharge plan is configured via AC4A88/SetPlan, use AT+QGDCNT? + NVS plan.
    if (op == OP_JIO || ltePlan.valid_days > 0) {
        uint64_t sent = 0, recv = 0;
        bool ok = _sampleDataCounter(true, &sent, &recv);
        _finishBalance(_buildLocalBalanceText(oper, ok, sent, recv));
        return;
    }

    const char* ussdPrimary = "*121#";
    _balUssdSecondary = nullptr;
    _balSmsNum = "199";
    _balSmsCmd = "BAL";
    _balUseSmsFallback = true;

    if (op == OP_AIRTEL) {
        ussdPrimary = "*121*2#";
        _balUssdSecondary = "*121#";
        _balSmsNum = "121";
    } else if (op == OP_VI) {
        ussdPrimary = "*199*2*1#";
        _balUssdSecondary = "*199#";
        _balSmsNum = "199";
    } else if (op == OP_BSNL) {
        ussdPrimary = "*124#";
        _balUssdSecondary = "*123#";
        _balSmsNum = "123";
    }

    if (!_startUssdAsync(ussdPrimary, err)) {
        _balUssdErr = err;
        if (_balUssdSecondary) {
            const char* sec = _balUssdSecondary;
            _balUssdSecondary = nullptr;
            if (_startUssdAsync(sec, err)) return;
            _balUssdErr = err;
        }
        if (!_startSmsAsync(_balSmsNum, _balSmsCmd, err)) {
            _finishBalance("Balance unavailable (" +
                           (oper.length() ? oper : String("unknown")) +
                           " | USSD: " + _balUssdErr + " | SMS: " + err + ")");
        }
    }
}

void LteMqttManager::_stepBalance() {
    if (_balState == BAL_IDLE) return;
    unsigned long now = millis();

    if (_balState == BAL_PUBLISH_RESULT) {
        if (_connected) {
            // Confirm AT parser is idle (e.g. after an SMS send timeout) before QMTPUBEX
            if (_atWaitOk("AT", 1000UL).indexOf("OK") < 0) {
                if (now - _balStateStart < 30000UL) return;
            }
            String out = _balResult;
            _balResult = "";
            _balState = BAL_IDLE;
            netMgr.setLteBusy(false);
            bool ok = _publishRaw(BALANCE_RESPONSE,
                                  (const uint8_t*)out.c_str(),
                                  out.length());
            Serial.printf("[LTE-MQTT] Balance published to %s -> %s\n",
                          BALANCE_RESPONSE, ok ? "OK" : "FAILED");
        } else if (now - _balStateStart >= 30000UL) {
            Serial.println(F("[LTE-MQTT] Balance publish abandoned (MQTT disconnected)"));
            _balResult = "";
            _balState = BAL_IDLE;
            netMgr.setLteBusy(false);
        }
        return;
    }

    if (_balState == BAL_WAIT_USSD) {
        int cusdPos = _balRxBuf.indexOf("+CUSD:");
        bool complete = _isCusdComplete(_balRxBuf, cusdPos);
        bool errLine  = _hasAtErrorLine(_balRxBuf);
        bool quietEnd = (cusdPos >= 0) && (now - _balLastRxMs >= 600UL);
        bool timedOut = (now - _balStateStart >= 12000UL);

        if (!complete && !errLine && !quietEnd && !timedOut) return;

        if (cusdPos >= 0) {
            int afterTag = cusdPos + 6;
            while (afterTag < (int)_balRxBuf.length() && _balRxBuf[afterTag] == ' ') afterTag++;
            int m = _balRxBuf.substring(afterTag).toInt();

            int q1 = _balRxBuf.indexOf('"', afterTag);
            String body;
            int dcs = 15;
            if (q1 >= 0) {
                String slice = _balRxBuf.substring(q1 + 1);
                int q2 = slice.lastIndexOf('"');
                if (q2 >= 0) {
                    body = slice.substring(0, q2);
                    String afterQ = slice.substring(q2 + 1);
                    int comma = afterQ.indexOf(',');
                    if (comma >= 0) dcs = afterQ.substring(comma + 1).toInt();
                } else {
                    body = slice;
                }
            }

            if (m == 1) {
                _atWaitOk("AT+CUSD=2", 2000UL);
            }
            if (dcs == 72 || _looksLikeUcs2Hex(body)) {
                body = _decodeUcs2HexIfNeeded(body);
            }
            body = _normalizeBalanceText(body);

            if ((m == 0 || m == 1) && body.length() > 0) {
                _finishBalance(body);
                return;
            }
            _balUssdErr = (m == 4) ? "USSD not supported by network"
                        : (m == 2) ? "USSD session terminated by network"
                        :            "Empty USSD reply";
        } else {
            _balUssdErr = errLine ? "USSD error" : "USSD timeout";
        }

        String err;
        if (_balUssdSecondary) {
            const char* sec = _balUssdSecondary;
            _balUssdSecondary = nullptr;
            if (_startUssdAsync(sec, err)) return;
            _balUssdErr = err;
        }
        if (_balUseSmsFallback) {
            if (_startSmsAsync(_balSmsNum, _balSmsCmd, err)) return;
            _finishBalance("Balance unavailable (USSD: " + _balUssdErr + " | SMS: " + err + ")");
            return;
        }
        _finishBalance(_balUssdErr);
        return;
    }

    if (_balState == BAL_WAIT_SMS_SEND) {
        if (_hasLineToken(_balRxBuf, "+CMGS:", true) && _hasLineToken(_balRxBuf, "OK", false)) {
            Serial.println(F("[LTE-MQTT] SMS sent OK, waiting for operator reply..."));
            _balRxBuf = "";
            _balState = BAL_WAIT_SMS_REPLY;
            _balStateStart = now;
            _balLastPollAt = now;
            return;
        }
        bool hasErr = _hasAtErrorLine(_balRxBuf);
        bool timedOut = (now - _balStateStart >= 65000UL);
        if (hasErr || timedOut) {
            String raw = _balRxBuf;
            raw.trim();
            Serial.printf("[LTE-MQTT] SMS send %s, raw=\"%s\"\n",
                          hasErr ? "error" : "timeout", raw.c_str());
            String reason = "SMS send ";
            int cmsPos = raw.indexOf("+CMS ERROR:");
            if (cmsPos >= 0) {
                int nl = raw.indexOf('\n', cmsPos);
                reason = (nl < 0) ? raw.substring(cmsPos) : raw.substring(cmsPos, nl);
                reason.trim();
            } else {
                reason += hasErr ? "error" : "timeout";
            }
            String msg = _balUssdErr.length()
                ? ("Balance unavailable (USSD: " + _balUssdErr + " | SMS: " + reason + ")")
                : ("SMS query failed: " + reason);
            if (_balIsJio && !_balTriedMissedCall) {
                _balTriedMissedCall = true;
                String callErr;
                Serial.println(F("[LTE-MQTT] Jio SMS failed, trying 1299 missed-call fallback..."));
                if (_startMissedCallAsync("1299", callErr)) return;
                msg += " | 1299: " + callErr;
            }
            _finishBalance(msg);
        }
        return;
    }

    if (_balState == BAL_WAIT_MISSED_CALL) {
        bool ended = (_balRxBuf.indexOf("NO CARRIER") >= 0) ||
                     (_balRxBuf.indexOf("BUSY") >= 0) ||
                     (_balRxBuf.indexOf("NO ANSWER") >= 0) ||
                     _hasAtErrorLine(_balRxBuf);
        bool gotSms = (_balSmsCount > 0);
        bool callWaitDone = (now - _balStateStart >= 7000UL);

        if (ended || gotSms || callWaitDone) {
            if (!ended) {
                _atWaitOk("AT+CHUP", 2000UL);
            }
            Serial.println(F("[LTE-MQTT] 1299 call finished, waiting for Jio SMS reply..."));
            _balRxBuf = "";
            _balState = BAL_WAIT_SMS_REPLY;
            _balStateStart = now;
            _balLastPollAt = now;
        }
        return;
    }

    if (_balState == BAL_WAIT_SMS_REPLY) {
        if (_balSmsCount > 0 && _balFirstSmsAt == 0) {
            _balFirstSmsAt = now;
        }

        if (_balSmsCount == 0 && (now - _balLastPollAt >= 5000UL)) {
            _balLastPollAt = now;
            String unreadResp = _atWaitOk("AT+CMGL=\"REC UNREAD\"", 3000UL);
            int allUnread[MAX_BAL_SMS_SLOTS];
            int allCount = 0;
            _parseCmglIndices(unreadResp, allUnread, allCount, MAX_BAL_SMS_SLOTS);
            for (int i = 0; i < allCount; i++) {
                if (!_containsIdx(_balPreUnread, _balPreCount, allUnread[i])) {
                    _addUniqueIdx(_balSmsIdx, _balSmsCount, MAX_BAL_SMS_SLOTS, allUnread[i]);
                }
            }
            if (_balSmsCount > 0 && _balFirstSmsAt == 0) {
                _balFirstSmsAt = now;
            }
        }

        bool ready = (_balSmsCount > 0) &&
                     ((now - _balFirstSmsAt >= 2000UL) || (now - _balStateStart >= 20000UL));
        if (ready) {
            String combined;
            for (int i = 0; i < _balSmsCount; i++) {
                String r = _atWaitOk("AT+CMGR=" + String(_balSmsIdx[i]), 3000UL);
                String part = _extractCmgrBody(r);
                if (part.length() > 0) {
                    if (combined.length() > 0) combined += '\n';
                    combined += part;
                }
                _atWaitOk("AT+CMGD=" + String(_balSmsIdx[i]), 2000UL);
            }
            combined = _normalizeBalanceText(combined);
            if (combined.length() > 0) {
                _finishBalance(combined);
            } else {
                _finishBalance("Empty SMS balance reply");
            }
            return;
        }

        if (now - _balStateStart >= 20000UL) {
            _finishBalance("No SMS balance reply received (timeout)");
        }
    }
}
