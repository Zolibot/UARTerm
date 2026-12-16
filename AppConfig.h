#pragma once
#include <Arduino.h>

// App-wide configuration constants (S6: no magic numbers).
namespace AppConst {
    constexpr uint16_t TCP_PORT_DEFAULT = 8888;
    constexpr uint16_t GPS_TCP_PORT = 10111;
    constexpr unsigned long WIFI_RECONNECT_INTERVAL_MS = 10000;
    constexpr size_t BOTTOM_INFO_LEN = 42;
}

struct AppSettings {
    unsigned long baud = 0;
    int rxPin = -1;
    int txPin = -1;
    char apSsid[32] = "Cardputer_UART";
    char apPassword[64] = "";
    char staSsid[32] = "";
    char staPassword[64] = "";
    uint16_t tcpPort = 8888;
    bool sdLogging = false;
    char sourceId[16] = "m5-001";
};
