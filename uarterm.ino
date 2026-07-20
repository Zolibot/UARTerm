#include <M5Cardputer.h>
#include "UartScanner.h"
#include "DisplayManager.h"
#include "BootMenu.h"
#include "NetManager.h"
#include "SettingsManager.h"
#include "SDLogger.h"
#include "KnownNetworks.h"
#include "AppConfig.h"
#include "SimpleMqttClient.h"
#include "GPSModule.h"
#include "MQTTSecrets.h"

// ── MQTT configuration ───────────────────────────────────────────
// Credentials live in MQTTSecrets.h (private, gitignored).
// See MQTTSecrets.h.example for the template.

static const char* MQTT_HOST = MQTT_HOST_VALUE;
static const uint16_t MQTT_PORT = MQTT_PORT_VALUE;
static const char* MQTT_USER = MQTT_USER_VALUE;
static const char* MQTT_PASS = MQTT_PASS_VALUE;
static const char* MQTT_CLIENT_ID = "cardputer-uart";

// ── File send configuration ──────────────────────────────────────
static const char* SEND_FILE_PATH = "/uarterm/001_mode3.log";
static const unsigned long SEND_LINE_DELAY_MS = 100;

enum AppMode : uint8_t {
    APP_BOOT,
    APP_SCANNER,
    APP_AP,
    APP_STA,
    APP_UART_MQTT,
    APP_FILE_MQTT,
    APP_GPS
};

UartScanner scanner(PIN_G1, PIN_G2);
DisplayManager display;
BootMenu bootMenu;
NetManager network;
SettingsManager settingsMan;
SDLogger sdLogger;
KnownNetworks knownNetworks;
AppSettings appSettings;
SimpleMqttClient mqtt;
GPSModule gps;

AppMode _appMode = APP_BOOT;
bool _sdLogActive = false;
unsigned long _lastRender = 0;

// File send state
File _sendFile;
unsigned long _lastSendTime = 0;
unsigned long _totalSent = 0;
unsigned long _totalLines = 0;
char _sendLineBuf[256];
int _sendLinePos = 0;

void pumpUart();
void flushMqttBuffer();
void reconnectWifi();
void startMode(AppMode mode);
void stopMode();
void takeScreenshot();
void connectMqttWiFi();
void gpsLoop();
void pumpGps();

// ── AIVDO filter ───────────────────────────────────────────
static bool _aivdoFilter = false;
static char _uartLineBuf[256];
static int _uartLinePos = 0;

// ── MQTT/connection buffer & recovery ──────────────────────
static const size_t MQTT_BUF_SIZE = 8192;
static uint8_t _mqttBuffer[MQTT_BUF_SIZE];
static size_t _mqttBufHead = 0;
static size_t _mqttBufTail = 0;
static unsigned long _lastWiFiReconnect = 0;
static unsigned long _mqttRecoveryDisplayed = 0;

// ── Keyboard per-mode ─────────────────────────────────────────────

