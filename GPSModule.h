#pragma once

#include <Arduino.h>
#include <HardwareSerial.h>
#include <TinyGPSPlus.h>

struct GPSData {
    bool locationValid = false;
    double lat = 0.0;
    double lng = 0.0;
    double alt = 0.0;
    uint32_t sats = 0;
    double hdop = 99.9;
    bool dateValid = false;
    uint8_t day = 0, month = 0;
    uint16_t year = 0;
    bool timeValid = false;
    uint8_t hour = 0, minute = 0, second = 0;
    double speed = 0.0;
    double course = 0.0;
    double age = 0.0;
};

class GPSModule {
public:
    GPSModule();
    void begin();
    bool feed();
    const GPSData& data() const { return _data; }

    int readRawLine(char* buf, int maxLen);
    HardwareSerial& getSerial() { return _serial; }

private:
    static constexpr int GPS_RX_PIN = 15;
    static constexpr int GPS_TX_PIN = 13;
    static constexpr int GPS_BAUD = 115200;

    static constexpr int RAW_LINE_MAX = 128;
    static constexpr int RAW_RING = 6;

    TinyGPSPlus _gps;
    HardwareSerial _serial;
    GPSData _data;

    char _rawBuf[RAW_LINE_MAX];
    int _rawPos = 0;
    char _rawRing[RAW_RING][RAW_LINE_MAX];
    int _rawHead = 0;
    int _rawTail = 0;
};
