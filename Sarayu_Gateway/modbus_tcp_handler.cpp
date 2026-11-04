#include "modbus_tcp_handler.h"
#include "settings.h"
#include <new>
#include <string.h>

ModbusTcpHandler modbusTcpHandler;

// ─────────────────────────────────────────────────────────────────────────────
//  Constructor / begin
// ─────────────────────────────────────────────────────────────────────────────

ModbusTcpHandler::ModbusTcpHandler() {}

void ModbusTcpHandler::begin() {
}

// ─────────────────────────────────────────────────────────────────────────────
//  writeGroupConfig  — stores raw CSV in RAM, rebuilds arrays
// ─────────────────────────────────────────────────────────────────────────────

void ModbusTcpHandler::writeGroupConfig(int groupIndex, const char* data, size_t len) {
    if (groupIndex < 0 || groupIndex >= MODBUS_GROUP_COUNT) return;
    if (len == 0) return;

    int tagCount = 0;
    if (!_validateChunk(data, len, tagCount)) {
        return;
    }

    _groupConfigCSV[groupIndex] = String(data, len);
    _groupTagCount[groupIndex]  = tagCount;

    // Persist to NVS so config survives reboot
    saveTcpGroupConfig(groupIndex, _groupConfigCSV[groupIndex]);

    abortPublish();
    _rebuildIndex(groupIndex);
    _globalIndex = 0;
}

// ─────────────────────────────────────────────────────────────────────────────
//  resetConfig  — clear everything
// ─────────────────────────────────────────────────────────────────────────────

void ModbusTcpHandler::resetConfig() {
    abortPublish();
    for (int g = 0; g < MODBUS_GROUP_COUNT; g++) {
        _groupConfigCSV[g] = "";
        _groupTagCount[g]  = 0;
        _groupStartIdx[g]  = 0;
        saveTcpGroupConfig(g, "");   // erase from flash
    }
    _totalTags    = 0;
    _globalIndex  = 0;
    _freeArrays();
    _tcpClient.stop();
    _connectedIp   = "";
    _connectedPort = 0;
}

// ─────────────────────────────────────────────────────────────────────────────
//  deleteGroup  — clear one group
// ─────────────────────────────────────────────────────────────────────────────

bool ModbusTcpHandler::deleteGroup(int groupIndex) {
    if (groupIndex < 0 || groupIndex >= MODBUS_GROUP_COUNT) return false;
    abortPublish();

    bool hadConfig = (_groupTagCount[groupIndex] > 0);
    _groupConfigCSV[groupIndex] = "";
    _groupTagCount[groupIndex]  = 0;

    // Remove from NVS
    saveTcpGroupConfig(groupIndex, "");
    _rebuildIndex(groupIndex);
    _globalIndex = 0;

    return hadConfig;
}

// ─────────────────────────────────────────────────────────────────────────────
//  updateData  — round-robin TCP Modbus queries, 100 ms gate
// ─────────────────────────────────────────────────────────────────────────────

void ModbusTcpHandler::updateData() {
    if (_totalTags == 0) return;

    unsigned long now = millis();
    if (now - _lastQueryTime < 100) return;
    _lastQueryTime = now;

    if (_globalIndex >= (size_t)_totalTags) _globalIndex = 0;

    // Find the group and local index for the current global index
    int grp = 0;
    size_t loc = 0;
    bool found = false;
    size_t running = 0;
    for (int g = 0; g < MODBUS_GROUP_COUNT && !found; g++) {
        if (_groupTagCount[g] == 0) continue;
        if (_globalIndex < running + (size_t)_groupTagCount[g]) {
            grp = g;
            loc = _globalIndex - running;
            found = true;
        }
        running += _groupTagCount[g];
    }
    if (!found) { _globalIndex = 0; return; }

    if (!successCounts[grp] || !totalCounts[grp]) {
        _rebuildIndex(grp);
        return;
    }

    totalCounts[grp][loc]++;

    bool ok = _queryTag(grp, loc);

    if (ok) {
        successCounts[grp][loc]++;
        tagStatuses[grp][loc] = true;
        digitalWrite(LED_MODBUS, HIGH);
    } else {
        tagStatuses[grp][loc] = false;
        digitalWrite(LED_MODBUS, LOW);
    }

    _globalIndex = (_globalIndex + 1) % _totalTags;
}