bool handleUartKeyboard() {
    M5Cardputer.update();
    if (!M5Cardputer.Keyboard.isChange()) return false;
    if (!M5Cardputer.Keyboard.isPressed()) return false;

    auto state = M5Cardputer.Keyboard.keysState();

    if (state.del) return true;

    for (auto c : state.word) {
        if (c == 'p' || c == 'P') { takeScreenshot(); continue; }
        if (c == ';') {
            scanner.baudUp();
            char msg[24];
            snprintf(msg, sizeof(msg), "Manual %lu baud", scanner.getConfig().baudRate);
            display.showMessage(msg);
        }
        if (c == '.') {
            scanner.baudDown();
            char msg[24];
            snprintf(msg, sizeof(msg), "Manual %lu baud", scanner.getConfig().baudRate);
            display.showMessage(msg);
        }
        if (c == '/') {
            scanner.swapPins();
            display.showMessage("Pins swapped");
        }
        if (c == 'r' || c == 'R') {
            if (scanner.isManualOverride()) {
                scanner.clearManualOverride();
                display.showMessage("Auto mode restored");
            } else {
                scanner.reset();
                display.showMessage("Rescanning...");
            }
        }
        if (c == 'h' || c == 'H') {
            display.toggleHexMode();
            display.showMessage(display.getHexMode() ? "HEX mode" : "TEXT mode");
        }
        if (c == 'c' || c == 'C') {
            display.showMessage("Cleared");
        }
        if (c == 's' || c == 'S') {
            if (_sdLogActive) {
                sdLogger.end();
                _sdLogActive = false;
                display.showMessage("SD log OFF");
            } else {
                int modeNum = (_appMode == APP_AP) ? 2 : (_appMode == APP_STA) ? 3 : 1;
                _sdLogActive = sdLogger.begin(modeNum);
                if (_sdLogActive) {
                    char msg[32];
                    snprintf(msg, sizeof(msg), "SD log ON: %s", sdLogger.getFileName());
                    display.showMessage(msg);
                    display.setSDLogFile(sdLogger.getFileName());
                } else {
                    display.showMessage("SD log FAILED!");
                }
            }
            display.setSDLogging(_sdLogActive);
        }
        if (c == 'a' || c == 'A') {
            if (_appMode == APP_UART_MQTT || _appMode == APP_FILE_MQTT) {
                _aivdoFilter = !_aivdoFilter;
                _uartLinePos = 0;
                display.showMessage(_aivdoFilter ? "AIVDO filter ON" : "Filter OFF");
            }
        }
    }
    return false;
}

// ── MQTT buffer flush ────────────────────────────────────

void flushMqttBuffer() {
    if (!mqtt.isConnected()) return;
    if (_mqttBufHead == _mqttBufTail) return;

    size_t avail = (_mqttBufHead >= _mqttBufTail)
        ? _mqttBufHead - _mqttBufTail
        : MQTT_BUF_SIZE - _mqttBufTail + _mqttBufHead;

    uint8_t chunk[256];
    while (avail > 0 && mqtt.isConnected()) {
        size_t take = (avail > 255) ? 255 : avail;
        for (size_t i = 0; i < take; i++) {
            chunk[i] = _mqttBuffer[_mqttBufTail];
            _mqttBufTail = (_mqttBufTail + 1) % MQTT_BUF_SIZE;
        }
        mqtt.publish(chunk, take);
        avail -= take;
    }

    if (_mqttRecoveryDisplayed == 0 || millis() - _mqttRecoveryDisplayed > 5000) {
        char msg[40];
        snprintf(msg, sizeof(msg), "MQTT back! Flushed buffer");
        display.showMessage(msg);
        _mqttRecoveryDisplayed = millis();
    }
}

// ── UART pump shared by all modes ────────────────────────────────

void pumpUart() {
    if (!scanner.isConnected()) return;

    auto& uart = scanner.getSerial();
    uint8_t buf[256];
    int cnt = 0;
    bool doFilter = _aivdoFilter && _appMode == APP_UART_MQTT;

    bool mqttActive = (_appMode == APP_UART_MQTT && mqtt.isConnected());

    if (doFilter) {
        while (uart.available() && cnt < 256) {
            uint8_t b = uart.read();
            char c = (char)b;

            if (c == '\n') {
                _uartLineBuf[_uartLinePos] = '\0';
                if (strstr(_uartLineBuf, "AIVDO") != nullptr) {
                    for (int i = 0; i < _uartLinePos && cnt < 255; i++) {
                        display.addChar(_uartLineBuf[i]);
                        buf[cnt++] = (uint8_t)_uartLineBuf[i];
                    }
                    display.addChar('\n');
                    buf[cnt++] = (uint8_t)'\n';
                }
                _uartLinePos = 0;
                break;
            } else if (c != '\r') {
                if (_uartLinePos < 255) {
                    _uartLineBuf[_uartLinePos++] = c;
                }
            }
        }
    } else {
        while (uart.available() && cnt < 256) {
            uint8_t b = uart.read();
            display.addChar((char)b);
            buf[cnt++] = b;
        }
    }

    if (cnt > 0) {
        if (_sdLogActive && sdLogger.isActive()) {
            sdLogger.write(buf, cnt);
        }
        if (_appMode == APP_AP || _appMode == APP_STA) {
            if (network.isRunning() && network.getClientCount() > 0) {
                network.broadcast(buf, cnt);
            }
        }
        if (_appMode == APP_UART_MQTT) {
            if (mqttActive) {
                // Try to flush any buffered data first, then publish live
                flushMqttBuffer();
                mqtt.publish(buf, cnt);
            } else {
                // Buffer data when MQTT is down
                for (int i = 0; i < cnt; i++) {
                    size_t next = (_mqttBufHead + 1) % MQTT_BUF_SIZE;
                    if (next != _mqttBufTail) {
                        _mqttBuffer[_mqttBufHead] = buf[i];
                        _mqttBufHead = next;
                    } else {
                        // Buffer full — overwrite oldest (advance tail)
                        _mqttBufHead = next;
                        _mqttBufTail = (_mqttBufTail + 1) % MQTT_BUF_SIZE;
                    }
                }
            }
        }
    }
}

