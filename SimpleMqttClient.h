#pragma once
#include <Arduino.h>
#include <WiFi.h>

class SimpleMqttClient {
public:
    enum State : uint8_t {
        STATE_DISCONNECTED,
        STATE_CONNECTING,
        STATE_CONNECTED,
        STATE_ERROR
    };

    void begin(const char* host, uint16_t port,
                const char* user, const char* password,
                const char* clientId, const char* topic);
    void stop();
    bool connect();
    bool publish(const char* payload);
    bool publish(const uint8_t* data, size_t len);
    void loop();
    bool isConnected() const { return _state == STATE_CONNECTED; }
    State getState() const { return _state; }
    const char* getLastError() const { return _lastError; }
    unsigned long getPublished() const { return _published; }

    // C2: callback invoked while connect()/readBytes() are waiting, so the
    // main loop (UART pump, display, keyboard) keeps running during the
    // (now short) connection attempts.
    void setPumpCallback(void (*cb)()) { _pumpCb = cb; }

private:
    WiFiClient _client;
    State _state = STATE_DISCONNECTED;

    const char* _host = nullptr;
    uint16_t _port = 1883;
    const char* _user = nullptr;
    const char* _password = nullptr;
    const char* _clientId = nullptr;
    char _topic[64] = "";

    unsigned long _lastPub = 0;
    unsigned long _published = 0;
    unsigned long _lastConnectAttempt = 0;
    unsigned long _lastActivity = 0;   // last publish / successful connect
    void (*_pumpCb)() = nullptr;

    static constexpr unsigned long RECONNECT_INTERVAL = 5000;
    static constexpr unsigned long TCP_CONNECT_TIMEOUT_MS = 3000;
    static constexpr unsigned long CONNACK_TIMEOUT_MS = 2000;
    static constexpr unsigned long KEEPALIVE_S = 60;
    static constexpr unsigned long PING_INTERVAL_MS = 30000;  // keepalive/2
    static constexpr unsigned long SEND_TIMEOUT_MS = 5000;    // C3

    char _lastError[64] = "";

    bool sendPacket(const uint8_t* data, size_t len);
    size_t encodeRemainingLength(size_t len, uint8_t* buf);
    bool readBytes(uint8_t* buf, size_t len, unsigned long timeout = CONNACK_TIMEOUT_MS);
    void pump() { if (_pumpCb) _pumpCb(); else delay(1); }
};

inline void SimpleMqttClient::loop() {
    if (_state == STATE_CONNECTED) {
        if (!_client.connected()) {
            _state = STATE_DISCONNECTED;
            _client.stop();
        } else {
            // M2: drain incoming bytes (e.g. PINGRESP) so the TCP receive
            // buffer never fills up. Bounded to avoid long stalls.
            for (int i = 0; i < 32 && _client.available(); i++) {
                _client.read();
            }
            // H1: MQTT keepalive — send PINGREQ when idle
            if (millis() - _lastActivity > PING_INTERVAL_MS) {
                static const uint8_t pingReq[2] = { 0xC0, 0x00 };
                if (_client.write(pingReq, 2) == 2) {
                    _lastActivity = millis();
                }
            }
        }
    }
    if (_state == STATE_DISCONNECTED || _state == STATE_ERROR) {
        // C2: do not burn time on TCP/DNS timeouts while Wi-Fi is down —
        // reconnectWifi() handles the radio, we wait for a link.
        if (WiFi.status() != WL_CONNECTED) return;
        unsigned long now = millis();
        if (now - _lastConnectAttempt >= RECONNECT_INTERVAL) {
            _lastConnectAttempt = now;
            connect();
        }
    }
}