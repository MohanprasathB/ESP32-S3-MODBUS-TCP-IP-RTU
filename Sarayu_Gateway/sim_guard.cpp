#include "sim_guard.h"
#include <Preferences.h>
#include "config.h"
#include "net_manager.h"
#include "lte_mqtt_manager.h"

enum : uint8_t { EV_REMOVED = 1, EV_INSERTED = 2, EV_CHANGED = 4, EV_TAMPER = 8 };

static Preferences   prefs;
static uint8_t       pending  = 0;      // alerts not yet delivered (kept in flash)
static uint32_t      removals = 0;
static String        iccid;             // last known SIM
static bool          simOut   = false;
static uint8_t       misses   = 0;
static unsigned long lastPoll = 0, badSince = 0;
static unsigned long evAt[4]  = {0, 0, 0, 0};   // millis() of each event this boot

static void raise(uint8_t ev, int slot) {
    pending |= ev;
    evAt[slot] = millis();
    prefs.putUChar("pend", pending);
    Serial.printf("[SIM-GUARD] event 0x%02X\n", ev);
}

void simGuardBegin() {
    prefs.begin("simguard", false);
    pending  = prefs.getUChar("pend", 0);
    removals = prefs.getUInt("count", 0);
    iccid    = prefs.getString("iccid", "");
    if (TAMPER_PIN >= 0) pinMode(TAMPER_PIN, INPUT_PULLUP);
}

static void checkTamper() {
    if (TAMPER_PIN < 0) return;
    static bool wasOpen = false;
    static unsigned long since = 0;
    bool open = digitalRead(TAMPER_PIN) == HIGH;   // LOW = lid closed
    if (!open) { wasOpen = false; since = 0; return; }
    if (!since) since = millis();
    if (!wasOpen && millis() - since >= 50) { wasOpen = true; raise(EV_TAMPER, 3); }
}

// 1 = SIM present, 0 = absent, -1 = no answer (do not judge)
static int readSim() {
#if SIM_DET_LEVEL >= 0
    String s = lteMqttMgr.atQuery("AT+QSIMSTAT?", 1000);
    int p = s.indexOf("+QSIMSTAT:");
    if (p >= 0) {
        int c = s.indexOf(',', p);
        if (c >= 0 && s.substring(c + 1).toInt() == 0) return 0;
    }
#endif
    // Read the ICCID file from the card itself (EF_ICCID)
    String r = lteMqttMgr.atQuery("AT+CRSM=176,12258,0,0,10", 2000);
    if (r.indexOf("+CRSM: 144") >= 0) return 1;
    if (r.indexOf("ERROR") >= 0)      return 0;
    return -1;
}

static String readIccid() {
    String r = lteMqttMgr.atQuery("AT+QCCID", 1000);
    int p = r.indexOf("+QCCID:");
    if (p < 0) return "";
    int nl = r.indexOf('\n', p);
    String v = r.substring(p + 7, nl < 0 ? r.length() : nl);
    v.trim();
    return v;
}

// 1 = registered on the network, 0 = not, -1 = no answer
static int readRegistered() {
    String r = lteMqttMgr.atQuery("AT+CEREG?", 1000);
    int p = r.indexOf("+CEREG:");
    int c = p < 0 ? -1 : r.indexOf(',', p);
    if (c < 0) return -1;
    int s = r.substring(c + 1).toInt();
    return (s == 1 || s == 5) ? 1 : 0;
}

// The modem may not notice a re-inserted card by itself. If the card or the
// network has been missing for a while, reboot the modem (and keep retrying).
static void recover(bool bad, unsigned long afterMs) {
    if (!bad) { badSince = 0; return; }
    if (!badSince) badSince = millis();
    if (millis() - badSince < afterMs) return;
    badSince = 0;
    lteMqttMgr.forceDisconnect();
    netMgr.restartModem();
}

void simGuardUpdate() {
    checkTamper();

    if (millis() - lastPoll < SIM_POLL_MS) return;
    lastPoll = millis();
    if (!netMgr.modemReady() || lteMqttMgr.isBalanceBusy()) return;

#if SIM_DET_LEVEL >= 0
    static bool detSet = false;
    if (!detSet) {   // saved inside the modem; applies after its next restart
        String r = lteMqttMgr.atQuery("AT+QSIMDET=1," + String(SIM_DET_LEVEL), 1000);
        detSet = r.indexOf("OK") >= 0;
    }
#endif

    int st = readSim();
    if (st < 0) return;

    if (st == 0) {
        if (misses < 3) misses++;
        if (misses >= 3 && !simOut && iccid.length()) {
            simOut = true;
            prefs.putUInt("count", ++removals);
            raise(EV_REMOVED, 0);
            lteMqttMgr.forceDisconnect();   // LTE is dead: fail over to WiFi/ETH now
            netMgr.dropLte();
        }
        recover(misses >= 3, 30000UL);
        return;
    }

    misses = 0;
    // Card readable but no network for 60 s: the modem is stuck, reboot it too
    int reg = readRegistered();
    if (reg >= 0) recover(reg == 0, 60000UL);
    String now = readIccid();
    if (!now.length()) return;
    if (simOut) { simOut = false; raise(EV_INSERTED, 1); }
    if (now != iccid) {
        if (iccid.length()) raise(EV_CHANGED, 2);
        iccid = now;
        prefs.putString("iccid", iccid);
    }
}

void simGuardFlush(SimAlertPublish pub) {
    static unsigned long lastTry = 0;
    if (!pending || millis() - lastTry < 3000UL) return;
    lastTry = millis();

    static const char* NAMES[4] = {"SIM_REMOVED", "SIM_INSERTED", "SIM_CHANGED", "TAMPER"};
    for (int i = 0; i < 4; i++) {
        uint8_t bit = 1 << i;
        if (!(pending & bit)) continue;
        long ago = evAt[i] ? (long)((millis() - evAt[i]) / 1000) : -1;  // -1 = before reboot
        String msg = String("{\"event\":\"") + NAMES[i] + "\",\"ago_s\":" + ago +
                     ",\"removals\":" + removals + ",\"iccid\":\"" + iccid + "\"}";
        if (pub(SIM_ALERT_TOPIC, msg.c_str())) {
            pending &= ~bit;
            prefs.putUChar("pend", pending);
        }
        return;   // one per call
    }
}