// ── WiFi + MQTT connection helper ────────────────────────────────

void reconnectWifi() {
    if (WiFi.status() == WL_CONNECTED) return;

    unsigned long now = millis();
    if (now - _lastWiFiReconnect < 10000) return;
    _lastWiFiReconnect = now;

    WiFi.disconnect(true, true);
    WiFi.mode(WIFI_OFF);
    delay(500);
    WiFi.mode(WIFI_STA);
    WiFi.begin(appSettings.staSsid, appSettings.staPassword);

    display.showMessage("WiFi lost, reconnecting...");
}

void connectMqttWiFi() {
    auto& gfx = M5Cardputer.Display;
    gfx.fillScreen(TFT_BLACK);
    gfx.setTextSize(2);
    gfx.setTextColor(TFT_WHITE, TFT_BLACK);
    gfx.setCursor(10, 20);
    gfx.println("Connecting STA...");
    gfx.setCursor(10, 42);
    gfx.print(appSettings.staSsid);
    gfx.setCursor(10, 64);
    gfx.print("then MQTT...");

    // Exact same pattern as NetManager::beginSTA()
    WiFi.disconnect(true, true);
    WiFi.mode(WIFI_OFF);
    delay(500);
    WiFi.mode(WIFI_STA);
    WiFi.begin(appSettings.staSsid, appSettings.staPassword);

    unsigned long timeout = millis() + 20000;
    while (WiFi.status() != WL_CONNECTED && millis() < timeout) {
        delay(100);
        static unsigned long lastDot = 0;
        if (millis() - lastDot > 500) {
            lastDot = millis();
            gfx.print(".");
        }
    }

    if (WiFi.status() != WL_CONNECTED) {
        gfx.fillScreen(TFT_BLACK);
        gfx.setTextColor(TFT_RED, TFT_BLACK);
        gfx.setCursor(10, 20);
        gfx.print("WiFi failed!");
        gfx.setCursor(10, 42);
        gfx.setTextColor(TFT_WHITE, TFT_BLACK);
        gfx.print("Status: ");
        gfx.print(WiFi.status());
        delay(3000);
        return;
    }

    // Wait for IP stack to be ready
    delay(500);
    while (WiFi.localIP() == IPAddress(0, 0, 0, 0) && millis() < 3000) {
        delay(100);
    }

    knownNetworks.add(appSettings.staSsid, appSettings.staPassword);
    knownNetworks.save();

    char topic[48];
    snprintf(topic, sizeof(topic), "aisdatalog/raw/%s", appSettings.sourceId);

    mqtt.begin(MQTT_HOST, MQTT_PORT, MQTT_USER, MQTT_PASS, MQTT_CLIENT_ID,
               topic);
}

// ── Mode management ───────────────────────────────────────────────

