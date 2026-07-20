#include "GPSModule.h"

GPSModule::GPSModule() : _serial(1) {}

void GPSModule::begin() {
    _serial.begin(GPS_BAUD, SERIAL_8N1, GPS_RX_PIN, GPS_TX_PIN);
    memset(&_data, 0, sizeof(_data));
    _rawHead = 0;
    _rawTail = 0;
}

bool GPSModule::feed() {
    bool updated = false;

    while (_serial.available() > 0) {
        char c = _serial.read();

        if (_rawPos < RAW_LINE_MAX - 1) {
            _rawBuf[_rawPos++] = c;
        }

        if (c == '\n') {
            _rawBuf[_rawPos] = '\0';
            int len = _rawPos;
            _rawPos = 0;

            strncpy(_rawRing[_rawHead], _rawBuf, RAW_LINE_MAX - 1);
            _rawRing[_rawHead][RAW_LINE_MAX - 1] = '\0';
            _rawHead = (_rawHead + 1) % RAW_RING;
            if (_rawHead == _rawTail)
                _rawTail = (_rawTail + 1) % RAW_RING;

            len = 0;
        }

        if (_gps.encode(c)) {
            updated = true;
        }
    }

    if (updated) {
        _data.locationValid = _gps.location.isValid();
        _data.lat = _gps.location.lat();
        _data.lng = _gps.location.lng();
        _data.alt = _gps.altitude.meters();
        _data.sats = _gps.satellites.value();
        _data.hdop = _gps.hdop.hdop();
        _data.dateValid = _gps.date.isValid();
        _data.day = _gps.date.day();
        _data.month = _gps.date.month();
        _data.year = _gps.date.year();
        _data.timeValid = _gps.time.isValid();
        _data.hour = _gps.time.hour();
        _data.minute = _gps.time.minute();
        _data.second = _gps.time.second();
        _data.speed = _gps.speed.kmph();
        _data.course = _gps.course.deg();
        _data.age = _gps.location.age();
    }

    return updated;
}

int GPSModule::readRawLine(char* buf, int maxLen) {
    if (_rawTail == _rawHead) return 0;
    int len = strlen(_rawRing[_rawTail]);
    if (len >= maxLen) len = maxLen - 1;
    memcpy(buf, _rawRing[_rawTail], len);
    buf[len] = '\0';
    _rawTail = (_rawTail + 1) % RAW_RING;
    return len;
}
