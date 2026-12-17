#include "mqtt_manager.h"

MQTTManager::MQTTManager() {
    bufferAllocated = mqtt.setBufferSize(MQTT_BUFFER_SIZE);
}

// Pick the right Client for the currently active network interface.
// WiFi/Ethernet use the standard lwIP clients. LTE uses TinyGsmClient.
void MQTTManager::_applyClient() {
    const char* active = netMgr.activeName();

#if LTE_AVAILABLE
    if (strcmp(active, "LTE") == 0 && netMgr.getLteClient()) {
        // LTE: use TinyGsmClient (plain TCP, no TLS via AT commands)
        mqtt.setClient(*netMgr.getLteClient());
        return;
    }
#endif

    // WiFi or Ethernet
    if (_s.usesTls()) {
        _secure.setInsecure();   // encrypt only, no cert verification
        mqtt.setClient(_secure);
    } else {
        mqtt.setClient(_plain);
    }
}

void MQTTManager::configure(const MqttSettings& s) {
    _s = s;
    _applyClient();
    mqtt.setServer(_s.host.c_str(), _s.port);
    Serial.printf("[MQTT] broker=%s:%d mode=%s\n", _s.host.c_str(), _s.port, _s.mode.c_str());
}

bool MQTTManager::reconnect() {
    if (mqtt.connected()) return true;

    if (!netMgr.isConnected()) return false;

    unsigned long now = millis();
    if (now - _lastReconnectAttempt < RECONNECT_INTERVAL) return false;
    _lastReconnectAttempt = now;

    // Re-apply the right client for the current active interface
    // (in case the interface changed since last attempt)
    _applyClient();

    String clientId = "esp32s3Client-" + String((uint32_t)(ESP.getEfuseMac() >> 16), HEX);

    bool ok;
    if (_s.usesAuth()) {
        ok = mqtt.connect(clientId.c_str(), _s.username.c_str(), _s.password.c_str(),
                          STATUS_TOPIC, 1, true, "offline", true);
    } else {
        ok = mqtt.connect(clientId.c_str(), NULL, NULL, STATUS_TOPIC, 1, true, "offline", true);
    }

    if (ok) {
        mqtt.publish(STATUS_TOPIC, "online", true);
        Serial.printf("[MQTT] subscribing %d RTU + %d TCP group topics, freeHeap=%u\n",
                      MODBUS_GROUP_COUNT * 3, MODBUS_GROUP_COUNT * 3, (unsigned)ESP.getFreeHeap());

        // RTU group topics
        for (int g = 0; g < MODBUS_GROUP_COUNT; g++) {
            mqtt.subscribe(deviceConfigTopic(g).c_str());
            yield();
        }
        for (int g = 0; g < MODBUS_GROUP_COUNT; g++) {
            mqtt.subscribe(checkDeviceConfigTopic(g).c_str());
            yield();
        }
        for (int g = 0; g < MODBUS_GROUP_COUNT; g++) {
            mqtt.subscribe(deviceConfigDelTopic(g).c_str());
            yield();
        }

        // TCP group topics
        for (int g = 0; g < MODBUS_GROUP_COUNT; g++) {
            mqtt.subscribe(tcpDeviceConfigTopic(g).c_str());
            yield();
        }
        for (int g = 0; g < MODBUS_GROUP_COUNT; g++) {
            mqtt.subscribe(tcpCheckDeviceConfigTopic(g).c_str());
            yield();
        }
        for (int g = 0; g < MODBUS_GROUP_COUNT; g++) {
            mqtt.subscribe(tcpDeviceConfigDelTopic(g).c_str());
            yield();
        }

        mqtt.subscribe(PUBLISH_DELAY);          yield();
        mqtt.subscribe(PUBLISH_DELAY_DETAILS);  yield();
        mqtt.subscribe(LOCATION);               yield();
        mqtt.subscribe(LOCATION_DETAILS);       yield();
        mqtt.subscribe(TEST_TOPIC);             yield();
        mqtt.subscribe(VERSION_TOPIC);          yield();
        mqtt.subscribe(RESET_CONFIG_RTU);       yield();
        mqtt.subscribe(RESET_CONFIG_TCP);       yield();
        mqtt.subscribe(MODBUS_TCP_TOPIC);        yield();
        mqtt.subscribe(MODBUS_TCP_READ_TOPIC);   yield();
        mqtt.subscribe(PHYSTATUS_TOPIC);         yield();
        mqtt.subscribe(USERCHOICE_TOPIC);        yield();
        mqtt.subscribe(PROTOCOL_TOPIC);          yield();
        mqtt.subscribe(GPS_TOPIC);              yield();
        mqtt.subscribe(BALANCE_TOPIC);          yield();
        mqtt.subscribe(PLAN_TOPIC);             yield();
        mqtt.subscribe(TIMESTAMP_TOPIC_RES);    yield();
        mqtt.subscribe(FOTA_TOPIC);             yield();

        Serial.printf("[MQTT] connected + subscribed via %s, clientId=%s, buffer=%u bytes, freeHeap=%u\n",
                      netMgr.activeName(), clientId.c_str(),
                      (unsigned)mqtt.getBufferSize(), (unsigned)ESP.getFreeHeap());
        return true;
    }

    Serial.printf("[MQTT] connect failed, state=%d, freeHeap=%u\n",
                  mqtt.state(), (unsigned)ESP.getFreeHeap());
    return false;
}

void MQTTManager::loop() {
    mqtt.loop();
}

void MQTTManager::setCallback(void (*callback)(char*, uint8_t*, unsigned int)) {
    mqtt.setCallback(callback);
}

void MQTTManager::publish(const char* topic, const char* message) {
    if (mqtt.connected()) {
        mqtt.publish(topic, message);
    }
}
