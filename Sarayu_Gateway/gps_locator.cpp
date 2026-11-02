#include "gps_locator.h"
#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include "net_manager.h"
#include <memory>
#include <string.h>   // strlen
#include "config.h"

// ─────────────────────────────────────────────────────────────────────────────
//  Provider table
//  Each row is one free IP-geolocation API. Tried top to bottom; first one
//  that returns a parseable lat/lon wins. Mixing plain HTTP and HTTPS
//  deliberately keeps at least some providers usable even if BearSSL
//  headroom (MIN_SAFE_FREE_HEAP_HTTPS) isn't available.
//
//  locKey providers pack "lat,lon" into ONE field instead of two separate
//  keys — latKey/lonKey are unused for those rows (pass nullptr).
//  failMarker is an explicit "this request failed" substring some APIs
//  return with HTTP 200 (so httpCode alone can't detect it).
// ─────────────────────────────────────────────────────────────────────────────
struct GeoProvider {
    const char* name;
    const char* url;
    bool        useHttps;
    const char* latKey;     // nullptr if this provider uses locKey instead
    const char* lonKey;
    const char* locKey;     // nullptr unless combined "lat,lon" field
    const char* failMarker; // nullptr if none
};

static const GeoProvider GEO_PROVIDERS[] = {
    // 1. ip-api.com — plain HTTP, no key. fields= keeps the reply tiny.
    { "ip-api.com",
      "http://ip-api.com/json/?fields=status,message,lat,lon",
      false, "\"lat\":", "\"lon\":", nullptr, "\"status\":\"fail\"" },

    // 2. geoplugin.net — plain HTTP, no key. Values are quoted strings.
    { "geoplugin.net",
      "http://www.geoplugin.net/json.gp",
      false, "\"geoplugin_latitude\":", "\"geoplugin_longitude\":", nullptr, nullptr },

    // 3. geojs.io — plain HTTP available (no forced HTTPS). Values quoted.
    { "geojs.io",
      "http://get.geojs.io/v1/ip/geo.json",
      false, "\"latitude\":", "\"longitude\":", nullptr, nullptr },

    // 4. ipwhois.app — HTTPS only. Explicit "success":false on failure.
    { "ipwhois.app",
      "https://ipwhois.app/json/",
      true, "\"latitude\":", "\"longitude\":", nullptr, "\"success\":false" },

    // 5. ipapi.co — HTTPS only. Explicit "error":true on failure.
    { "ipapi.co",
      "https://ipapi.co/json/",
      true, "\"latitude\":", "\"longitude\":", nullptr, "\"error\":true" },

    // 6. freeipapi.com — HTTPS only.
    { "freeipapi.com",
      "https://freeipapi.com/api/json",
      true, "\"latitude\":", "\"longitude\":", nullptr, nullptr },

    // 7. ipinfo.io — HTTPS only. Combined "loc":"lat,lon" field.
    { "ipinfo.io",
      "https://ipinfo.io/json",
      true, nullptr, nullptr, "\"loc\":", nullptr },
};
static const int GEO_PROVIDER_COUNT = sizeof(GEO_PROVIDERS) / sizeof(GEO_PROVIDERS[0]);

// ─────────────────────────────────────────────────────────────────────────────
//  handleRequest
// ─────────────────────────────────────────────────────────────────────────────
void GpsLocator::handleRequest(MQTTManager& mqttManager) {
    unsigned long now = millis();
    double lat, lng;

    if (_cacheValid && (now - _cacheTime) < CACHE_TTL_MS) {
        lat = _cachedLat; lng = _cachedLng;
        Serial.println(F("[GPS] request served from cache"));
    } else {
        if (ESP.getFreeHeap() < MIN_SAFE_FREE_HEAP) {
            Serial.printf("[GPS] request skipped — freeHeap=%u below safety margin (%u)\n",
                          ESP.getFreeHeap(), MIN_SAFE_FREE_HEAP);
            mqttManager.publish(GPS_TOPIC_RES, "0,0");
            return;
        }
        if (!netMgr.isConnected()) {
            Serial.println(F("[GPS] request skipped — no network connection"));
            mqttManager.publish(GPS_TOPIC_RES, "0,0");
            return;
        }
        if (!_resolveLocation(lat, lng)) {
            Serial.println(F("[GPS] all providers failed — replying 0,0"));
            mqttManager.publish(GPS_TOPIC_RES, "0,0");
            return;
        }
        _cachedLat = lat; _cachedLng = lng;
        _cacheTime = now; _cacheValid = true;
    }

    char payload[48];
    snprintf(payload, sizeof(payload), "%.6f,%.6f", lat, lng);
    mqttManager.publish(GPS_TOPIC_RES, payload);
    Serial.printf("[GPS] published to %s: %s\n", GPS_TOPIC_RES, payload);
}

// LTE path: same logic, but uses a function pointer for publishing
void GpsLocator::handleRequest(void (*publishFn)(const char*, const char*)) {
    unsigned long now = millis();
    double lat, lng;

    if (_cacheValid && (now - _cacheTime) < CACHE_TTL_MS) {
        lat = _cachedLat; lng = _cachedLng;
        Serial.println(F("[GPS] request served from cache"));
    } else {
        if (ESP.getFreeHeap() < MIN_SAFE_FREE_HEAP) {
            Serial.printf("[GPS] request skipped — freeHeap=%u below safety margin (%u)\n",
                          ESP.getFreeHeap(), MIN_SAFE_FREE_HEAP);
            publishFn(GPS_TOPIC_RES, "0,0");
            return;
        }
        if (!netMgr.isConnected()) {
            Serial.println(F("[GPS] request skipped — no network connection"));
            publishFn(GPS_TOPIC_RES, "0,0");
            return;
        }
        if (!_resolveLocation(lat, lng)) {
            Serial.println(F("[GPS] all providers failed — replying 0,0"));
            publishFn(GPS_TOPIC_RES, "0,0");
            return;
        }
        _cachedLat = lat; _cachedLng = lng;
        _cacheTime = now; _cacheValid = true;
    }

    char payload[48];
    snprintf(payload, sizeof(payload), "%.6f,%.6f", lat, lng);
    publishFn(GPS_TOPIC_RES, payload);
    Serial.printf("[GPS] published to %s: %s\n", GPS_TOPIC_RES, payload);
}

