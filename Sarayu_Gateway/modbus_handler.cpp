#include "modbus_handler.h"
#include "settings.h"
#include <new>
#include <stdlib.h>
#include <string.h>

// ─────────────────────────────────────────────────────────────────────────────
//  Constructor / begin
// ─────────────────────────────────────────────────────────────────────────────

ModbusHandler::ModbusHandler()
    : mySerial(Serial1), mb() {}

void ModbusHandler::begin() {
    mySerial.setRxBufferSize(512);
    mySerial.begin(115200, SERIAL_8N1, RX_PIN, TX_PIN);
    mb.begin(&mySerial, DE_RE_PIN);
    mb.master();
}

// ─────────────────────────────────────────────────────────────────────────────
//  writeGroupConfig  — stores raw CSV in RAM, rebuilds arrays
// ─────────────────────────────────────────────────────────────────────────────

void ModbusHandler::writeGroupConfig(int groupIndex, const char* data, size_t len) {
    if (groupIndex < 0 || groupIndex >= MODBUS_GROUP_COUNT) return;
    if (len == 0) return;

    int tagCount = 0;
    if (!_validateChunk(data, len, tagCount)) {
        return;
    }

    // Store raw CSV in RAM (copy into String)
    _groupConfigCSV[groupIndex] = String(data, len);
    _groupTagCount[groupIndex]  = tagCount;

    // Persist to NVS so config survives reboot
    saveRtuGroupConfig(groupIndex, _groupConfigCSV[groupIndex]);

    abortPublish();
    _rebuildIndex(groupIndex);
    _globalIndex = 0;

    if (_retryGrp == groupIndex) {
        _retryPending = false;
        _retryCount   = 0;
    }
}

// ─────────────────────────────────────────────────────────────────────────────
//  resetConfig  — clear everything
// ─────────────────────────────────────────────────────────────────────────────

void ModbusHandler::resetConfig() {
    abortPublish();
    for (int g = 0; g < MODBUS_GROUP_COUNT; g++) {
        _groupConfigCSV[g] = "";
        _groupTagCount[g]  = 0;
        _groupStartIdx[g]  = 0;
        saveRtuGroupConfig(g, "");   // erase from flash
    }
    _totalTags    = 0;
    _globalIndex  = 0;
    _retryPending = false;
    _retryCount   = 0;
    _freeArrays();
    delete[] _pollOrderGrp; _pollOrderGrp = nullptr;
    delete[] _pollOrderLoc; _pollOrderLoc = nullptr;
}

// ─────────────────────────────────────────────────────────────────────────────
//  deleteGroup  — clear one group
// ─────────────────────────────────────────────────────────────────────────────

bool ModbusHandler::deleteGroup(int groupIndex) {
    if (groupIndex < 0 || groupIndex >= MODBUS_GROUP_COUNT) return false;
    abortPublish();

    bool hadConfig = (_groupTagCount[groupIndex] > 0);
    _groupConfigCSV[groupIndex] = "";
    _groupTagCount[groupIndex]  = 0;

    // Remove from NVS
    saveRtuGroupConfig(groupIndex, "");
    _rebuildIndex(groupIndex);
    _globalIndex = 0;

    if (_retryGrp == groupIndex) {
        _retryPending = false;
        _retryCount   = 0;
    }

    return hadConfig;
}

// ─────────────────────────────────────────────────────────────────────────────
//  updateData  — round-robin Modbus queries, 100 ms gate
// ─────────────────────────────────────────────────────────────────────────────

