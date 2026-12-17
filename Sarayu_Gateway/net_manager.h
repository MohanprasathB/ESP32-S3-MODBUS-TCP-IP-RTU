#ifndef NET_MANAGER_H
#define NET_MANAGER_H
// ─────────────────────────────────────────────────────────────────────────────
//  NetManager — WiFi + W5500 Ethernet + EC200U LTE (TinyGSM), selected in AP.
//
//  Needs Arduino-ESP32 core 3.x for the W5500 ETH driver.
//  Needs the TinyGSM library (by Volodymyr Shymanskyy) for LTE.
//    Library Manager → search "TinyGSM" → Install.
//
//  Behaviour:
//    mode      : wifi | ethernet | lte | both | wifi_lte | ethernet_lte | all
//    priority  : determines which interface is tried first within the combo
//    timeout   : connection attempt timeout (default 20 seconds)
//
//  Connection Strategy (sequential, NOT simultaneous):
//    - Only ONE interface is active at a time.  When trying interface A, all
//      other interfaces are explicitly stopped/disconnected.
//    - Single mode: Retries that interface every 20s.
//    - Multi mode: Tries interfaces sequentially based on priority, cycling.
//    - After power-on reset, follows the same priority-based strategy.
//    - Once connected, the active data link is kept until it is lost; an
//      interface that comes up later (e.g. Ethernet held for Modbus TCP) does
//      not take over. The priority order is re-applied at power-on and after
//      the active link drops.
// ─────────────────────────────────────────────────────────────────────────────
#include <WiFi.h>
#include <ETH.h>
#include <SPI.h>
#include "config.h"
#include "settings.h"

#if ENABLE_LTE
  #define TINY_GSM_MODEM_BG96        // Quectel BG96 AT command set (EC200U compatible)
  #include <TinyGsmClient.h>
  #define LTE_AVAILABLE 1
#else
  #define LTE_AVAILABLE 0
#endif

#if !defined(ESP_ARDUINO_VERSION_MAJOR) || (ESP_ARDUINO_VERSION_MAJOR < 3)
#error "Sarayu Gateway needs the Arduino-ESP32 core 3.x (Boards Manager -> esp32 by Espressif, 3.0.0 or newer)."
#endif

// Maximum interfaces in the rotation (wifi, ethernet, lte)
#define MAX_INTERFACES 3

class NetManager {
public:
    void begin();            // start the interfaces chosen in currentConfig
    void update();           // call every loop() in normal (non-AP) mode
    void reconnectWifi();    // re-join WiFi with the stored credentials (MQTT <ID>/Wifi topic)

    // Bring up a specific interface independently of the main mode
    // (used when main mode is LTE but Modbus TCP needs ETH or WiFi).
    // Both calls are non-blocking — they start the connection attempt;
    // wifiUp() / ethUp() will return true once the link is established.
    void ensureWifi();
    void ensureEth();

    // Tell the connection engine which LAN interface Modbus TCP needs kept up
    // (independent of which interface carries the cloud MQTT link). While held,
    // the sequential WiFi -> Ethernet -> LTE rotation will not shut it down.
    void holdSecondary(bool eth, bool wifi) { _holdEth = eth; _holdWifi = wifi; }

    // Pause periodic AT+QIACT? health polling while LteMqttManager owns the
    // modem UART for a multi-step USSD/SMS balance exchange.
    void setLteBusy(bool busy) { _lteBusy = busy; }

    bool wifiUp() const;
    bool ethUp()  const;
    bool lteUp()  const;

    bool modemReady() const;   // modem UART is up and answering
    void dropLte();            // mark LTE lost at once (SIM removed)
    void restartModem();       // full modem reboot so it re-reads the SIM

    // Physical-link status that ignores the _useXxx mode flags — used for the
    // secondary Modbus-TCP interface when the main data mode is LTE.
    bool ethLinkUp()  const;
    bool wifiLinkUp() const;
    bool isConnected() const { return wifiUp() || ethUp() || lteUp(); }
    const char* activeName() const { return _active; }
    IPAddress activeIP() const;

#if LTE_AVAILABLE
    // Returns the TinyGSM client for MQTT use (or nullptr if LTE not started)
    TinyGsmClient*  getLteClient() { return _lteClient; }
    // Returns the raw HardwareSerial used to talk to the modem.
    // LteMqttManager uses this to send AT commands directly.
    HardwareSerial* getLteSerial() { return _lteSerial; }
#endif

private:
    bool _useWifi = false;
    bool _useEth  = false;
    bool _useLte  = false;
    bool _ethStarted = false;
    bool _holdEth  = false;          // keep ETH up for Modbus TCP (see holdSecondary)
    bool _holdWifi = false;          // keep WiFi up for Modbus TCP
    bool _lteBusy  = false;          // pause health checks during USSD/SMS query
    unsigned long _ethStartMs = 0;   // when ETH.begin() last ran
    unsigned long _lastWifiTry = 0;
    unsigned long _lastEthTry = 0;
    unsigned long _lastLteTry = 0;
    unsigned long _lastSelect  = 0;
    unsigned long _connectStartTime = 0;
    const char*   _active = "none";
    const char*   _tryingInterface = "none";

    // LTE state (TinyGSM)
#if LTE_AVAILABLE
    HardwareSerial*  _lteSerial = nullptr;
    TinyGsm*         _lteModem  = nullptr;
    TinyGsmClient*   _lteClient = nullptr;
    bool             _lteGprsConnected = false;
    bool             _lteModemInited   = false;
    unsigned long    _modemRebootAt    = 0;

    // Non-blocking bring-up state machine (stepped from update())
    enum LteState : uint8_t { LTE_ST_IDLE, LTE_ST_PROBE, LTE_ST_BOOT_WAIT, LTE_ST_INIT,
                              LTE_ST_REG, LTE_ST_DATA, LTE_ST_FAILED };
    LteState      _lteState       = LTE_ST_IDLE;
    unsigned long _lteStateStart  = 0;
    unsigned long _lteNextAction  = 0;
    unsigned long _lteWaitMs      = 0;
    unsigned long _lteLastCheck   = 0;
    uint8_t       _lteInitTries   = 0;
    uint8_t       _lteDataTries   = 0;
    uint8_t       _lteRecoveries  = 0;   // 0 none, 1 PWRKEY done, 2 RST done (cleared once data is up)
    uint8_t       _lteBaudIdx     = 0;   // index into LTE_BAUD_TABLE (tried during AT probe escalation)
    uint8_t       _lteHealthFails = 0;
    int           _lastCeregStat  = -2;

    void _lteSetState(LteState s);
    void _lteStep();
    int  _lteQueryCereg();               // -1 = no usable reply, else <stat> (1/5 = registered)
#endif

    // Interface order for the current mode+priority
    const char* _ifaceOrder[MAX_INTERFACES];
    int  _ifaceCount = 0;
    int  _ifaceCurrentIdx = 0;

    void _startWifi();
    void _startEth();
    void _startLte();
    void _stopWifi();
    void _stopEth();
    void _stopLte();
    void _releaseEth()  { if (!_holdEth)  _stopEth(); }    // honours holdSecondary()
    void _releaseWifi() { if (!_holdWifi) _stopWifi(); }
    void _selectDefault();
    void _buildInterfaceOrder();
    void _tryNextInterface();
    bool _isInterfaceConnected(const char* iface) const;
};

extern NetManager netMgr;

#endif