// ─────────────────────────────────────────────────────────────────────────────
//  _queryTag  — raw Modbus TCP read over WiFiClient
// ─────────────────────────────────────────────────────────────────────────────

bool ModbusTcpHandler::_queryTag(int grp, size_t loc) {
    DeviceConfigTCP dev;
    if (!_parseTagFromRAM(grp, loc, dev)) return false;

    uint16_t port = localSettings.tcp_port;
    if (port == 0) port = 502;   // safety fallback to default
    uint16_t qty = (dev.length > 2) ? 2 : dev.length;

    // Connect (or reuse) TCP connection to the target server
    if (!_connectToServer(dev.ipAddress, port)) {
        return false;
    }

    // Build Modbus TCP read request (12 bytes)
    _txId++;
    uint8_t req[12];
    req[0]  = (_txId >> 8) & 0xFF;   // Transaction ID Hi
    req[1]  = _txId & 0xFF;          // Transaction ID Lo
    req[2]  = 0x00;                   // Protocol ID Hi (Modbus = 0)
    req[3]  = 0x00;                   // Protocol ID Lo
    req[4]  = 0x00;                   // Length Hi
    req[5]  = 0x06;                   // Length Lo (6 bytes follow)
    req[6]  = dev.unitId;             // Unit ID
    req[7]  = dev.functionCode;      // Function Code (3 or 4)
    req[8]  = (dev.address >> 8) & 0xFF;  // Start Address Hi
    req[9]  = dev.address & 0xFF;        // Start Address Lo
    req[10] = (qty >> 8) & 0xFF;          // Quantity Hi
    req[11] = qty & 0xFF;                 // Quantity Lo

    _tcpClient.write(req, 12);

    // Read response: 7-byte header + 1 FC + 1 byteCount + data.
    // 300 ms cap (local LAN slaves answer in <50 ms) so a dead/slow slave
    // can't freeze the main loop and stall MQTT keepalive. yield() lets the
    // TCP/IP stack and watchdog breathe while we wait.
    uint8_t resp[256];
    size_t  totalRead  = 0;
    size_t  needed     = 9;   // minimum (7 header + FC + byteCount)
    unsigned long t0 = millis();
    while (millis() - t0 < 300 && totalRead < needed) {
        while (_tcpClient.available() && totalRead < sizeof(resp)) {
            resp[totalRead++] = _tcpClient.read();
            if (totalRead == 9) {
                uint8_t byteCount = resp[8];
                needed = 9 + byteCount;
                if (needed > sizeof(resp)) needed = sizeof(resp);
            }
        }
        yield();   // keep WiFi/ETH stack + watchdog healthy during the wait
    }

    if (totalRead < 9) {
        return false;
    }

    // Check for Modbus exception response (FC | 0x80)
    if (resp[7] & 0x80) {
        return false;
    }

    // Parse register data (starts at resp[9], big-endian 16-bit words)
    uint16_t reg0 = ((uint16_t)resp[9] << 8) | resp[10];
    float value = 0.0f;

    if (dev.length == 1) {
        if (dev.dataType == MB_TYPE_INT) {
            value = (float)(int16_t)reg0;
        } else {
            // Single 16-bit float is unusual; treat as int
            value = (float)(int16_t)reg0;
        }
    } else {
        uint16_t reg1 = ((uint16_t)resp[11] << 8) | resp[12];
        if (dev.dataType == MB_TYPE_INT) {
            value = (float)(int32_t)(((uint32_t)reg0 << 16) | reg1);
        } else {
            uint32_t raw = ((uint32_t)reg0 << 16) | reg1;
            memcpy(&value, &raw, sizeof(float));
        }
    }

    dataArray[grp][loc] = value;
    return true;
}

// ─────────────────────────────────────────────────────────────────────────────
//  _connectToServer  — connect or reuse TCP connection
// ─────────────────────────────────────────────────────────────────────────────

bool ModbusTcpHandler::_connectToServer(const String& ip, uint16_t port) {
    // Already connected to the same server?
    if (_tcpClient.connected() && _connectedIp == ip && _connectedPort == port) {
        return true;
    }

    // Different server — disconnect first
    if (_tcpClient.connected()) {
        _tcpClient.stop();
        delay(5);
    }

    // 400 ms connect timeout — local LAN slaves connect in a few ms; a short
    // cap keeps an unreachable slave from freezing the main loop (and MQTT).
    _tcpClient.setTimeout(400);
    bool ok = _tcpClient.connect(ip.c_str(), port, 400);

    if (ok) {
        _connectedIp   = ip;
        _connectedPort = port;
    } else {
        _connectedIp   = "";
        _connectedPort = 0;
    }
    return ok;
}

