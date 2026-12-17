#ifndef SIM_GUARD_H
#define SIM_GUARD_H
#include <Arduino.h>

// Publishes retained; returns true only if the message was sent.
typedef bool (*SimAlertPublish)(const char* topic, const char* message);

void simGuardBegin();
// Call every loop(). Detects SIM removal / swap and enclosure tamper.
void simGuardUpdate();
// Call while MQTT is connected. Sends any stored alerts.
void simGuardFlush(SimAlertPublish pub);
#endif
