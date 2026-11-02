#ifndef GPS_LOCATOR_H
#define GPS_LOCATOR_H

#include <Arduino.h>
#include "mqtt_manager.h"

// ─────────────────────────────────────────────────────────────────────────────
//  GpsLocator
//  The Edge485-1000 has no GPS hardware. This resolves an approximate
//  lat/lng from the gateway's own PUBLIC IP address via free IP-geolocation
//  APIs — no API key, no account, on any of them.
//
//  MULTIPLE PROVIDERS, TRIED IN ORDER (see _providers[] in the .cpp):
//  every free IP-geo API has its own outage patterns, its own per-IP rate
//  limit, and (on shared/NAT'd IPs, which most cellular/office WiFi is)
//  its own chance of just not recognizing this device's public IP. One
//  provider failing doesn't mean they all will, so on a failure this walks
//  to the next provider in the list instead of giving up after one. First
//  provider to return a usable lat/lon wins — accuracy differences between
//  them don't matter here, only "did SOMETHING answer".
//
//  Accuracy is city-level at best on any of these — it locates the ISP's
//  routing point for that IP, not the physical device.
//
//  On-demand, request/response — NOT periodic. Send anything (a "1", an
//  empty payload, whatever) to GPS_TOPIC ("8A35D0/GPS") and handleRequest()
//  is invoked from mqttCallback():
//    1. Try provider 0. On any failure (HTTP error, timeout, unparseable
//       body, explicit API failure status) move to provider 1, then 2, etc.
//    2. First provider that yields a parseable lat/lon wins immediately —
//       remaining providers in the list are not tried.
//    3. Publish "latitude,longitude" to GPS_TOPIC_RES ("8A35D0/GPS/res")
//  If every provider in the list fails, publishes "0,0" instead of staying
//  silent, so the requester always gets a reply.
//
//  Providers mix plain HTTP (no TLS overhead at all) and HTTPS (via
//  BearSSL::WiFiClientSecure with setInsecure(), same pattern already used
//  for FOTA in the .ino — no cert store carried on this device). The
//  secure client is heap-allocated per attempt and freed immediately after,
//  so it's never held longer than one HTTPS provider's request.
//
//  Worst case (every provider unreachable) is a genuinely blocking chain —
//  each provider gets its own timeout, summed across the whole list. That
//  is the accepted tradeoff for "at least one will answer"; if this ever
//  needs to be non-blocking, see the state-machine notes elsewhere in this
//  project (publishData()) for the pattern to follow.
// ─────────────────────────────────────────────────────────────────────────────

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

    // Minimum free heap required before attempting ANY provider. HTTPS
    // providers need BearSSL session buffers (several KB) on top of this —
    // that extra margin is checked per-provider in _tryProvider, not here,
    // so a low-heap device still gets a shot at the plain-HTTP providers
    // even if it can't safely attempt the HTTPS ones.
    static const uint32_t MIN_SAFE_FREE_HEAP = 6000;

    // Extra headroom required specifically before attempting an HTTPS
    // provider (BearSSL::WiFiClientSecure's session buffers), same pattern
    // as the FOTA path in the .ino.
    static const uint32_t MIN_SAFE_FREE_HEAP_HTTPS = 14000;

    bool _resolveLocation(double& lat, double& lng);

    // One provider attempt: plain HTTP or HTTPS GET (per useHttps), body
    // handed to the generic parser below with that provider's field
    // layout. Returns false on any HTTP/transport failure OR on a parse
    // failure — either way the caller just moves on to the next provider.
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