// ─────────────────────────────────────────────────────────────────────────────
//  _resolveLocation
//  Walks GEO_PROVIDERS[] in order, stopping at the first success.
// ─────────────────────────────────────────────────────────────────────────────
bool GpsLocator::_resolveLocation(double& lat, double& lng) {
    for (int i = 0; i < GEO_PROVIDER_COUNT; i++) {
        // Feed the watchdog between attempts — this loop can legitimately
        // take several seconds per provider if one is slow/unreachable.
        yield();

        if (_tryProvider(i, lat, lng)) {
            Serial.printf("[GPS] resolved via %s: %.6f,%.6f\n",
                          GEO_PROVIDERS[i].name, lat, lng);
            return true;
        }
    }
    return false;
}

// ─────────────────────────────────────────────────────────────────────────────
//  _tryProvider
//  One provider attempt — plain HTTP or HTTPS(insecure) GET, per that
//  provider's useHttps flag.
// ─────────────────────────────────────────────────────────────────────────────
bool GpsLocator::_tryProvider(int providerIndex, double& lat, double& lng) {
    const GeoProvider& p = GEO_PROVIDERS[providerIndex];
    unsigned long start = millis();
    HTTPClient http;
    bool began = false;

    std::unique_ptr<WiFiClientSecure> secureClient;
    WiFiClient plainClient;

    if (p.useHttps) {
        if (ESP.getFreeHeap() < MIN_SAFE_FREE_HEAP_HTTPS) {
            Serial.printf("[GPS] %s skipped — freeHeap=%u below HTTPS margin (%u)\n",
                          p.name, ESP.getFreeHeap(), MIN_SAFE_FREE_HEAP_HTTPS);
            return false;
        }
        secureClient.reset(new WiFiClientSecure());
        secureClient->setInsecure();   // no cert store carried on this device
        began = http.begin(*secureClient, p.url);
    } else {
        began = http.begin(plainClient, p.url);
    }

    if (!began) {
        Serial.printf("[GPS] %s — http.begin() failed\n", p.name);
        return false;
    }
    http.setTimeout(6000);

    int httpCode = http.GET();
    bool ok = false;

    if (httpCode == HTTP_CODE_OK) {
        String response = http.getString();
        ok = _parseGeneric(response, p.latKey, p.lonKey, p.locKey, p.failMarker, lat, lng);
        if (!ok) {
            Serial.printf("[GPS] %s — response not usable: %s\n", p.name, response.c_str());
        }
    } else {
        Serial.printf("[GPS] %s request failed after %lu ms — HTTP code %d (%s)\n",
                      p.name, millis() - start, httpCode, http.errorToString(httpCode).c_str());
    }

    http.end();
    return ok;
}

// ─────────────────────────────────────────────────────────────────────────────
//  _parseGeneric
//  Handles every provider's response shape from one place:
//   - locKey set  -> single "lat,lon" string field, split on the comma
//   - latKey/lonKey set -> two separate fields, quoted or unquoted
// ─────────────────────────────────────────────────────────────────────────────
bool GpsLocator::_parseGeneric(const String& body, const char* latKey, const char* lonKey,
                                const char* locKey, const char* failMarker,
                                double& lat, double& lng) {
    if (failMarker != nullptr && body.indexOf(failMarker) >= 0) {
        return false;
    }

    if (locKey != nullptr) {
        int keyPos = body.indexOf(locKey);
        if (keyPos < 0) return false;
        int start = keyPos + strlen(locKey);
        // Skip an opening quote if present (e.g. "loc":"12.97,77.59").
        if (start < (int)body.length() && body[start] == '"') start++;
        int comma = body.indexOf(',', start);
        if (comma < 0) return false;
        String latStr = body.substring(start, comma);   // e.g. "12.9716"
        int lonStart = comma + 1;
        int lonEnd = lonStart;
        while (lonEnd < (int)body.length() &&
               (isDigit(body[lonEnd]) || body[lonEnd] == '-' || body[lonEnd] == '.')) {
            lonEnd++;
        }
        if (lonEnd == lonStart) return false;
        lat = latStr.toDouble();
        lng = body.substring(lonStart, lonEnd).toDouble();
        return true;
    }

    return _extractNumber(body, latKey, lat) &&
           _extractNumber(body, lonKey, lng);
}

// ─────────────────────────────────────────────────────────────────────────────
//  _extractNumber
//  Reads a numeric value following `key`, tolerating an optional wrapping
//  quote on either side (covers both "lat":12.97 and "latitude":"12.97").
// ─────────────────────────────────────────────────────────────────────────────
bool GpsLocator::_extractNumber(const String& json, const char* key, double& out) {
    int keyPos = json.indexOf(key);
    if (keyPos < 0) return false;
    int start = keyPos + strlen(key);
    if (start < (int)json.length() && json[start] == '"') start++;   // quoted value
    int end = start;
    while (end < (int)json.length() &&
           (isDigit(json[end]) || json[end] == '-' || json[end] == '.')) {
        end++;
    }
    if (end == start) return false;
    out = json.substring(start, end).toDouble();
    return true;
}