void startMode(AppMode mode) {
    stopMode();
    _appMode = mode;

    switch (mode) {
        case APP_SCANNER:
            display.setDisplayMode(DisplayManager::DISP_UART);
            display.setBottomInfo("");
            display.showMessage("UART Scanner mode");
            display.showMessage("Awaiting signal on G1/G2...");
            scanner.begin();
            break;

        case APP_AP: {
            const char* ssid = appSettings.apSsid[0] ? appSettings.apSsid : "Cardputer_UART";
            const char* pass = appSettings.apPassword;
            uint16_t port = appSettings.tcpPort ? appSettings.tcpPort : 8888;

            {
                auto& gfx = M5Cardputer.Display;
                gfx.fillScreen(TFT_BLACK);
                gfx.setTextSize(2);
                gfx.setTextColor(TFT_WHITE, TFT_BLACK);
                gfx.setCursor(10, 20);
                gfx.println("Starting AP...");
                gfx.setCursor(10, 42);
                gfx.print(ssid);
            }

            if (!network.beginAP(ssid, pass[0] ? pass : nullptr, port)) {
                display.showMessage("AP failed!");
                delay(2000);
                _appMode = APP_BOOT;
                bootMenu.reset();
                return;
            }

            display.setDisplayMode(DisplayManager::DISP_NETWORK);
            display.setNetworkInfo("AP", network.getIPStr(), network.getPort(), 0);

            scanner.begin();

            if (appSettings.sdLogging) {
                _sdLogActive = sdLogger.begin(2);
                display.setSDLogging(_sdLogActive);
                if (_sdLogActive) display.setSDLogFile(sdLogger.getFileName());
            }
            break;
        }

        case APP_STA:
            {
                auto& gfx = M5Cardputer.Display;
                gfx.fillScreen(TFT_BLACK);
                gfx.setTextSize(2);
                gfx.setTextColor(TFT_WHITE, TFT_BLACK);
                gfx.setCursor(10, 20);
                gfx.println("Connecting to");
                gfx.setCursor(10, 42);
                gfx.print(appSettings.staSsid);
            }

            if (!network.beginSTA(appSettings.staSsid, appSettings.staPassword,
                                  appSettings.tcpPort ? appSettings.tcpPort : 8888)) {
                auto& gfx = M5Cardputer.Display;
                gfx.fillScreen(TFT_BLACK);
                gfx.setTextSize(2);
                gfx.setTextColor(TFT_RED, TFT_BLACK);
                gfx.setCursor(10, 20);
                gfx.print("Connection");
                gfx.setCursor(10, 42);
                gfx.print("failed!");
                gfx.setCursor(10, 64);
                gfx.setTextColor(TFT_WHITE, TFT_BLACK);
                gfx.print(appSettings.staSsid);
                delay(2000);
                appSettings.staPassword[0] = '\0';
                _appMode = APP_BOOT;
                bootMenu.retryPassword();
                return;
            }

            knownNetworks.add(appSettings.staSsid, appSettings.staPassword);
            knownNetworks.save();

            display.setDisplayMode(DisplayManager::DISP_NETWORK);
            display.setNetworkInfo("STA", network.getIPStr(), network.getPort(), 0);

            scanner.begin();

            if (appSettings.sdLogging) {
                _sdLogActive = sdLogger.begin(3);
                display.setSDLogging(_sdLogActive);
                if (_sdLogActive) display.setSDLogFile(sdLogger.getFileName());
            }
            break;

        case APP_FILE_MQTT:
            display.setDisplayMode(DisplayManager::DISP_UART);
            display.setBottomInfo("File->MQTT connecting...");
            display.showMessage("File -> MQTT mode");
            display.showMessage(SEND_FILE_PATH);

            connectMqttWiFi();

            if (WiFi.status() != WL_CONNECTED) {
                display.showMessage("WiFi failed, back to menu");
                delay(2000);
                _appMode = APP_BOOT;
                bootMenu.reset();
                return;
            }

            display.showMessage("WiFi OK, connecting MQTT...");
            mqtt.connect();

            {
                unsigned long mqttTimeout = millis() + 15000;
                while (!mqtt.isConnected() && millis() < mqttTimeout) {
                    delay(100);
                    mqtt.loop();
                }
            }

            if (mqtt.isConnected()) {
                display.showMessage("MQTT connected!");
            } else {
                char msg[48];
                snprintf(msg, sizeof(msg), "MQTT fail: %s", mqtt.getLastError());
                display.showMessage(msg);
            }

            _sendFile = SD.open(SEND_FILE_PATH, FILE_READ);
            if (!_sendFile) {
                display.showMessage("File not found!");
                display.showMessage(SEND_FILE_PATH);
            } else {
                char msg[40];
                snprintf(msg, sizeof(msg), "File opened, sending...");
                display.showMessage(msg);
            }

            _totalSent = 0;
            _totalLines = 0;
            _lastSendTime = 0;
            _sendLinePos = 0;

            display.setBottomInfo("File->MQTT");
            break;

        case APP_UART_MQTT:
            display.setDisplayMode(DisplayManager::DISP_UART);
            display.setBottomInfo("MQTT connecting...");
            display.showMessage("UART -> MQTT mode");
            display.showMessage("Connecting WiFi + MQTT...");

            connectMqttWiFi();

            if (WiFi.status() != WL_CONNECTED) {
                display.showMessage("WiFi failed, back to menu");
                delay(2000);
                _appMode = APP_BOOT;
                bootMenu.reset();
                return;
            }

            display.showMessage("WiFi OK, connecting MQTT...");
            mqtt.connect();

            {
                unsigned long mqttTimeout = millis() + 15000;
                while (!mqtt.isConnected() && millis() < mqttTimeout) {
                    delay(100);
                    mqtt.loop();
                }
            }

            if (mqtt.isConnected()) {
                display.showMessage("MQTT connected!");
            } else {
                char msg[48];
                snprintf(msg, sizeof(msg), "MQTT fail: %s", mqtt.getLastError());
                display.showMessage(msg);
            }

            display.setBottomInfo("MQTT mode");
            scanner.begin();
            break;

        case APP_GPS:
            display.setDisplayMode(DisplayManager::DISP_UART);
            display.setBottomInfo("");
            display.showMessage("GPS Server mode");
            display.showMessage("Connecting WiFi...");

            if (!network.beginSTA(appSettings.staSsid, appSettings.staPassword,
                                  10111)) {
                display.showMessage("Connection failed!");
                display.showMessage(appSettings.staSsid);
                delay(2000);
                _appMode = APP_BOOT;
                bootMenu.reset();
                return;
            }

            knownNetworks.add(appSettings.staSsid, appSettings.staPassword);
            knownNetworks.save();

            display.showMessage("WiFi OK, starting GPS...");
            gps.begin();
            display.showMessage("GPS NMEA streaming on TCP:10111");
            break;

        default:
            break;
    }
}

