#ifndef MODBUS_HANDLER_H
#define MODBUS_HANDLER_H

#include <HardwareSerial.h>
#include <ModbusRTU.h>
#include <PubSubClient.h>
#include "config.h"

// ─────────────────────────────────────────────────────────────────────────────
//  RAM-ONLY storage. No LittleFS. Config arrives over MQTT (Setconfig/Gx),
//  is validated, then stored as a raw CSV String in _groupConfigCSV[g].
//  _parseTagFromRAM() scans that string on every query — same logic as the
//  old _parseTagFromFile() but reading from RAM instead of flash.
// ─────────────────────────────────────────────────────────────────────────────

class ModbusHandler {
public:
    ModbusHandler();
    void begin();

    // Store one group's CSV payload in RAM and rebuild arrays for that group.
    void writeGroupConfig(int groupIndex, const char* data, size_t len);

    // Clear all group configs, free arrays, stop polling/publishing.
    void resetConfig();

    // Clear one group's config and free its arrays.
    bool deleteGroup(int groupIndex);

    bool hasConfig() const { return _totalTags > 0; }
    int  getTagCount() const { return _totalTags; }

    void updateData();
    void processModbusTasks() { mb.task(); }
    void publishData(PubSubClient& mqttClient, unsigned long publishInterval);
    // LTE path overload — uses a function pointer instead of PubSubClient
    void publishData(void (*publishFn)(const char*, const char*), unsigned long publishInterval);
    void abortPublish();
    void publishGroupConfig(PubSubClient& mqttClient, int groupIndex);
    // LTE path: same logic but calls a plain publish function pointer instead of PubSubClient
    void publishGroupConfig(void (*publishFn)(const char*, const char*), int groupIndex);

    void onModbusResult(Modbus::ResultCode rc, uint16_t tid, int grp, size_t loc);

    uint16_t* successCounts[MODBUS_GROUP_COUNT] = {};
    uint16_t* totalCounts[MODBUS_GROUP_COUNT]   = {};

    void resetCounters();

private:
    HardwareSerial& mySerial;
    ModbusRTU       mb;

    // ── Per-group config (RAM) ────────────────────────────────────────────────
    String _groupConfigCSV[MODBUS_GROUP_COUNT];   // raw CSV from MQTT payload
    int    _groupTagCount[MODBUS_GROUP_COUNT] = {};
    int    _groupStartIdx[MODBUS_GROUP_COUNT] = {};
    int    _totalTags = 0;

    // ── Per-tag result arrays (one allocation per group) ─────────────────────
    float*    dataArray[MODBUS_GROUP_COUNT]   = {};
    bool*     tagStatuses[MODBUS_GROUP_COUNT] = {};

    // ── Modbus query state ───────────────────────────────────────────────────
    size_t        _globalIndex   = 0;
    unsigned long _lastQueryTime = 0;
    bool          _queryPending  = false;
    uint16_t      _rxBuf[2]      = {0, 0};

    // ── Retry state ──────────────────────────────────────────────────────────
    bool    _retryPending = false;
    uint8_t _retryCount   = 0;
    int     _retryGrp     = 0;
    size_t  _retryLoc     = 0;

    void _issueQuery(int grp, size_t loc, bool isRetry);

    // ── Baud-sorted poll order ────────────────────────────────────────────────
    uint8_t*  _pollOrderGrp = nullptr;
    uint16_t* _pollOrderLoc = nullptr;
    void _rebuildPollOrder();

    // ── Serial switch cache ───────────────────────────────────────────────────
    bool     _serialInited = false;
    uint32_t _curBaudRate  = 0;
    uint8_t  _curDataBits  = 0;
    uint8_t  _curParity    = 0;
    uint8_t  _curStopBits  = 0;

    // ── Non-blocking publish state ────────────────────────────────────────────
    bool          _publishing     = false;
    int           _pubGroup       = 0;
    int           _pubLocal       = 0;
    String        _pubPayload;
    int           _pubTagsInChunk = 0;
    unsigned long _lastPublishTime = 0;

    bool _pubAdvanceOneTag();
    bool _pubFlushChunk(PubSubClient& mqttClient);
    // LTE path overload — calls a function pointer instead of PubSubClient
    bool _pubFlushChunk(void (*publishFn)(const char*, const char*));

    // ── Helpers ───────────────────────────────────────────────────────────────
    // Parse the Nth tag (0-based) from _groupConfigCSV[groupIndex].
    bool _parseTagFromRAM(int groupIndex, size_t localIndex, DeviceConfig& dst);

    // Count complete 8-field tags in a CSV string.
    int  _countTagsInCSV(const String& csv);

    // Lookup dataType for a tag by name across all groups.
    bool _lookupDataType(const String& tagName, uint8_t& dataTypeOut);

    String   _formatValue(float value, uint8_t dataType);
    void     _rebuildIndex(int changedGroup = -1);
    void     _reallocArrays();
    void     _reallocGroupArrays(int g);
    void     _freeArrays();

    bool     _validateChunk(const char* data, size_t len, int& tagCountOut);
    bool     _isValidUnsigned(const char* f, size_t len, uint32_t maxVal);
    bool     _isValidSerialConfig(const char* f, size_t len);
    uint32_t _expandBaudRate(const char* f, size_t len);

    void     _parseSerialConfig(const char* cfg, size_t len,
                                uint8_t& dataBits, uint8_t& parity, uint8_t& stopBits);
    uint32_t _serialConfig(uint8_t dataBits, uint8_t parity, uint8_t stopBits);
};

#endif