// ─────────────────────────────────────────────────────────────────────────────
//  abortPublish / publishData
// ─────────────────────────────────────────────────────────────────────────────

void ModbusTcpHandler::invalidateAll() {
    for (int g = 0; g < MODBUS_GROUP_COUNT; g++) {
        if (tagStatuses[g] && _groupTagCount[g] > 0) {
            memset(tagStatuses[g], 0, _groupTagCount[g] * sizeof(bool));
        }
    }
    if (_tcpClient.connected()) _tcpClient.stop();   // drop the dead socket too
    _connectedIp   = "";
    _connectedPort = 0;
}

void ModbusTcpHandler::abortPublish() {
    _publishing     = false;
    _pubPayload    = "";
    _pubTagsInChunk = 0;
}

bool ModbusTcpHandler::_pubAdvanceOneTag() {
    while (_pubGroup < MODBUS_GROUP_COUNT) {
        if (_groupTagCount[_pubGroup] == 0 || _groupConfigCSV[_pubGroup].length() == 0) {
            _pubGroup++;
            _pubLocal = 0;
            continue;
        }
        if (_pubLocal >= _groupTagCount[_pubGroup]) {
            _pubGroup++;
            _pubLocal = 0;
            continue;
        }
        int loc = _pubLocal++;

        if (tagStatuses[_pubGroup] && tagStatuses[_pubGroup][loc]) {
            DeviceConfigTCP dev;
            if (_parseTagFromRAM(_pubGroup, loc, dev)) {
                _pubPayload += dev.tagName;
                _pubPayload += ',';
                _pubPayload += _formatValue(dataArray[_pubGroup][loc], dev.dataType);
                _pubPayload += ';';
                _pubTagsInChunk++;
            }
        }
        return true;
    }
    return false;
}

bool ModbusTcpHandler::_pubFlushChunk(PubSubClient& mqttClient) {
    if (_pubTagsInChunk == 0) return true;
    _pubPayload += "}";
    bool ok = mqttClient.publish(TCP_DATA_TOPIC, _pubPayload.c_str());
    _pubPayload     = "{";
    _pubTagsInChunk = 0;
    return ok;
}

bool ModbusTcpHandler::_pubFlushChunk(void (*publishFn)(const char*, const char*)) {
    if (_pubTagsInChunk == 0) return true;
    _pubPayload += "}";
    publishFn(TCP_DATA_TOPIC, _pubPayload.c_str());
    _pubPayload     = "{";
    _pubTagsInChunk = 0;
    return true;
}

void ModbusTcpHandler::publishData(PubSubClient& mqttClient, unsigned long publishInterval) {
    if (!mqttClient.connected()) { abortPublish(); return; }
    if (_totalTags == 0) return;

    unsigned long now = millis();
    if (!_publishing) {
        if (now - _lastPublishTime < publishInterval) return;
        _lastPublishTime = now;
        _publishing      = true;
        _pubGroup        = 0;
        _pubLocal        = 0;
        _pubTagsInChunk  = 0;
        _pubPayload.reserve((DATA_CHUNK_SIZE * 20) + 4);
        _pubPayload = "{";
    }
    while (_pubTagsInChunk < DATA_CHUNK_SIZE) {
        if (!_pubAdvanceOneTag()) {
            _pubFlushChunk(mqttClient);
            _publishing = false;
            return;
        }
    }
    if (!_pubFlushChunk(mqttClient)) abortPublish();
}

void ModbusTcpHandler::publishData(void (*publishFn)(const char*, const char*),
                                   unsigned long publishInterval) {
    if (!publishFn || _totalTags == 0) return;
    unsigned long now = millis();
    if (!_publishing) {
        if (now - _lastPublishTime < publishInterval) return;
        _lastPublishTime = now;
        _publishing      = true;
        _pubGroup        = 0;
        _pubLocal        = 0;
        _pubTagsInChunk  = 0;
        _pubPayload.reserve((DATA_CHUNK_SIZE * 20) + 4);
        _pubPayload = "{";
    }
    while (_pubTagsInChunk < DATA_CHUNK_SIZE) {
        if (!_pubAdvanceOneTag()) {
            _pubFlushChunk(publishFn);
            _publishing = false;
            return;
        }
    }
    _pubFlushChunk(publishFn);
}