void stopMode() {
    if (_sdLogActive) {
        sdLogger.end();
        _sdLogActive = false;
        display.setSDLogging(false);
        display.setSDLogFile("");
    }
    if (network.isRunning()) {
        network.stop();
    }
    mqtt.stop();

    if (_sendFile) {
        _sendFile.close();
    }

    WiFi.mode(WIFI_OFF);
}

// ── Boot Menu integration ─────────────────────────────────────────

void handleBootMenuEnter() {
    if (bootMenu.isConfirmed()) {
        int mode = bootMenu.getSelectedMode();

        if (bootMenu.isSettingsDirty()) {
            if (settingsMan.isReady()) {
                settingsMan.save(appSettings);
                knownNetworks.add(appSettings.staSsid, appSettings.staPassword);
                knownNetworks.save();
            }
        }

        switch (mode) {
            case BootMenu::MODE_UART_SCANNER:
                startMode(APP_SCANNER);
                break;
            case BootMenu::MODE_AP_SERVER:
                startMode(APP_AP);
                break;
            case BootMenu::MODE_STA_SERVER:
                startMode(APP_STA);
                break;
            case BootMenu::MODE_UART_MQTT:
                startMode(APP_UART_MQTT);
                break;
            case BootMenu::MODE_FILE_MQTT:
                startMode(APP_FILE_MQTT);
                break;
            case BootMenu::MODE_GPS:
                startMode(APP_GPS);
                break;
            case BootMenu::MODE_SETTINGS:
                break;
        }
    }
}

