#ifndef LTE_MQTT_MANAGER_H
#define LTE_MQTT_MANAGER_H

/*
 * LteMqttManager
 * ─────────────────────────────────────────────────────────────────────────────
 * MQTT over the EC200U LTE modem using Quectel AT commands directly
 * (AT+QMTOPEN / AT+QMTCONN / AT+QMTPUBEX / AT+QMTSUB).
 *
 * Used ONLY when currentConfig.mode == "lte".  All other modes (WiFi,
 * Ethernet, WiFi+Ethernet, etc.) continue to use the existing MQTTManager
 * (PubSubClient path).
 *
 * Public API mirrors MQTTManager so that Sarayu_Gateway.ino can call the same
 * methods regardless of which path is active:
 *
 *   lteMqttMgr.configure(mqttSettings)
 *   lteMqttMgr.reconnect()   → bool (true = connected)
 *   lteMqttMgr.loop()        → pumps incoming URC data / calls callback
 *   lteMqttMgr.publish(topic, message)
 *   lteMqttMgr.connected()   → bool
 *
 * The class borrows the HardwareSerial* that NetManager already created for
 * the modem (via netMgr.getLteSerial()).  It never creates its own serial.
 *
 * Incoming MQTT messages are delivered through the same callback type used by
 * PubSubClient:  void cb(char* topic, uint8_t* payload, unsigned int length)
 *
 * AT command reference: Quectel EC200U AT Commands Manual v1.2, Chapter 10.
 */

#include <Arduino.h>
#include "config.h"
#include "settings.h"
#include "net_manager.h"   // for netMgr.lteUp() / getLteSerial()

// ─── Forward declaration of the callback type (same as PubSubClient) ─────────
typedef void (*LteMqttCallback)(char* topic, uint8_t* payload, unsigned int length);

// ─── Context index used for all Quectel MQTT AT commands ─────────────────────
#define QMT_CTX  0   // AT+QMTOPEN=0,… / AT+QMTCONN=0,… etc.

class LteMqttManager {
public:
    // ── lifecycle ──────────────────────────────────────────────────────────
    void configure(const MqttSettings& s);
    void setCallback(LteMqttCallback cb);

    // Attempt (re)connection if not already connected.
    // Returns true immediately if already connected.
    // Non-blocking: enforces a RECONNECT_INTERVAL between attempts.
    bool reconnect();

    // Must be called every loop() iteration.
    // Reads URCs from the modem and fires the callback for any
    // +QMTRECV: messages that arrive.
    void loop();

    // Publish a message on a topic (QoS 0, no retain).
    // No-op if not connected.
    void publish(const char* topic, const char* message);

    // Query SIM data balance / plan / validity over the EC200U-CN modem.
    // Non-blocking: starts the query and publishes the result to BALANCE_RESPONSE
    // from loop() (retains pending result if MQTT reconnects mid-query).
    void startBalanceQuery(const char* customUssd = nullptr);
    bool isBalanceBusy() const { return _balState != BAL_IDLE; }
    void resetPlanCounters();

    bool connected() const { return _connected; }

    // Used by SIM guard
    bool publishRetained(const char* topic, const char* message);
    String atQuery(const String& cmd, uint32_t timeoutMs) { return _atWaitOk(cmd, timeoutMs); }
    void forceDisconnect() { _connected = false; _networkOpen = false; }

private:
    // ── state ──────────────────────────────────────────────────────────────
    MqttSettings     _s;
    LteMqttCallback  _cb          = nullptr;
    bool             _connected   = false;
    bool             _networkOpen = false;   // QMTOPEN succeeded
    unsigned long    _lastAttempt = 0;

    static const unsigned long RECONNECT_INTERVAL = 8000UL;

    // ── AT helpers ─────────────────────────────────────────────────────────

    // Return the HardwareSerial* from NetManager (same one used for TinyGSM).
    // Returns nullptr when LTE is not up yet.
    HardwareSerial* _serial() const;

    // Drain stale bytes, send <cmd>\r\n, wait up to timeoutMs for a line
    // containing <expect> (or "ERROR").  Returns the full response.
    String _at(const String& cmd, const String& expect, uint32_t timeoutMs);

    // Variant that sends cmd and waits for expect1 OR expect2.
    // Returns the full response regardless of which matched.
    String _at2(const String& cmd,
                const String& expect1,
                const String& expect2,
                uint32_t timeoutMs);

    // Send cmd and wait for standalone "OK" or "ERROR" line (handles
    // multi-line replies such as AT+CMGR / AT+CMGL / AT+COPS?).
    String _atWaitOk(const String& cmd, uint32_t timeoutMs);

