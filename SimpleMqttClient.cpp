#include "SimpleMqttClient.h"

void SimpleMqttClient::begin(const char* host, uint16_t port,
                              const char* user, const char* password,
                              const char* clientId, const char* topic) {
    _host = host;
    _port = port;
    _user = user;
    _password = password;
    _clientId = clientId;
    strncpy(_topic, topic, sizeof(_topic) - 1);
    _state = STATE_DISCONNECTED;
    _published = 0;
    _lastConnectAttempt = 0;
    _lastActivity = 0;
    _lastError[0] = '\0';
}

void SimpleMqttClient::stop() {
    _client.stop();
    _state = STATE_DISCONNECTED;
}

bool SimpleMqttClient::connect() {
    _state = STATE_CONNECTING;

    _client.stop();

    // C2: reduced TCP timeout — with the pump callback active the main
    // loop keeps serving UART/display/keyboard during the wait.
    if (!_client.connect(_host, _port, TCP_CONNECT_TIMEOUT_MS)) {
        snprintf(_lastError, sizeof(_lastError), "TCP fail");
        _state = STATE_ERROR;
        return false;
    }

    size_t idLen = strlen(_clientId);
    size_t userLen = _user ? strlen(_user) : 0;
    size_t passLen = _password ? strlen(_password) : 0;

    uint8_t connectFlags = 0x02;
    if (userLen > 0) connectFlags |= 0x80;
    if (passLen > 0) connectFlags |= 0x40;

    uint16_t keepalive = 60;

    size_t payloadLen = 2 + idLen;
    if (userLen > 0) payloadLen += 2 + userLen;
    if (passLen > 0) payloadLen += 2 + passLen;
    size_t varHeaderLen = 6 + 4;
    size_t totalPayload = varHeaderLen + payloadLen;

    uint8_t remainingBuf[4];
    size_t rlLen = encodeRemainingLength(totalPayload, remainingBuf);

    size_t pktLen = 1 + rlLen + totalPayload;
    uint8_t* pkt = new (std::nothrow) uint8_t[pktLen];
    if (!pkt) {
        snprintf(_lastError, sizeof(_lastError), "OOM");
        _state = STATE_ERROR;
        _client.stop();
        return false;
    }

    size_t pos = 0;
    pkt[pos++] = 0x10;

    memcpy(pkt + pos, remainingBuf, rlLen);
    pos += rlLen;

    pkt[pos++] = 0x00;
    pkt[pos++] = 0x04;
    pkt[pos++] = 'M'; pkt[pos++] = 'Q'; pkt[pos++] = 'T'; pkt[pos++] = 'T';
    pkt[pos++] = 0x04;
    pkt[pos++] = connectFlags;
    pkt[pos++] = keepalive >> 8;
    pkt[pos++] = keepalive & 0xFF;

    pkt[pos++] = idLen >> 8;
    pkt[pos++] = idLen & 0xFF;
    memcpy(pkt + pos, _clientId, idLen);
    pos += idLen;

    if (userLen > 0) {
        pkt[pos++] = userLen >> 8;
        pkt[pos++] = userLen & 0xFF;
        memcpy(pkt + pos, _user, userLen);
        pos += userLen;
    }

    if (passLen > 0) {
        pkt[pos++] = passLen >> 8;
        pkt[pos++] = passLen & 0xFF;
        memcpy(pkt + pos, _password, passLen);
        pos += passLen;
    }

    if (!sendPacket(pkt, pktLen)) {
        delete[] pkt;
        snprintf(_lastError, sizeof(_lastError), "Write CONNECT failed");
        _state = STATE_ERROR;
        _client.stop();
        return false;
    }
    delete[] pkt;

    uint8_t connack[4];
    if (!readBytes(connack, 4)) {
        snprintf(_lastError, sizeof(_lastError), "No CONNACK");
        _state = STATE_ERROR;
        _client.stop();
        return false;
    }

    if (connack[0] != 0x20 || connack[1] != 0x02) {
        snprintf(_lastError, sizeof(_lastError), "Bad CONNACK: %02x %02x", connack[0], connack[1]);
        _state = STATE_ERROR;
        _client.stop();
        return false;
    }

    uint8_t connackByte = connack[3];
    if (connackByte != 0x00) {
        const char* reasons[] = {
            "Accepted", "Unacceptable protocol", "ID rejected",
            "Server unavailable", "Bad user/pass", "Not authorized"
        };
        const char* reason = (connackByte <= 5) ? reasons[connackByte] : "Unknown";
        snprintf(_lastError, sizeof(_lastError), "CONNACK: %s", reason);
        _state = STATE_ERROR;
        _client.stop();
        return false;
    }

    _state = STATE_CONNECTED;
    _lastError[0] = '\0';
    _lastActivity = millis();
    return true;
}