// ─────────────────────────────────────────────────────────────────────────────
//  publishGroupConfig  — reply with raw CSV from RAM
// ─────────────────────────────────────────────────────────────────────────────

void ModbusTcpHandler::publishGroupConfig(PubSubClient& mqttClient, int groupIndex) {
    if (groupIndex < 0 || groupIndex >= MODBUS_GROUP_COUNT) return;
    String respTopic = tcpResponseDeviceConfigTopic(groupIndex);
    if (_groupConfigCSV[groupIndex].length() == 0) {
        mqttClient.publish(respTopic.c_str(), "No config stored for this group");
        return;
    }
    mqttClient.publish(respTopic.c_str(), _groupConfigCSV[groupIndex].c_str());
}

void ModbusTcpHandler::publishGroupConfig(void (*publishFn)(const char*, const char*),
                                           int groupIndex) {
    if (groupIndex < 0 || groupIndex >= MODBUS_GROUP_COUNT) return;
    String respTopic = tcpResponseDeviceConfigTopic(groupIndex);
    if (_groupConfigCSV[groupIndex].length() == 0) {
        publishFn(respTopic.c_str(), "No config stored for this group");
        return;
    }
    publishFn(respTopic.c_str(), _groupConfigCSV[groupIndex].c_str());
}

// ─────────────────────────────────────────────────────────────────────────────
//  _formatValue
// ─────────────────────────────────────────────────────────────────────────────

String ModbusTcpHandler::_formatValue(float value, uint8_t dataType) {
    if (dataType == MB_TYPE_INT) return String((long)value);
    return String(value, 3);
}

// ─────────────────────────────────────────────────────────────────────────────
//  _parseTagFromRAM
//  Format: field0,...,field6;...  (7 fields per tag, ';'-separated)
//  Fields: tagName,ipAddress,unitId,functionCode,address,dataType,length
// ─────────────────────────────────────────────────────────────────────────────

bool ModbusTcpHandler::_parseTagFromRAM(int groupIndex, size_t tagIndex, DeviceConfigTCP& dst) {
    if (groupIndex < 0 || groupIndex >= MODBUS_GROUP_COUNT) return false;
    const String& csv = _groupConfigCSV[groupIndex];
    if (csv.length() == 0) return false;

    static const size_t MAX_FIELD_LEN = 48;
    char   fieldBuf[TCP_FIELDS_PER_TAG][MAX_FIELD_LEN] = {};
    size_t fieldLen[TCP_FIELDS_PER_TAG] = {0};

    size_t tagsSeen   = 0;
    size_t fieldsDone = 0;
    size_t curLen     = 0;

    const char* s = csv.c_str();
    size_t      n = csv.length();

    auto commitField = [&]() {
        if (tagsSeen == tagIndex && fieldsDone < TCP_FIELDS_PER_TAG) {
            fieldLen[fieldsDone] = curLen;
        }
        fieldsDone++;
        curLen = 0;
    };

    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (c == ',') {
            commitField();
        } else if (c == ';' || c == '\n') {
            commitField();
            if (tagsSeen == tagIndex && fieldsDone == TCP_FIELDS_PER_TAG) goto parse_done;
            tagsSeen++;
            fieldsDone = 0;
        } else if (c == '\r' || c == ' ' || c == '\t') {
            // skip
        } else if (tagsSeen == tagIndex && fieldsDone < TCP_FIELDS_PER_TAG) {
            if (curLen < MAX_FIELD_LEN - 1) fieldBuf[fieldsDone][curLen++] = c;
        }
    }
    if (curLen > 0 || fieldsDone > 0) commitField();
    if (tagsSeen == tagIndex && fieldsDone == TCP_FIELDS_PER_TAG) goto parse_done;
    return false;

parse_done:
    for (int i = 0; i < TCP_FIELDS_PER_TAG; i++) fieldBuf[i][fieldLen[i]] = '\0';

    dst.tagName      = fieldBuf[0];
    dst.ipAddress    = fieldBuf[1];
    dst.unitId       = (uint8_t)strtoul(fieldBuf[2], nullptr, 10);
    dst.functionCode = (uint8_t)strtoul(fieldBuf[3], nullptr, 10);
    dst.address      = (uint16_t)strtoul(fieldBuf[4], nullptr, 10);
    dst.dataType     = (fieldBuf[5][0]=='f'||fieldBuf[5][0]=='F') ? MB_TYPE_FLOAT : MB_TYPE_INT;
    dst.length       = (uint16_t)strtoul(fieldBuf[6], nullptr, 10);
    return true;
}