// ── Screenshot ────────────────────────────────────────────────────

void takeScreenshot() {
    static unsigned long _lastSS = 0;
    if (millis() - _lastSS < 500) return;
    _lastSS = millis();

    auto& gfx = M5Cardputer.Display;
    int w = gfx.width();
    int h = gfx.height();

    uint16_t* pixels = new (std::nothrow) uint16_t[w * h];
    if (!pixels) { display.showMessage("SS: no mem"); return; }

    if (_appMode == APP_BOOT) {
        bootMenu.capture(pixels);
    } else if (_appMode == APP_GPS) {
        M5Cardputer.Display.readRect(0, 0, w, h, pixels);
    } else {
        display.capture(pixels);
    }

    int num = 1;
    File dir = SD.open("/uarterm");
    if (dir) {
        for (File entry = dir.openNextFile(); entry; entry = dir.openNextFile()) {
            if (!entry.isDirectory()) {
                const char* name = entry.name();
                if (strncmp(name, "SCR_", 4) == 0) {
                    int n = atoi(name + 4);
                    if (n >= num) num = n + 1;
                }
            }
            entry.close();
        }
        dir.close();
    }

    char path[32];
    snprintf(path, sizeof(path), "/uarterm/SCR_%03d.bmp", num);
    File f = SD.open(path, FILE_WRITE);
    if (!f) {
        delete[] pixels;
        display.showMessage("SS: no SD");
        return;
    }

    uint32_t rowSize = (w * 2 + 3) & ~3;
    uint32_t dataSize = rowSize * h;
    uint32_t fileSize = 14 + 40 + 16 + dataSize;

    uint8_t hdr[14] = {
        'B','M', 0,0,0,0, 0,0, 0,0, 14+40+16,0,0,0
    };
    hdr[2] = fileSize; hdr[3] = fileSize >> 8;
    hdr[4] = fileSize >> 16; hdr[5] = fileSize >> 24;
    f.write(hdr, 14);

    uint8_t dib[40] = {
        40,0,0,0, 0,0,0,0, 0,0,0,0, 1,0, 16,0, 3,0,0,0,
        0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0
    };
    dib[4] = w; dib[5] = w >> 8;
    dib[8] = h; dib[9] = h >> 8;
    f.write(dib, 40);

    uint32_t masks[3] = { 0xF800, 0x07E0, 0x001F };
    f.write((uint8_t*)masks, 12);

    for (int y = h - 1; y >= 0; y--) {
        f.write((uint8_t*)(pixels + y * w), w * 2);
        uint8_t pad = rowSize - w * 2;
        if (pad) f.write((uint8_t*)"\0\0\0\0", pad);
        if (y % 20 == 0) delay(1);
    }

    f.close();
    delete[] pixels;

    char msg[24];
    snprintf(msg, sizeof(msg), "SS: SCR_%03d.bmp", num);
    display.showMessage(msg);
}

// ── File sending logic ────────────────────────────────────────────

void sendLine() {
    _sendLineBuf[_sendLinePos] = '\0';
    _sendLinePos = 0;

    if (strlen(_sendLineBuf) > 0) {
        _totalLines++;
        if (_aivdoFilter && strstr(_sendLineBuf, "AIVDO") == nullptr) {
            return;
        }
        mqtt.publish(_sendLineBuf);
        _totalSent++;
    }
}

