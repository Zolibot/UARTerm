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
    static constexpr unsigned long RECONNECT_INTERVAL = 5000;

    char _lastError[64] = "";

    bool sendPacket(const uint8_t* data, size_t len);
    size_t encodeRemainingLength(size_t len, uint8_t* buf);
    bool readBytes(uint8_t* buf, size_t len, unsigned long timeout = 5000);
};

inline void SimpleMqttClient::loop() {
    if (_state == STATE_CONNECTED) {
        if (!_client.connected()) {
            _state = STATE_DISCONNECTED;
            _client.stop();
        }
    }
    if (_state == STATE_DISCONNECTED || _state == STATE_ERROR) {
        unsigned long now = millis();
        if (now - _lastConnectAttempt >= RECONNECT_INTERVAL) {
            _lastConnectAttempt = now;
            connect();
        }
    }
}