// ─────────────────────────────────────────────────────────────────────────────
//  _countTagsInCSV
// ─────────────────────────────────────────────────────────────────────────────

int ModbusTcpHandler::_countTagsInCSV(const String& csv) {
    if (csv.length() == 0) return 0;
    int commas = 0;
    for (size_t i = 0; i < csv.length(); i++) {
        if (csv[i] == ',') commas++;
    }
    return commas / (TCP_FIELDS_PER_TAG - 1);
}

// ─────────────────────────────────────────────────────────────────────────────
//  _validateChunk
//  TCP fields: tagName,ipAddress,unitId,functionCode,address,dataType,length
// ─────────────────────────────────────────────────────────────────────────────

bool ModbusTcpHandler::_validateChunk(const char* data, size_t len, int& tagCountOut) {
    tagCountOut = 0;
    if (len == 0) return false;

    const char* const FIELD_NAMES[TCP_FIELDS_PER_TAG] = {
        "tagName","ipAddress","unitId",
        "functionCode","address","dataType","length"
    };

    const size_t MAX_FIELD_LEN = 48;
    char   fieldBuf[TCP_FIELDS_PER_TAG][MAX_FIELD_LEN];
    size_t fieldLen[TCP_FIELDS_PER_TAG];
    memset(fieldBuf, 0, sizeof(fieldBuf));
    memset(fieldLen, 0, sizeof(fieldLen));
    int    fieldIdx = 0;
    size_t curLen   = 0;
    int    tagNum   = 0;

    auto fail = [&](int fi, const char* reason) -> bool {
        (void)fi; (void)reason;
        return false;
    };

    auto validateTag = [&]() -> bool {
        for (int i = 0; i < TCP_FIELDS_PER_TAG; i++) fieldBuf[i][fieldLen[i]] = '\0';
        if (fieldLen[0] == 0) return fail(0, "empty tagName");
        if (fieldLen[1] == 0) return fail(1, "empty ipAddress");
        if (!_isValidUnsigned(fieldBuf[2], fieldLen[2], 247))  return fail(2, "0-247");
        if (!(fieldLen[3]==1 && (fieldBuf[3][0]=='3'||fieldBuf[3][0]=='4')))
                                                               return fail(3, "3 or 4");
        if (!_isValidUnsigned(fieldBuf[4], fieldLen[4], 65535)) return fail(4, "0-65535");
        if (!(fieldLen[5]>0 && (fieldBuf[5][0]=='i'||fieldBuf[5][0]=='I'||
                                 fieldBuf[5][0]=='f'||fieldBuf[5][0]=='F')))
                                                               return fail(5, "i or f");
        if (!(fieldLen[6]==1 && (fieldBuf[6][0]=='1'||fieldBuf[6][0]=='2')))
                                                               return fail(6, "1 or 2");
        return true;
    };

    for (size_t i = 0; i < len; i++) {
        char c = data[i];
        if (c == ',') {
            if (fieldIdx >= TCP_FIELDS_PER_TAG) {
                return false;
            }
            fieldLen[fieldIdx++] = curLen;
            curLen = 0;
        } else if (c == ';') {
            // Skip a trailing ';' that follows a completed tag (fieldIdx and curLen both 0)
            if (fieldIdx == 0 && curLen == 0) continue;
            if (fieldIdx != TCP_FIELDS_PER_TAG - 1) {
                return false;
            }
            fieldLen[fieldIdx++] = curLen; curLen = 0;
            if (!validateTag()) return false;
            tagNum++; tagCountOut++;
            fieldIdx = 0;
            memset(fieldBuf, 0, sizeof(fieldBuf));
            memset(fieldLen, 0, sizeof(fieldLen));
        } else if (c == '\r' || c == '\n' || c == ' ' || c == '\t' || c == '\0') {
            // skip whitespace and null bytes
        } else {
            if (fieldIdx < TCP_FIELDS_PER_TAG && curLen < MAX_FIELD_LEN - 1)
                fieldBuf[fieldIdx][curLen++] = c;
        }
    }
    // A trailing ';' leaves curLen==0 and fieldIdx==0 — skip that empty fragment.
    if (curLen > 0 || fieldIdx > 0) {
        if (fieldIdx != TCP_FIELDS_PER_TAG - 1) {
            return false;
        }
        fieldLen[fieldIdx++] = curLen;
        if (!validateTag()) return false;
        tagNum++; tagCountOut++;
    }

    if (tagCountOut == 0) return false;
    return true;
}