void ModbusHandler::updateData() {
    if (_totalTags == 0)  return;
    if (_queryPending)    return;
    if (!_pollOrderGrp || !_pollOrderLoc) return;

    int    grp;
    size_t loc;
    bool   isRetry;

    if (_retryPending) {
        grp          = _retryGrp;
        loc          = _retryLoc;
        isRetry      = true;
        _retryPending = false;
    } else {
        unsigned long now = millis();
        if (now - _lastQueryTime < 100) return;
        _lastQueryTime = now;

        size_t gIdx = _globalIndex;
        if (gIdx >= (size_t)_totalTags) gIdx = 0;
        grp     = _pollOrderGrp[gIdx];
        loc     = _pollOrderLoc[gIdx];
        isRetry = false;
        _retryCount = 0;
        _retryGrp   = grp;
        _retryLoc   = loc;
    }

    _issueQuery(grp, loc, isRetry);
}

// ─────────────────────────────────────────────────────────────────────────────
//  _issueQuery
// ─────────────────────────────────────────────────────────────────────────────

void ModbusHandler::_issueQuery(int grp, size_t loc, bool isRetry) {
    DeviceConfig dev;
    if (!_parseTagFromRAM(grp, loc, dev)) {
        if (!isRetry) _globalIndex = (_globalIndex + 1) % _totalTags;
        return;
    }

    bool sameSerial = _serialInited &&
        dev.baudRate == _curBaudRate &&
        dev.dataBits == _curDataBits &&
        dev.parity   == _curParity   &&
        dev.stopBits == _curStopBits;

    if (!sameSerial) {
        mySerial.begin(dev.baudRate,
                       _serialConfig(dev.dataBits, dev.parity, dev.stopBits),
                       RX_PIN, TX_PIN);
        mb.begin(&mySerial, DE_RE_PIN);
        while (mySerial.available()) mySerial.read();
        _serialInited = true;
        _curBaudRate  = dev.baudRate;
        _curDataBits  = dev.dataBits;
        _curParity    = dev.parity;
        _curStopBits  = dev.stopBits;
        delay(5);
    }

    totalCounts[grp][loc]++;
    _queryPending = true;
    memset(_rxBuf, 0, sizeof(_rxBuf));
    uint16_t len = (dev.length > 2) ? 2 : dev.length;

    bool queued;
    if (dev.functionCode == 3) {
        queued = mb.readHreg(dev.slaveId, dev.address, _rxBuf, len,
            [this, grp, loc](Modbus::ResultCode rc, uint16_t tid, void*) -> bool {
                onModbusResult(rc, tid, grp, loc);
                return true;
            });
    } else {
        queued = mb.readIreg(dev.slaveId, dev.address, _rxBuf, len,
            [this, grp, loc](Modbus::ResultCode rc, uint16_t tid, void*) -> bool {
                onModbusResult(rc, tid, grp, loc);
                return true;
            });
    }

    if (!queued) {
        _queryPending = false;
        onModbusResult(Modbus::EX_GENERAL_FAILURE, 0, grp, loc);
    }
    (void)isRetry;
}

// ─────────────────────────────────────────────────────────────────────────────
//  onModbusResult
// ─────────────────────────────────────────────────────────────────────────────

void ModbusHandler::onModbusResult(Modbus::ResultCode rc,
                                   uint16_t /*tid*/, int grp, size_t loc) {
    _queryPending = false;

    if (grp < 0 || grp >= MODBUS_GROUP_COUNT) return;
    if ((int)loc >= _groupTagCount[grp])       return;
    if (!successCounts[grp] || !totalCounts[grp] ||
        !tagStatuses[grp]   || !dataArray[grp])  return;

    if (rc == Modbus::EX_SUCCESS) {
        successCounts[grp][loc]++;
        tagStatuses[grp][loc] = true;
        digitalWrite(LED_MODBUS, HIGH);

        _retryPending  = false;
        _retryCount    = 0;
        _lastQueryTime = 0;   // fire next tag immediately

        DeviceConfig dev;
        if (_parseTagFromRAM(grp, loc, dev)) {
            float value = 0.0f;
            if (dev.dataType == MB_TYPE_INT) {
                value = (dev.length == 1)
                    ? (float)(int16_t)_rxBuf[0]
                    : (float)(int32_t)(((uint32_t)_rxBuf[0] << 16) | _rxBuf[1]);
            } else {
                uint32_t raw = ((uint32_t)_rxBuf[0] << 16) | _rxBuf[1];
                memcpy(&value, &raw, sizeof(float));
            }
            dataArray[grp][loc] = value;
        }
        _globalIndex = (_globalIndex + 1) % _totalTags;

    } else {
        tagStatuses[grp][loc] = false;
        digitalWrite(LED_MODBUS, LOW);
        _retryCount++;

        if (_retryCount < MODBUS_MAX_RETRY_ATTEMPTS) {
            _retryPending = true;
            _retryGrp     = grp;
            _retryLoc     = loc;
        } else {
            _retryPending = false;
            _retryCount   = 0;
            _globalIndex  = (_globalIndex + 1) % _totalTags;
        }
    }
}