void processFileSend() {
    if (!_sendFile) {
        display.setBottomInfo("File->MQTT (no file)");
        return;
    }

    // Pause file reading if MQTT is disconnected
    if (!mqtt.isConnected()) {
        if (_mqttRecoveryDisplayed == 0 || millis() - _mqttRecoveryDisplayed > 10000) {
            display.showMessage("MQTT lost, pausing...");
            _mqttRecoveryDisplayed = millis();
        }
        return;
    }

    unsigned long now = millis();
    if (now - _lastSendTime < SEND_LINE_DELAY_MS) return;
    _lastSendTime = now;

    while (_sendFile.available()) {
        char c = _sendFile.read();

        if (c == '\n') {
            sendLine();
            return;
        }

        if (c == '\r') continue;

        if (_sendLinePos >= (int)sizeof(_sendLineBuf) - 1) {
            sendLine();
        }

        _sendLineBuf[_sendLinePos++] = c;
    }

    if (!_sendFile.available()) {
        if (_sendLinePos > 0) {
            sendLine();
        }
        _sendFile.close();
        char msg[48];
        snprintf(msg, sizeof(msg), "Done! Sent %lu/%lu lines", _totalSent, _totalLines);
        display.showMessage(msg);
    }
}

// ── GPS mode ──────────────────────────────────────────────────────

void pumpGps() {
    char line[128];
    while (gps.readRawLine(line, sizeof(line)) > 0) {
        for (char* p = line; *p; p++) {
            if (*p != '\r') {
                display.addChar(*p);
            }
        }
        display.addChar('\n');

        if (network.isRunning() && network.getClientCount() > 0) {
            uint8_t buf[132];
            int blen = 0;
            for (char* p = line; *p && blen < 130; p++) {
                if (*p != '\r') buf[blen++] = (uint8_t)*p;
            }
            buf[blen++] = '\r';
            buf[blen++] = '\n';
            network.broadcast(buf, blen);
        }
    }
}

void gpsLoop() {
    gps.feed();
    pumpGps();

    {
        char bottomInfo[42];
        const char* st = (WiFi.status() == WL_CONNECTED) ? "STA" : "WiFi...";
        snprintf(bottomInfo, sizeof(bottomInfo), "%s %s %s:%u C:%d",
            st, appSettings.staSsid, network.getIPStr(), network.getPort(), network.getClientCount());
        display.setBottomInfo(bottomInfo);
    }

    if (millis() - _lastRender > 50) {
        display.render(scanner);
        _lastRender = millis();
    }
}

// ── Arduino entry points ──────────────────────────────────────────

static void showSplash() {
    auto* gfx = bootMenu.getSprite();
    if (!gfx) return;

    gfx->fillSprite(TFT_BLACK);

    gfx->setTextSize(4);
    gfx->setTextColor(TFT_CYAN, TFT_BLACK);
    int w = 7 * 6 * 4;
    gfx->setCursor((gfx->width() - w) / 2, gfx->height() / 2 - 28);
    gfx->print("UARTerm");

    gfx->setTextSize(1);
    gfx->setTextColor(TFT_DARKGREY, TFT_BLACK);
    w = 10 * 6;
    gfx->setCursor((gfx->width() - w) / 2, gfx->height() / 2 + 10);
    gfx->print("Cardputer ADV");

    gfx->pushSprite(0, 0);

    unsigned long start = millis();
    while (millis() - start < 2500) {
        M5Cardputer.update();
        if (M5Cardputer.Keyboard.isChange() && M5Cardputer.Keyboard.isPressed()) {
            auto ks = M5Cardputer.Keyboard.keysState();
            for (auto k : ks.word) {
                if (k == 'p' || k == 'P') { takeScreenshot(); break; }
            }
        }
        delay(20);
    }
}

void setup() {
    Serial.begin(115200);

    auto cfg = M5.config();
    M5Cardputer.begin(cfg);

    display.init();

    settingsMan.begin();
    settingsMan.load(appSettings);
    knownNetworks.load();

    bootMenu.begin(appSettings);
    bootMenu.setKnownNetworks(&knownNetworks);
    bootMenu.setScreenshotCallback(takeScreenshot);

    showSplash();

    _appMode = APP_BOOT;
}