// ─────────────────────────────────────────────────────────────────────────────
//  _isValidUnsigned
// ─────────────────────────────────────────────────────────────────────────────

bool ModbusTcpHandler::_isValidUnsigned(const char* f, size_t len, uint32_t maxVal) {
    if (len == 0 || len > 10) return false;
    for (size_t i = 0; i < len; i++) if (!isDigit((unsigned char)f[i])) return false;
    return (uint32_t)strtoul(f, nullptr, 10) <= maxVal;
}

// ─────────────────────────────────────────────────────────────────────────────
//  _rebuildIndex / array management (same pattern as RTU handler)
// ─────────────────────────────────────────────────────────────────────────────

void ModbusTcpHandler::_rebuildIndex(int changedGroup) {
    if (changedGroup >= 0) _reallocGroupArrays(changedGroup);
    else                    _reallocArrays();

    int running = 0;
    for (int g = 0; g < MODBUS_GROUP_COUNT; g++) {
        _groupStartIdx[g] = running;
        running += _groupTagCount[g];
    }
    _totalTags = running;
}

void ModbusTcpHandler::_freeArrays() {
    for (int g = 0; g < MODBUS_GROUP_COUNT; g++) {
        delete[] dataArray[g];      dataArray[g]      = nullptr;
        delete[] tagStatuses[g];     tagStatuses[g]    = nullptr;
        delete[] successCounts[g];   successCounts[g]  = nullptr;
        delete[] totalCounts[g];     totalCounts[g]    = nullptr;
    }
}

void ModbusTcpHandler::_reallocArrays() {
    _freeArrays();
    for (int g = 0; g < MODBUS_GROUP_COUNT; g++) {
        int n = _groupTagCount[g];
        if (n <= 0) continue;
        dataArray[g]     = new (std::nothrow) float[n]();
        tagStatuses[g]   = new (std::nothrow) bool[n]();
        successCounts[g] = new (std::nothrow) uint16_t[n]();
        totalCounts[g]   = new (std::nothrow) uint16_t[n]();
        if (!dataArray[g] || !tagStatuses[g] || !successCounts[g] || !totalCounts[g]) {
            _freeArrays();
            for (int i = 0; i < MODBUS_GROUP_COUNT; i++) _groupTagCount[i] = 0;
            return;
        }
    }
}

void ModbusTcpHandler::_reallocGroupArrays(int g) {
    if (g < 0 || g >= MODBUS_GROUP_COUNT) return;
    delete[] dataArray[g];      dataArray[g]      = nullptr;
    delete[] tagStatuses[g];    tagStatuses[g]    = nullptr;
    delete[] successCounts[g];  successCounts[g]  = nullptr;
    delete[] totalCounts[g];   totalCounts[g]    = nullptr;

    int n = _groupTagCount[g];
    if (n <= 0) return;
    dataArray[g]     = new (std::nothrow) float[n]();
    tagStatuses[g]   = new (std::nothrow) bool[n]();
    successCounts[g] = new (std::nothrow) uint16_t[n]();
    totalCounts[g]   = new (std::nothrow) uint16_t[n]();
    if (!dataArray[g] || !tagStatuses[g] || !successCounts[g] || !totalCounts[g]) {
        delete[] dataArray[g];      dataArray[g]      = nullptr;
        delete[] tagStatuses[g];    tagStatuses[g]    = nullptr;
        delete[] successCounts[g];  successCounts[g]  = nullptr;
        delete[] totalCounts[g];    totalCounts[g]    = nullptr;
        _groupTagCount[g] = 0;
    }
}

// ─────────────────────────────────────────────────────────────────────────────
//  resetCounters
// ─────────────────────────────────────────────────────────────────────────────

void ModbusTcpHandler::resetCounters() {
    for (int g = 0; g < MODBUS_GROUP_COUNT; g++) {
        if (!successCounts[g] || !totalCounts[g] || _groupTagCount[g] == 0) continue;
        memset(successCounts[g], 0, _groupTagCount[g] * sizeof(uint16_t));
        memset(totalCounts[g],   0, _groupTagCount[g] * sizeof(uint16_t));
    }
}
