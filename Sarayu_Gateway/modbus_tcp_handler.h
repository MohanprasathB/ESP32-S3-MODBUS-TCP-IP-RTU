#ifndef MODBUS_TCP_HANDLER_H
#define MODBUS_TCP_HANDLER_H

#include <WiFi.h>
#include <PubSubClient.h>
#include "config.h"

// ─────────────────────────────────────────────────────────────────────────────
//  ModbusTcpHandler — parallel to ModbusHandler but for Modbus TCP/IP.
//
//  Config arrives over MQTT on  <ID>/SetconfigTCP/Gx  (same group pattern as
//  RTU), is validated, then stored as a raw CSV String in _groupConfigCSV[g].
//
//  TCP tag format (8 fields, ';' separated):
//    tagName,ipAddress,port,unitId,functionCode,address,dataType,length
//  Example:
//    T1,192.168.1.10,502,1,4,1024,i,1;T2,192.168.1.10,502,1,4,1034,i,1
//
//  Polling uses raw Modbus TCP protocol over WiFiClient (no extra library).
//  Data is published on  <ID>/TCP/Data  in the same {tag,value;...} format.
// ─────────────────────────────────────────────────────────────────────────────

class ModbusTcpHandler {
public:
    ModbusTcpHandler();
    void begin();

    // Store one group's CSV payload in RAM and rebuild arrays for that group.
    void writeGroupConfig(int groupIndex, const char* data, size_t len);

    // Clear all group configs, free arrays, stop polling/publishing.
    void resetConfig();

    // Clear one group's config and free its arrays.
    bool deleteGroup(int groupIndex);

    bool hasConfig() const { return _totalTags > 0; }
    int  getTagCount() const { return _totalTags; }

    // Poll one tag per call (non-blocking, 100 ms gate).
    void updateData();

    // Publish tag values in chunks (non-blocking, one chunk per call).
    void publishData(PubSubClient& mqttClient, unsigned long publishInterval);
    void publishData(void (*publishFn)(const char*, const char*), unsigned long publishInterval);
    void abortPublish();

    // Mark every tag "no valid reading" so nothing stale is published. Called
    // while polling is not possible (interface down) — the last good values
    // stay in RAM but are never sent until a fresh read succeeds.
    void invalidateAll();

    // Read config back (reply with raw CSV from RAM).
    void publishGroupConfig(PubSubClient& mqttClient, int groupIndex);
    void publishGroupConfig(void (*publishFn)(const char*, const char*), int groupIndex);

    void resetCounters();

    uint16_t* successCounts[MODBUS_GROUP_COUNT] = {};
    uint16_t* totalCounts[MODBUS_GROUP_COUNT]   = {};

private:
    // ── Per-group config (RAM) ────────────────────────────────────────────────
    String _groupConfigCSV[MODBUS_GROUP_COUNT];
    int    _groupTagCount[MODBUS_GROUP_COUNT] = {};
    int    _groupStartIdx[MODBUS_GROUP_COUNT] = {};
    int    _totalTags = 0;

    // ── Per-tag result arrays ─────────────────────────────────────────────────
    float*    dataArray[MODBUS_GROUP_COUNT]   = {};
    bool*     tagStatuses[MODBUS_GROUP_COUNT] = {};

    // ── Query state ───────────────────────────────────────────────────────────
    size_t        _globalIndex   = 0;
    unsigned long _lastQueryTime  = 0;
    uint16_t      _txId           = 0;   // Modbus TCP transaction ID

    // ── TCP connection cache ──────────────────────────────────────────────────
    WiFiClient _tcpClient;
    String     _connectedIp;
    uint16_t   _connectedPort = 0;

    // ── Non-blocking publish state ────────────────────────────────────────────
    bool          _publishing     = false;
    int           _pubGroup       = 0;
    int           _pubLocal       = 0;
    String        _pubPayload;
    int           _pubTagsInChunk = 0;
    unsigned long _lastPublishTime = 0;

    // ── Helpers ───────────────────────────────────────────────────────────────
    bool _parseTagFromRAM(int groupIndex, size_t tagIndex, DeviceConfigTCP& dst);
    int  _countTagsInCSV(const String& csv);
    bool _validateChunk(const char* data, size_t len, int& tagCountOut);
    bool _isValidUnsigned(const char* f, size_t len, uint32_t maxVal);

    bool _queryTag(int grp, size_t loc);
    bool _connectToServer(const String& ip, uint16_t port);

    String _formatValue(float value, uint8_t dataType);
    void   _rebuildIndex(int changedGroup = -1);
    void   _reallocArrays();
    void   _reallocGroupArrays(int g);
    void   _freeArrays();

    bool _pubAdvanceOneTag();
    bool _pubFlushChunk(PubSubClient& mqttClient);
    bool _pubFlushChunk(void (*publishFn)(const char*, const char*));
};

extern ModbusTcpHandler modbusTcpHandler;

#endif // MODBUS_TCP_HANDLER_H
