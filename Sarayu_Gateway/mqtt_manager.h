#ifndef MQTT_MANAGER_H
#define MQTT_MANAGER_H

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include "config.h"
#include "settings.h"
#include "net_manager.h"

// MQTT over whichever link NetManager selected (WiFi, Ethernet or LTE).
// Broker / security mode / credentials come from the portal's Server tab.
class MQTTManager {
public:
    MQTTManager();
    void configure(const MqttSettings& s);   // call after settings are loaded
    bool reconnect();
    void loop();
    void setCallback(void (*callback)(char*, uint8_t*, unsigned int));
    void publish(const char* topic, const char* message);

    PubSubClient mqtt;

    bool bufferAllocated = false;

private:
    WiFiClient       _plain;
    WiFiClientSecure _secure;
    MqttSettings     _s;
    unsigned long    _lastReconnectAttempt = 0;
    static const unsigned long RECONNECT_INTERVAL = 5000;

    void _applyClient();   // picks the right Client based on active interface
};

#endif