    // Balance / USSD / SMS state machine
    enum BalanceState : uint8_t {
        BAL_IDLE = 0,
        BAL_WAIT_USSD,
        BAL_WAIT_SMS_SEND,
        BAL_WAIT_MISSED_CALL,
        BAL_WAIT_SMS_REPLY,
        BAL_PUBLISH_RESULT
    };
    static const int MAX_BAL_SMS_SLOTS = 24;
    BalanceState  _balState         = BAL_IDLE;
    unsigned long _balStateStart    = 0;
    unsigned long _balLastRxMs      = 0;
    unsigned long _balFirstSmsAt    = 0;
    unsigned long _balLastPollAt    = 0;
    unsigned long _lastDataPollMs   = 0;
    unsigned long _lastDataSaveMs   = 0;
    uint64_t      _lastSavedBytes   = 0;
    bool          _inBalAt          = false;
    bool          _balUseSmsFallback = false;
    bool          _balIsJio         = false;
    bool          _balTriedMissedCall = false;
    const char*   _balUssdSecondary = nullptr;
    const char*   _balSmsNum        = "199";
    const char*   _balSmsCmd        = "BAL";
    String        _balRxBuf;
    String        _balResult;
    String        _balUssdErr;
    int           _balPreUnread[MAX_BAL_SMS_SLOTS] = {};
    int           _balPreCount      = 0;
    int           _balSmsIdx[MAX_BAL_SMS_SLOTS]    = {};
    int           _balSmsCount      = 0;

    String _detectOperator();
    bool   _readModemDataCounter(uint64_t& sentBytes, uint64_t& recvBytes);
    bool   _sampleDataCounter(bool forceSave, uint64_t* sentOut = nullptr, uint64_t* recvOut = nullptr);
    String _buildLocalBalanceText(const String& oper, bool modemOk, uint64_t modemSent, uint64_t modemRecv);
    bool   _prepSmsReceive(String& outErr);
    bool   _startUssdAsync(const char* code, String& outErr);
    bool   _startSmsAsync(const char* number, const char* body, String& outErr);
    bool   _startMissedCallAsync(const char* number, String& outErr);
    void   _finishBalance(const String& result);
    void   _stepBalance();
    void   _captureBalanceLine(const String& line, bool fromLoop);

    // Incoming SMS / OTP forwarding -> SIM_OTP_TOPIC (AC4A88/SIM/OTP)
    static const int MAX_OTP_SMS_SLOTS = 8;
    int           _otpSmsIdx[MAX_OTP_SMS_SLOTS]    = {};
    char          _otpSmsMem[MAX_OTP_SMS_SLOTS][4] = {};
    int           _otpSmsCount   = 0;
    unsigned long _lastOtpPollMs = 0;

    void   _initSmsForwarding();
    void   _stepOtpForwarding();
    void   _publishSmsIndex(int idx, const char* mem);

    // Configure modem MQTT parameters (version, keepalive, PDP context, SSL).
    bool _configureMqttParams();

    // Open the MQTT network connection (AT+QMTOPEN).
    // Waits for the +QMTOPEN: 0,0 URC (up to 120 s per spec).
    bool _openNetwork();

    // Authenticate with the broker (AT+QMTCONN).
    bool _connectBroker();

    // Subscribe to all topics that the firmware needs.
    void _subscribeAll();

    // Subscribe a single topic (QoS 0).
    bool _subscribe(const char* topic);

    // Topics are collected and sent several per AT+QMTSUB command.
    static const int SUB_BATCH = 5;
    String _subQueue[SUB_BATCH];
    int    _subCount = 0;
    void   _flushSubs();
    bool   _sendSub(const String& pairs);

    // ── Incoming-message (URC) queue ────────────────────────────────────────
    // The modem pushes "+QMTRECV:" lines at any time, including while an AT
    // command (e.g. a publish reply) is waiting for its own response. Those
    // lines used to be read and thrown away by the AT helpers, so when several
    // requests arrived back-to-back only the first was answered. Now every AT
    // helper stashes any +QMTRECV it sees; loop() dispatches them afterwards.
    // Sized for "read all groups" bursts: 20 RTU + 20 TCP requests can land
    // while the first reply is still being published. Entries are tiny for
    // Readconfig ("1"), large for Setconfig, so a byte budget guards the heap.
    static const uint8_t URC_QUEUE_SIZE = 48;
    static const size_t  URC_QUEUE_MAX_BYTES = 60000;
    String  _urcQueue[URC_QUEUE_SIZE];
    uint8_t _urcHead  = 0;
    uint8_t _urcCount = 0;
    size_t  _urcBytes = 0;
    String  _lineBuf;                         // partial line carried across reads

    void _pushUrc(const String& line);
    void _stashUrcs(const String& text);      // pull +QMTRECV/+QMTSTAT out of raw text
    void _handleLine(String line);            // one complete line from loop()
    void _drainUrcQueue();                    // dispatch queued messages in order

    // Parse +QMTRECV: and fire the registered callback.
    void _dispatchIncoming(const String& line);

    // Publish helper that sends the two-step QMTPUBEX sequence.
    bool _publishRaw(const char* topic,
                     const uint8_t* data,
                     size_t length,
                     bool retain = false);

    // Close and reset state so a fresh reconnect can start.
    void _closeAll();
};

// ─── Global instance (defined in lte_mqtt_manager.cpp) ───────────────────────
extern LteMqttManager lteMqttMgr;

#endif // LTE_MQTT_MANAGER_H
