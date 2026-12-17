#ifndef GPS_LOCATOR_H
#define GPS_LOCATOR_H

#include <Arduino.h>
#include "mqtt_manager.h"

class GpsLocator {
public:
    // Call from mqttCallback() when GPS_TOPIC is received. Always
    // publishes exactly one response to GPS_TOPIC_RES before returning.
    void handleRequest(MQTTManager& mqttManager);
    // LTE path: same but uses a function pointer instead of MQTTManager
    void handleRequest(void (*publishFn)(const char*, const char*));

private:
    // A request answered from cache skips the whole provider chain —
    // protects against someone spamming GPS_TOPIC while still answering
    // every request immediately. The gateway isn't moving between two
    // requests 10 s apart anyway.
    static const unsigned long CACHE_TTL_MS = 10000;
    unsigned long _cacheTime  = 0;
    bool          _cacheValid = false;
    double        _cachedLat = 0, _cachedLng = 0;

    static const uint32_t MIN_SAFE_FREE_HEAP = 6000;

    static const uint32_t MIN_SAFE_FREE_HEAP_HTTPS = 14000;

    bool _resolveLocation(double& lat, double& lng);

    bool _tryProvider(int providerIndex, double& lat, double& lng);

    // Generic body parser covering every provider's response shape:
    //  - separate lat/lon keys, value unquoted (e.g. "lat":12.9716)
    //  - separate lat/lon keys, value quoted  (e.g. "latitude":"12.9716")
    //  - a single combined "lat,lon" string under one key (e.g. ipinfo's
    //    "loc":"12.9716,77.5946")
    // Optional failMarker: if non-null and found in the body, this
    // provider is explicitly reporting failure — treated the same as a
    // parse miss.
    bool _parseGeneric(const String& body, const char* latKey, const char* lonKey,
                        const char* locKey, const char* failMarker,
                        double& lat, double& lng);
    bool _extractNumber(const String& json, const char* key, double& out);
};

#endif