// ─────────────────────────────────────────────────────────────────────────────
//  abortPublish
// ─────────────────────────────────────────────────────────────────────────────

void ModbusHandler::abortPublish() {
    _publishing    = false;
    _pubPayload    = "";
    _pubTagsInChunk = 0;
}

// ─────────────────────────────────────────────────────────────────────────────
//  _pubAdvanceOneTag  — RAM version: no File, uses _parseTagFromRAM
// ─────────────────────────────────────────────────────────────────────────────

bool ModbusHandler::_pubAdvanceOneTag() {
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
            DeviceConfig dev;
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

// ─────────────────────────────────────────────────────────────────────────────
//  _pubFlushChunk
// ─────────────────────────────────────────────────────────────────────────────

bool ModbusHandler::_pubFlushChunk(PubSubClient& mqttClient) {
    if (_pubTagsInChunk == 0) return true;
    _pubPayload += "}";
    bool ok = mqttClient.publish(DATA_TOPIC, _pubPayload.c_str());
    _pubPayload     = "{";
    _pubTagsInChunk = 0;
    return ok;
}

// LTE path: flush using a plain function pointer (no PubSubClient)
bool ModbusHandler::_pubFlushChunk(void (*publishFn)(const char*, const char*)) {
    if (_pubTagsInChunk == 0) return true;
    _pubPayload += "}";
    publishFn(DATA_TOPIC, _pubPayload.c_str());
    _pubPayload     = "{";
    _pubTagsInChunk = 0;
    return true;   // no failure signal available from a void function pointer
}

// ─────────────────────────────────────────────────────────────────────────────
//  publishData  — non-blocking, one chunk per call
// ─────────────────────────────────────────────────────────────────────────────

void ModbusHandler::publishData(PubSubClient& mqttClient, unsigned long publishInterval) {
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

    if (!_pubFlushChunk(mqttClient)) {
        abortPublish();
    }
}

// LTE path: same flow but uses a function pointer for publish
void ModbusHandler::publishData(void (*publishFn)(const char*, const char*),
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

void ModbusHandler::publishGroupConfig(PubSubClient& mqttClient, int groupIndex) {
    if (groupIndex < 0 || groupIndex >= MODBUS_GROUP_COUNT) return;

    String respTopic = responseDeviceConfigTopic(groupIndex);

    if (_groupConfigCSV[groupIndex].length() == 0) {
        mqttClient.publish(respTopic.c_str(), "No config stored for this group");
        return;
    }

    mqttClient.publish(respTopic.c_str(), _groupConfigCSV[groupIndex].c_str());
}

// LTE path overload: same logic, but uses a plain function pointer for publishing
// so it doesn't depend on PubSubClient (which needs a WiFi/Ethernet socket).
void ModbusHandler::publishGroupConfig(void (*publishFn)(const char*, const char*),
                                        int groupIndex) {
    if (groupIndex < 0 || groupIndex >= MODBUS_GROUP_COUNT) return;

    String respTopic = responseDeviceConfigTopic(groupIndex);

    if (_groupConfigCSV[groupIndex].length() == 0) {
        publishFn(respTopic.c_str(), "No config stored for this group");
        return;
    }

    publishFn(respTopic.c_str(), _groupConfigCSV[groupIndex].c_str());
}

// ─────────────────────────────────────────────────────────────────────────────
//  _formatValue
// ─────────────────────────────────────────────────────────────────────────────

String ModbusHandler::_formatValue(float value, uint8_t dataType) {
    if (dataType == MB_TYPE_INT) return String((long)value);
    return String(value, 3);
}

// ─────────────────────────────────────────────────────────────────────────────
//  _lookupDataType  — scan RAM configs for a tag name
// ─────────────────────────────────────────────────────────────────────────────

bool ModbusHandler::_lookupDataType(const String& tagName, uint8_t& dataTypeOut) {
    for (int g = 0; g < MODBUS_GROUP_COUNT; g++) {
        if (_groupTagCount[g] == 0) continue;
        for (int loc = 0; loc < _groupTagCount[g]; loc++) {
            DeviceConfig dev;
            if (_parseTagFromRAM(g, loc, dev) && dev.tagName == tagName) {
                dataTypeOut = dev.dataType;
                return true;
            }
        }
    }
    return false;
}

// ─────────────────────────────────────────────────────────────────────────────
//  _rebuildIndex
// ─────────────────────────────────────────────────────────────────────────────

void ModbusHandler::_rebuildIndex(int changedGroup) {
    if (changedGroup >= 0) {
        _reallocGroupArrays(changedGroup);
    } else {
        _reallocArrays();
    }

    int running = 0;
    for (int g = 0; g < MODBUS_GROUP_COUNT; g++) {
        _groupStartIdx[g] = running;
        running += _groupTagCount[g];
    }
    _totalTags = running;

    _rebuildPollOrder();
}

// ─────────────────────────────────────────────────────────────────────────────
//  _rebuildPollOrder  — bucket-sort tags by serial config (RAM version)
// ─────────────────────────────────────────────────────────────────────────────

void ModbusHandler::_rebuildPollOrder() {
    delete[] _pollOrderGrp; _pollOrderGrp = nullptr;
    delete[] _pollOrderLoc; _pollOrderLoc = nullptr;
    if (_totalTags == 0) return;

    uint32_t bucketBaud[MODBUS_MAX_SERIAL_BUCKETS];
    uint8_t  bucketDataBits[MODBUS_MAX_SERIAL_BUCKETS];
    uint8_t  bucketParity[MODBUS_MAX_SERIAL_BUCKETS];
    uint8_t  bucketStopBits[MODBUS_MAX_SERIAL_BUCKETS];
    int      bucketCount[MODBUS_MAX_SERIAL_BUCKETS] = {0};
    int      bucketUsed = 0;

    auto bucketFor = [&](uint32_t b, uint8_t d, uint8_t p, uint8_t s) -> int {
        for (int i = 0; i < bucketUsed; i++) {
            if (bucketBaud[i]==b && bucketDataBits[i]==d &&
                bucketParity[i]==p && bucketStopBits[i]==s) return i;
        }
        if (bucketUsed < MODBUS_MAX_SERIAL_BUCKETS) {
            bucketBaud[bucketUsed]     = b;
            bucketDataBits[bucketUsed] = d;
            bucketParity[bucketUsed]   = p;
            bucketStopBits[bucketUsed] = s;
            return bucketUsed++;
        }
        return 0;
    };

    // Pass 1: count
    for (int g = 0; g < MODBUS_GROUP_COUNT; g++) {
        if (_groupTagCount[g] <= 0) continue;
        for (int loc = 0; loc < _groupTagCount[g]; loc++) {
            DeviceConfig dev;
            if (_parseTagFromRAM(g, loc, dev)) {
                bucketCount[bucketFor(dev.baudRate, dev.dataBits, dev.parity, dev.stopBits)]++;
            }
        }
    }

    int bucketOffset[MODBUS_MAX_SERIAL_BUCKETS];
    int running = 0;
    for (int i = 0; i < bucketUsed; i++) {
        bucketOffset[i] = running;
        running += bucketCount[i];
    }

    _pollOrderGrp = new (std::nothrow) uint8_t[_totalTags];
    _pollOrderLoc = new (std::nothrow) uint16_t[_totalTags];
    if (!_pollOrderGrp || !_pollOrderLoc) {
        delete[] _pollOrderGrp; _pollOrderGrp = nullptr;
        delete[] _pollOrderLoc; _pollOrderLoc = nullptr;
        return;
    }

    int cursor[MODBUS_MAX_SERIAL_BUCKETS];
    memcpy(cursor, bucketOffset, sizeof(int) * bucketUsed);

    // Pass 2: place
    for (int g = 0; g < MODBUS_GROUP_COUNT; g++) {
        if (_groupTagCount[g] <= 0) continue;
        for (int loc = 0; loc < _groupTagCount[g]; loc++) {
            DeviceConfig dev;
            if (_parseTagFromRAM(g, loc, dev)) {
                int b = bucketFor(dev.baudRate, dev.dataBits, dev.parity, dev.stopBits);
                int idx = cursor[b]++;
                _pollOrderGrp[idx] = (uint8_t)g;
                _pollOrderLoc[idx] = (uint16_t)loc;
            }
        }
    }
}

// ─────────────────────────────────────────────────────────────────────────────
//  _parseTagFromRAM
//  Parses the Nth (0-based) tag from _groupConfigCSV[groupIndex].
//  Format: field0,field1,...,field7;field0,...  (8 fields per tag, ';'-separated)
// ─────────────────────────────────────────────────────────────────────────────

bool ModbusHandler::_parseTagFromRAM(int groupIndex, size_t tagIndex, DeviceConfig& dst) {
    if (groupIndex < 0 || groupIndex >= MODBUS_GROUP_COUNT) return false;
    const String& csv = _groupConfigCSV[groupIndex];
    if (csv.length() == 0) return false;

    static const size_t MAX_FIELD_LEN = 40;
    char   fieldBuf[MODBUS_FIELDS_PER_TAG][MAX_FIELD_LEN] = {};
    size_t fieldLen[MODBUS_FIELDS_PER_TAG] = {0};

    size_t tagsSeen   = 0;
    size_t fieldsDone = 0;
    size_t curLen     = 0;

    const char* s = csv.c_str();
    size_t      n = csv.length();

    auto commitField = [&]() {
        if (tagsSeen == tagIndex && fieldsDone < MODBUS_FIELDS_PER_TAG) {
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
            if (tagsSeen == tagIndex && fieldsDone == MODBUS_FIELDS_PER_TAG) goto parse_done;
            tagsSeen++;
            fieldsDone = 0;
        } else if (c == '\r') {
            // skip
        } else if (tagsSeen == tagIndex && fieldsDone < MODBUS_FIELDS_PER_TAG) {
            if (curLen < MAX_FIELD_LEN - 1) fieldBuf[fieldsDone][curLen++] = c;
        }
    }
    // No trailing ';'
    if (curLen > 0 || fieldsDone > 0) commitField();
    if (tagsSeen == tagIndex && fieldsDone == MODBUS_FIELDS_PER_TAG) goto parse_done;
    return false;

parse_done:
    for (int i = 0; i < MODBUS_FIELDS_PER_TAG; i++) fieldBuf[i][fieldLen[i]] = '\0';

    dst.tagName      = fieldBuf[0];
    dst.slaveId      = (uint8_t) strtoul(fieldBuf[1], nullptr, 10);
    dst.functionCode = (uint8_t) strtoul(fieldBuf[2], nullptr, 10);
    dst.address      = (uint16_t)strtoul(fieldBuf[3], nullptr, 10);
    dst.dataType     = (fieldBuf[4][0]=='f'||fieldBuf[4][0]=='F') ? MB_TYPE_FLOAT : MB_TYPE_INT;
    dst.length       = (uint16_t)strtoul(fieldBuf[5], nullptr, 10);
    dst.baudRate     = _expandBaudRate(fieldBuf[6], fieldLen[6]);
    _parseSerialConfig(fieldBuf[7], fieldLen[7], dst.dataBits, dst.parity, dst.stopBits);
    return true;
}

// ─────────────────────────────────────────────────────────────────────────────
//  _countTagsInCSV
// ─────────────────────────────────────────────────────────────────────────────

int ModbusHandler::_countTagsInCSV(const String& csv) {
    if (csv.length() == 0) return 0;
    int commas = 0;
    for (size_t i = 0; i < csv.length(); i++) {
        if (csv[i] == ',') commas++;
    }
    return commas / (MODBUS_FIELDS_PER_TAG - 1);
}

// ─────────────────────────────────────────────────────────────────────────────
//  _reallocArrays / _reallocGroupArrays / _freeArrays
// ─────────────────────────────────────────────────────────────────────────────

void ModbusHandler::_freeArrays() {
    for (int g = 0; g < MODBUS_GROUP_COUNT; g++) {
        delete[] dataArray[g];     dataArray[g]     = nullptr;
        delete[] tagStatuses[g];   tagStatuses[g]   = nullptr;
        delete[] successCounts[g]; successCounts[g] = nullptr;
        delete[] totalCounts[g];   totalCounts[g]   = nullptr;
    }
}

void ModbusHandler::_reallocArrays() {
    _freeArrays();
    bool ok = true;
    for (int g = 0; g < MODBUS_GROUP_COUNT && ok; g++) {
        int n = _groupTagCount[g];
        if (n <= 0) continue;
        dataArray[g]     = new (std::nothrow) float[n]();
        tagStatuses[g]   = new (std::nothrow) bool[n]();
        successCounts[g] = new (std::nothrow) uint16_t[n]();
        totalCounts[g]   = new (std::nothrow) uint16_t[n]();
        if (!dataArray[g] || !tagStatuses[g] || !successCounts[g] || !totalCounts[g]) {
            ok = false;
        }
    }
    if (!ok) {
        _freeArrays();
        for (int g = 0; g < MODBUS_GROUP_COUNT; g++) _groupTagCount[g] = 0;
    }
}

void ModbusHandler::_reallocGroupArrays(int g) {
    if (g < 0 || g >= MODBUS_GROUP_COUNT) return;
    delete[] dataArray[g];     dataArray[g]     = nullptr;
    delete[] tagStatuses[g];   tagStatuses[g]   = nullptr;
    delete[] successCounts[g]; successCounts[g] = nullptr;
    delete[] totalCounts[g];   totalCounts[g]   = nullptr;

    int n = _groupTagCount[g];
    if (n <= 0) return;

    dataArray[g]     = new (std::nothrow) float[n]();
    tagStatuses[g]   = new (std::nothrow) bool[n]();
    successCounts[g] = new (std::nothrow) uint16_t[n]();
    totalCounts[g]   = new (std::nothrow) uint16_t[n]();

    if (!dataArray[g] || !tagStatuses[g] || !successCounts[g] || !totalCounts[g]) {
        delete[] dataArray[g];     dataArray[g]     = nullptr;
        delete[] tagStatuses[g];   tagStatuses[g]   = nullptr;
        delete[] successCounts[g]; successCounts[g] = nullptr;
        delete[] totalCounts[g];   totalCounts[g]   = nullptr;
        _groupTagCount[g] = 0;
    }
}

// ─────────────────────────────────────────────────────────────────────────────
//  resetCounters
// ─────────────────────────────────────────────────────────────────────────────

void ModbusHandler::resetCounters() {
    for (int g = 0; g < MODBUS_GROUP_COUNT; g++) {
        if (!successCounts[g] || !totalCounts[g] || _groupTagCount[g] == 0) continue;
        memset(successCounts[g], 0, _groupTagCount[g] * sizeof(uint16_t));
        memset(totalCounts[g],   0, _groupTagCount[g] * sizeof(uint16_t));
    }
}

// ─────────────────────────────────────────────────────────────────────────────
//  _validateChunk
// ─────────────────────────────────────────────────────────────────────────────

bool ModbusHandler::_validateChunk(const char* data, size_t len, int& tagCountOut) {
    tagCountOut = 0;
    if (len == 0) return false;

    const size_t MAX_FIELD_LEN = 40;
    char   fieldBuf[MODBUS_FIELDS_PER_TAG][MAX_FIELD_LEN];
    size_t fieldLen[MODBUS_FIELDS_PER_TAG];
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
        for (int i = 0; i < MODBUS_FIELDS_PER_TAG; i++) fieldBuf[i][fieldLen[i]] = '\0';
        if (fieldLen[0] == 0) return fail(0, "empty");
        if (!_isValidUnsigned(fieldBuf[1], fieldLen[1], 247))   return fail(1, "0-247");
        if (!(fieldLen[2]==1 && (fieldBuf[2][0]=='3'||fieldBuf[2][0]=='4')))
                                                                 return fail(2, "3 or 4");
        if (!_isValidUnsigned(fieldBuf[3], fieldLen[3], 65535)) return fail(3, "0-65535");
        if (!(fieldLen[4]>0 && (fieldBuf[4][0]=='i'||fieldBuf[4][0]=='I'||
                                 fieldBuf[4][0]=='f'||fieldBuf[4][0]=='F')))
                                                                 return fail(4, "i or f");
        if (!(fieldLen[5]==1 && (fieldBuf[5][0]=='1'||fieldBuf[5][0]=='2')))
                                                                 return fail(5, "1 or 2");
        if (!_isValidUnsigned(fieldBuf[6], fieldLen[6], 15) ||
            strtoul(fieldBuf[6], nullptr, 10) == 0)             return fail(6, "1-15");
        if (!_isValidSerialConfig(fieldBuf[7], fieldLen[7]))    return fail(7, "e.g. 8N1");
        return true;
    };

    for (size_t i = 0; i < len; i++) {
        char c = data[i];
        if (c == ',') {
            if (fieldIdx >= MODBUS_FIELDS_PER_TAG) {
                return false;
            }
            fieldLen[fieldIdx++] = curLen;
            curLen = 0;
        } else if (c == ';') {
            // Skip a trailing ';' that follows a completed tag (fieldIdx and curLen both 0)
            if (fieldIdx == 0 && curLen == 0) continue;
            if (fieldIdx != MODBUS_FIELDS_PER_TAG - 1) {
                return false;
            }
            fieldLen[fieldIdx++] = curLen; curLen = 0;
            if (!validateTag()) return false;
            tagNum++; tagCountOut++;
            fieldIdx = 0;
            memset(fieldBuf, 0, sizeof(fieldBuf));
            memset(fieldLen, 0, sizeof(fieldLen));
        } else if (c == '\r' || c == '\n' || c == '\0') {
            // skip
        } else {
            if (fieldIdx < MODBUS_FIELDS_PER_TAG && curLen < MAX_FIELD_LEN - 1)
                fieldBuf[fieldIdx][curLen++] = c;
        }
    }
    // Last tag without trailing ';'.
    // A trailing ';' leaves curLen==0 and fieldIdx==0 — skip that empty fragment.
    if (curLen > 0 || fieldIdx > 0) {
        if (fieldIdx != MODBUS_FIELDS_PER_TAG - 1) {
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
//  Field validators
// ─────────────────────────────────────────────────────────────────────────────

bool ModbusHandler::_isValidUnsigned(const char* f, size_t len, uint32_t maxVal) {
    if (len == 0 || len > 10) return false;
    for (size_t i = 0; i < len; i++) if (!isDigit((unsigned char)f[i])) return false;
    return (uint32_t)strtoul(f, nullptr, 10) <= maxVal;
}

bool ModbusHandler::_isValidSerialConfig(const char* f, size_t len) {
    if (len != 3) return false;
    if (f[0] < '5' || f[0] > '8') return false;
    char p = f[1];
    if (p!='N'&&p!='n'&&p!='E'&&p!='e'&&p!='O'&&p!='o'&&
        p!='M'&&p!='m'&&p!='S'&&p!='s') return false;
    return (f[2] == '1' || f[2] == '2');
}

// ─────────────────────────────────────────────────────────────────────────────
//  _expandBaudRate
// ─────────────────────────────────────────────────────────────────────────────

uint32_t ModbusHandler::_expandBaudRate(const char* f, size_t len) {
    static const uint32_t table[] = {
        0,
        110, 300, 600, 1200, 2400, 4800, 9600,
        14400, 19200, 38400, 57600, 115200,
        230400, 460800, 921600,
    };
    static const size_t TABLE_LEN = sizeof(table) / sizeof(table[0]);
    unsigned long idx = strtoul(f, nullptr, 10);
    if (idx >= 1 && idx < TABLE_LEN) return table[idx];
    return (uint32_t)strtoul(f, nullptr, 10);
}

// ─────────────────────────────────────────────────────────────────────────────
//  _parseSerialConfig
// ─────────────────────────────────────────────────────────────────────────────

void ModbusHandler::_parseSerialConfig(const char* cfg, size_t len,
                                       uint8_t& dataBits, uint8_t& parity, uint8_t& stopBits) {
    dataBits = 8; parity = 0; stopBits = 1;
    if (len < 3) return;
    if (cfg[0] >= '5' && cfg[0] <= '8') dataBits = (uint8_t)(cfg[0] - '0');
    switch (cfg[1]) {
        case 'E': case 'e': parity = 1; break;
        case 'O': case 'o': parity = 2; break;
        case 'M': case 'm': parity = 3; break;
        case 'S': case 's': parity = 4; break;
        default:             parity = 0; break;
    }
    stopBits = (cfg[2] == '2') ? 2 : 1;
}

// ─────────────────────────────────────────────────────────────────────────────
//  _serialConfig  — map to HardwareSerial constant
// ─────────────────────────────────────────────────────────────────────────────

uint32_t ModbusHandler::_serialConfig(uint8_t dataBits, uint8_t parity, uint8_t stopBits) {
    if (stopBits == 1) {
        if (parity==0) { if(dataBits==5)return SERIAL_5N1;if(dataBits==6)return SERIAL_6N1;if(dataBits==7)return SERIAL_7N1;return SERIAL_8N1; }
        if (parity==1) { if(dataBits==5)return SERIAL_5E1;if(dataBits==6)return SERIAL_6E1;if(dataBits==7)return SERIAL_7E1;return SERIAL_8E1; }
        if (parity==2) { if(dataBits==5)return SERIAL_5O1;if(dataBits==6)return SERIAL_6O1;if(dataBits==7)return SERIAL_7O1;return SERIAL_8O1; }
        return SERIAL_8N1;
    }
    if (stopBits == 2) {
        if (parity==0) { if(dataBits==5)return SERIAL_5N2;if(dataBits==6)return SERIAL_6N2;if(dataBits==7)return SERIAL_7N2;return SERIAL_8N2; }
        if (parity==1) { if(dataBits==5)return SERIAL_5E2;if(dataBits==6)return SERIAL_6E2;if(dataBits==7)return SERIAL_7E2;return SERIAL_8E2; }
        if (parity==2) { if(dataBits==5)return SERIAL_5O2;if(dataBits==6)return SERIAL_6O2;if(dataBits==7)return SERIAL_7O2;return SERIAL_8O2; }
        return SERIAL_8N2;
    }
    return SERIAL_8N1;
}