bool SimpleMqttClient::publish(const char* payload) {
    return publish((const uint8_t*)payload, strlen(payload));
}

bool SimpleMqttClient::publish(const uint8_t* data, size_t len) {
    if (_state != STATE_CONNECTED) return false;

    size_t topicLen = strlen(_topic);

    size_t remaining = 2 + topicLen + len;

    uint8_t remainingBuf[4];
    size_t rlLen = encodeRemainingLength(remaining, remainingBuf);

    size_t pktLen = 1 + rlLen + 2 + topicLen + len;
    uint8_t* pkt = new (std::nothrow) uint8_t[pktLen];
    if (!pkt) return false;

    size_t pos = 0;
    pkt[pos++] = 0x30;

    memcpy(pkt + pos, remainingBuf, rlLen);
    pos += rlLen;

    pkt[pos++] = topicLen >> 8;
    pkt[pos++] = topicLen & 0xFF;
    memcpy(pkt + pos, _topic, topicLen);
    pos += topicLen;

    memcpy(pkt + pos, data, len);
    pos += len;

    bool ok = sendPacket(pkt, pktLen);
    delete[] pkt;

    if (ok) {
        _published++;
        _lastPub = millis();
        _lastActivity = millis();
    } else {
        snprintf(_lastError, sizeof(_lastError), "Publish write failed");
        _state = STATE_ERROR;
        _client.stop();
    }

    return ok;
}

// ── Private helpers ─────────────────────────────────────────────────

bool SimpleMqttClient::sendPacket(const uint8_t* data, size_t len) {
    size_t sent = 0;
    // C3: hard timeout — a full TCP send buffer with a silent peer must
    // never spin forever and freeze the whole firmware.
    unsigned long start = millis();
    while (sent < len) {
        if (millis() - start > SEND_TIMEOUT_MS) {
            snprintf(_lastError, sizeof(_lastError), "Send timeout");
            return false;
        }
        int ret = _client.write(data + sent, len - sent);
        if (ret <= 0) {
            if (_client.getWriteError() || !_client.connected()) return false;
            delay(1);
            continue;
        }
        sent += ret;
    }
    return true;
}

size_t SimpleMqttClient::encodeRemainingLength(size_t len, uint8_t* buf) {
    size_t pos = 0;
    do {
        uint8_t byte = len & 0x7F;
        len >>= 7;
        if (len > 0) byte |= 0x80;
        buf[pos++] = byte;
    } while (len > 0);
    return pos;
}

bool SimpleMqttClient::readBytes(uint8_t* buf, size_t len, unsigned long timeout) {
    unsigned long start = millis();
    size_t pos = 0;
    while (pos < len && millis() - start < timeout) {
        if (_client.available()) {
            int b = _client.read();
            if (b < 0) { delay(1); continue; }
            buf[pos++] = (uint8_t)b;
        } else {
            // C2: keep the main loop alive while waiting for CONNACK
            pump();
        }
    }
    return pos == len;
}