void loop() {
    switch (_appMode) {
        case APP_BOOT:
            bootMenu.update();
            bootMenu.render();
            handleBootMenuEnter();
            break;

        case APP_SCANNER:
            if (handleUartKeyboard()) { stopMode(); _appMode = APP_BOOT; bootMenu.reset(); break; }
            scanner.update();
            pumpUart();

            if (millis() - _lastRender > 50) {
                display.render(scanner);
                _lastRender = millis();
            }
            break;

        case APP_AP:
            if (handleUartKeyboard()) { stopMode(); _appMode = APP_BOOT; bootMenu.reset(); break; }
            scanner.update();
            network.update();
            pumpUart();

            {
                char bottomInfo[42];
                const char* ssid = appSettings.apSsid;
                snprintf(bottomInfo, sizeof(bottomInfo), "AP %s %s:%u C:%d",
                    ssid, network.getIPStr(), network.getPort(), network.getClientCount());
                display.setBottomInfo(bottomInfo);
            }

            if (millis() - _lastRender > 50) {
                display.render(scanner);
                _lastRender = millis();
            }
            break;

        case APP_STA:
            if (handleUartKeyboard()) { stopMode(); _appMode = APP_BOOT; bootMenu.reset(); break; }
            scanner.update();
            reconnectWifi();
            network.update();
            pumpUart();

            {
                char bottomInfo[42];
                const char* st = (WiFi.status() == WL_CONNECTED) ? "STA" : "WiFi...";
                snprintf(bottomInfo, sizeof(bottomInfo), "%s %s %s:%u C:%d",
                    st, appSettings.staSsid, network.getIPStr(), network.getPort(), network.getClientCount());
                display.setBottomInfo(bottomInfo);
            }

            if (millis() - _lastRender > 50) {
                display.render(scanner);
                _lastRender = millis();
            }
            break;

        case APP_UART_MQTT:
            if (handleUartKeyboard()) { stopMode(); _appMode = APP_BOOT; bootMenu.reset(); break; }
            scanner.update();
            reconnectWifi();
            mqtt.loop();
            if (mqtt.isConnected()) flushMqttBuffer();
            pumpUart();

            {
                char bottomInfo[42];
                const char* st = mqtt.isConnected() ? "OK" :
                    (WiFi.status() == WL_CONNECTED ? "MQTT..." : "WiFi...");
                unsigned long bufAvail = (_mqttBufHead >= _mqttBufTail)
                    ? _mqttBufHead - _mqttBufTail
                    : MQTT_BUF_SIZE - _mqttBufTail + _mqttBufHead;
                snprintf(bottomInfo, sizeof(bottomInfo), "UART->MQTT %s%s buf:%lu sent:%lu",
                    st, _aivdoFilter ? " AIVDO" : "", bufAvail, mqtt.getPublished());
                display.setBottomInfo(bottomInfo);
            }

            if (millis() - _lastRender > 50) {
                display.render(scanner);
                _lastRender = millis();
            }
            break;

        case APP_FILE_MQTT:
            if (handleUartKeyboard()) { stopMode(); _appMode = APP_BOOT; bootMenu.reset(); break; }
            reconnectWifi();
            mqtt.loop();
            processFileSend();

            {
                char bottomInfo[42];
                const char* st = mqtt.isConnected() ? "OK" :
                    (WiFi.status() == WL_CONNECTED ? "MQTT..." : "WiFi...");
                snprintf(bottomInfo, sizeof(bottomInfo), "File->MQTT %s%s %lu/%lu",
                    st, _aivdoFilter ? " AIVDO" : "", _totalSent, _totalLines);
                display.setBottomInfo(bottomInfo);
            }

            if (millis() - _lastRender > 100) {
                display.render(scanner);
                _lastRender = millis();
            }
            break;

        case APP_GPS:
            if (handleUartKeyboard()) { stopMode(); _appMode = APP_BOOT; bootMenu.reset(); break; }
            reconnectWifi();
            network.update();
            gpsLoop();
            break;
    }

    delay(5);
}
