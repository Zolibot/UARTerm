#include <M5Cardputer.h>
#include <stdarg.h>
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
bool _splashActive = false;   // H3: splash screenshot support

// File send state
File _sendFile;
unsigned long _lastSendTime = 0;
unsigned long _totalSent = 0;
unsigned long _totalLines = 0;
unsigned long _sendSkipped = 0;   // M5: over-long lines skipped
char _sendLineBuf[256];
int _sendLinePos = 0;
bool _sendLineOverflow = false;

// ── AIVDO filter ─────────────────────────────────────────────────
static bool _aivdoFilter = false;
static char _uartLineBuf[256];
static int _uartLinePos = 0;

// ── MQTT line ring buffer (C1) ────────────────────────────────────
// Replaces the old byte ring: data is stored as complete NMEA lines,
// so every MQTT publish is exactly one line (server protocol,
// DOCS.md §4.4). 64 lines × 128 bytes = 8 KB, same budget as before.

static constexpr size_t MQTT_LINE_MAX = 128;
static constexpr size_t MQTT_RING_LINES = 64;
static char _mqttLines[MQTT_RING_LINES][MQTT_LINE_MAX];
static size_t _ringHead = 0;
static size_t _ringTail = 0;
static unsigned long _ringDropped = 0;      // M7: drop counter
static unsigned long _lastFlushMsgAt = 0;   // M3: separate throttles
static unsigned long _lastPauseMsgAt = 0;
static unsigned long _lastWiFiReconnect = 0;

// Line assembler for UART→MQTT (non-filtered stream)
static char _mqttAsm[MQTT_LINE_MAX];
static int _mqttAsmPos = 0;

// ── Forward declarations ──────────────────────────────────────────
void pumpUart();
void flushLineRing();
void reconnectWifi();
void startMode(AppMode mode);
void stopMode();
void takeScreenshot();
void gpsLoop();

// ── Ring buffer helpers ───────────────────────────────────────────

static bool ringEmpty() {
    return _ringTail == _ringHead;
}

static size_t ringCount() {
    return (_ringHead + MQTT_RING_LINES - _ringTail) % MQTT_RING_LINES;
}

static void ringPush(const char* line) {
    size_t next = (_ringHead + 1) % MQTT_RING_LINES;
    if (next == _ringTail) {
        // Full — drop the oldest line and count it (M7)
        _ringTail = (_ringTail + 1) % MQTT_RING_LINES;
        _ringDropped++;
    }
    strlcpy(_mqttLines[_ringHead], line, MQTT_LINE_MAX);
    _ringHead = next;
}

static size_t ringPeek(char* buf, size_t maxLen) {
    if (ringEmpty()) return 0;
    strlcpy(buf, _mqttLines[_ringTail], maxLen);
    return strlen(buf);
}

static void ringAdvance() {
    _ringTail = (_ringTail + 1) % MQTT_RING_LINES;
}

static void ringClear() {
    _ringHead = 0;
    _ringTail = 0;
    _ringDropped = 0;
}

// ── MQTT line queueing / flushing ─────────────────────────────────

// Queue a complete NMEA line: publish immediately when the connection is
// up and the backlog is empty, otherwise buffer it (order preserved).
static void mqttQueueLine(const char* line) {
    if (mqtt.isConnected() && ringEmpty()) {
        mqtt.publish(line);
    } else {
        ringPush(line);
    }
}

// Feed one byte of the raw UART stream into the line assembler.
static void feedMqttLineAssembler(char c) {
    if (c == '\n') {
        _mqttAsm[_mqttAsmPos] = '\0';
        if (_mqttAsmPos > 0) mqttQueueLine(_mqttAsm);
        _mqttAsmPos = 0;
    } else if (c != '\r') {
        if (_mqttAsmPos < MQTT_LINE_MAX - 1) {
            _mqttAsm[_mqttAsmPos++] = c;
        } else {
            // Pathologically long line — discard the fragment
            _mqttAsmPos = 0;
            _ringDropped++;
        }
    }
}

void flushLineRing() {
    if (!mqtt.isConnected() || ringEmpty()) return;

    char line[MQTT_LINE_MAX];
    int drained = 0;
    while (drained < 16 && !ringEmpty() && mqtt.isConnected()) {
        size_t len = ringPeek(line, sizeof(line));
        if (len == 0) break;
        if (!mqtt.publish(line)) break;   // keep the line for the next try
        ringAdvance();
        drained++;
    }

    if (drained > 0 && ringEmpty() && millis() - _lastFlushMsgAt > 5000) {
        display.showMessage("MQTT back! Buffer flushed");
        _lastFlushMsgAt = millis();
    }
}

// ── UART pump shared by all modes ────────────────────────────────

void pumpUart() {
    if (!scanner.isConnected()) return;

    auto& uart = scanner.getSerial();
    uint8_t buf[512];
    int cnt = 0;
    bool mqttMode = (_appMode == APP_UART_MQTT);
    bool doFilter = _aivdoFilter && mqttMode;

    if (doFilter) {
        // Line-based path: assemble lines, keep only AIVDO ones
        // (M6: process all available lines per pass, no break)
        while (uart.available() && cnt < 500) {
            char c = (char)uart.read();

            if (c == '\n') {
                _uartLineBuf[_uartLinePos] = '\0';
                if (strstr(_uartLineBuf, "AIVDO") != nullptr) {
                    for (int i = 0; i < _uartLinePos && cnt < 500; i++) {
                        display.addChar(_uartLineBuf[i]);
                        buf[cnt++] = (uint8_t)_uartLineBuf[i];
                    }
                    display.addChar('\n');
                    buf[cnt++] = (uint8_t)'\n';
                    mqttQueueLine(_uartLineBuf);
                }
                _uartLinePos = 0;
            } else if (c != '\r') {
                if (_uartLinePos < 255) {
                    _uartLineBuf[_uartLinePos++] = c;
                }
            }
        }
    } else {
        while (uart.available() && cnt < 512) {
            uint8_t b = uart.read();
            display.addChar((char)b);
            buf[cnt++] = b;
            if (mqttMode) feedMqttLineAssembler((char)b);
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
    }
}

// ── Wi-Fi helpers ─────────────────────────────────────────────────

// S2: single implementation of the disconnect/reinit sequence.
static void connectWifiBlocking(const char* ssid, const char* pass,
                                unsigned long timeoutMs) {
    WiFi.disconnect(true, true);
    WiFi.mode(WIFI_OFF);
    delay(500);
    WiFi.mode(WIFI_STA);
    WiFi.begin(ssid, pass);

    unsigned long start = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - start < timeoutMs) {
        delay(100);
    }
}

void reconnectWifi() {
    if (WiFi.status() == WL_CONNECTED) return;

    unsigned long now = millis();
    if (now - _lastWiFiReconnect < AppConst::WIFI_RECONNECT_INTERVAL_MS) return;
    _lastWiFiReconnect = now;

    connectWifiBlocking(appSettings.staSsid, appSettings.staPassword, 0);

    display.showMessage("WiFi lost, reconnecting...");
}

// ── Shared UI / flow helpers ──────────────────────────────────────

// S10: single implementation of the full-screen connection message.
static void drawStatusScreen(const char* title, const char* line2) {
    auto& gfx = M5Cardputer.Display;
    gfx.fillScreen(TFT_BLACK);
    gfx.setTextSize(2);
    gfx.setTextColor(TFT_WHITE, TFT_BLACK);
    gfx.setCursor(10, 20);
    gfx.println(title);
    if (line2 && line2[0]) {
        gfx.setCursor(10, 42);
        gfx.print(line2);
    }
}

static void failToBoot(bool retryPwd) {
    _appMode = APP_BOOT;
    if (retryPwd) bootMenu.retryPassword();
    else bootMenu.reset();
}

// S5: safe bottom-bar formatting (vsnprintf into a fixed buffer).
static char _bottomBuf[AppConst::BOTTOM_INFO_LEN];
static void bottomBar(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(_bottomBuf, sizeof(_bottomBuf), fmt, ap);
    va_end(ap);
    display.setBottomInfo(_bottomBuf);
}

// Connect Wi-Fi + MQTT for the MQTT modes. Returns true when the MQTT
// session is established (the auto-reconnect in mqtt.loop() takes over
// later on).
static bool connectMqttSession() {
    drawStatusScreen("Connecting STA...", appSettings.staSsid);
    connectWifiBlocking(appSettings.staSsid, appSettings.staPassword, 20000);

    if (WiFi.status() != WL_CONNECTED) {
        drawStatusScreen("WiFi failed!", "");
        delay(2000);
        return false;
    }

    // M1 fix: relative timeout (was comparing against absolute millis())
    unsigned long ipStart = millis();
    while (WiFi.localIP() == IPAddress(0, 0, 0, 0) && millis() - ipStart < 3000) {
        delay(100);
    }

    // H2: the network is saved to known.cfg only after a successful
    // Wi-Fi association (password proven correct).
    knownNetworks.add(appSettings.staSsid, appSettings.staPassword);
    knownNetworks.save();

    char topic[48];
    snprintf(topic, sizeof(topic), "aisdatalog/raw/%s", appSettings.sourceId);

    mqtt.begin(MQTT_HOST, MQTT_PORT, MQTT_USER, MQTT_PASS, MQTT_CLIENT_ID,
               topic);

    mqtt.connect();
    unsigned long mqttTimeout = millis() + 15000;
    while (!mqtt.isConnected() && millis() < mqttTimeout) {
        delay(100);
        mqtt.loop();
    }
    return mqtt.isConnected();
}

static const char* mqttFailMessage() {
    static char msg[48];
    snprintf(msg, sizeof(msg), "MQTT fail: %s", mqtt.getLastError());
    return msg;
}

// ── Mode management ───────────────────────────────────────────────

static void startScanner() {
    display.setDisplayMode(DisplayManager::DISP_UART);
    display.setTopBarText("");
    display.setBottomInfo("");
    display.showMessage("UART Scanner: awaiting G1/G2...");
    scanner.begin();
    scanner.setNonBlockingDetect(false);   // L1: precise blocking detect OK here
}

static void startAp() {
    const char* ssid = appSettings.apSsid[0] ? appSettings.apSsid : "Cardputer_UART";
    const char* pass = appSettings.apPassword;
    uint16_t port = appSettings.tcpPort ? appSettings.tcpPort : AppConst::TCP_PORT_DEFAULT;

    drawStatusScreen("Starting AP...", ssid);

    if (!network.beginAP(ssid, pass[0] ? pass : nullptr, port)) {
        display.showMessage("AP failed!");
        delay(2000);
        failToBoot(false);
        return;
    }

    display.setDisplayMode(DisplayManager::DISP_NETWORK);
    display.setNetworkInfo("AP", network.getIPStr(), network.getPort(), 0);
    display.setTopBarText("");

    scanner.begin();
    scanner.setNonBlockingDetect(true);    // L1: never block the TCP server

    if (appSettings.sdLogging) {
        _sdLogActive = sdLogger.begin(2);
        display.setSDLogging(_sdLogActive);
        if (_sdLogActive) display.setSDLogFile(sdLogger.getFileName());
    }
}

static void startSta() {
    drawStatusScreen("Connecting to", appSettings.staSsid);

    if (!network.beginSTA(appSettings.staSsid, appSettings.staPassword,
                          appSettings.tcpPort ? appSettings.tcpPort
                                              : AppConst::TCP_PORT_DEFAULT)) {
        drawStatusScreen("Connection failed!", appSettings.staSsid);
        delay(2000);
        // H2: drop the bad entry so the next scan asks for the password
        knownNetworks.remove(appSettings.staSsid);
        knownNetworks.save();
        appSettings.staPassword[0] = '\0';
        failToBoot(true);
        return;
    }

    knownNetworks.add(appSettings.staSsid, appSettings.staPassword);
    knownNetworks.save();

    display.setDisplayMode(DisplayManager::DISP_NETWORK);
    display.setNetworkInfo("STA", network.getIPStr(), network.getPort(), 0);
    display.setTopBarText("");

    scanner.begin();
    scanner.setNonBlockingDetect(true);

    if (appSettings.sdLogging) {
        _sdLogActive = sdLogger.begin(3);
        display.setSDLogging(_sdLogActive);
        if (_sdLogActive) display.setSDLogFile(sdLogger.getFileName());
    }
}

static void startUartMqtt() {
    display.setDisplayMode(DisplayManager::DISP_UART);
    display.setTopBarText("");
    display.setBottomInfo("MQTT connecting...");
    display.showMessage("UART -> MQTT mode");

    if (!connectMqttSession()) {
        display.showMessage("WiFi failed, back to menu");
        delay(2000);
        failToBoot(false);
        return;
    }

    display.showMessage(mqtt.isConnected() ? "MQTT connected!"
                                           : mqttFailMessage());
    display.setBottomInfo("MQTT mode");
    scanner.begin();
    scanner.setNonBlockingDetect(true);
}

static void startFileMqtt() {
    display.setDisplayMode(DisplayManager::DISP_UART);
    display.setTopBarText("FILE->MQTT");    // H5: no fake scanner status
    display.setBottomInfo("File->MQTT connecting...");
    display.showMessage("File -> MQTT mode");

    if (!connectMqttSession()) {
        display.showMessage("WiFi failed, back to menu");
        delay(2000);
        failToBoot(false);
        return;
    }

    display.showMessage(mqtt.isConnected() ? "MQTT connected!"
                                           : mqttFailMessage());

    _sendFile = SD.open(SEND_FILE_PATH, FILE_READ);
    if (!_sendFile) {
        display.showMessage("File not found!");
        display.showMessage(SEND_FILE_PATH);
    } else {
        display.showMessage("File opened, sending...");
    }

    _totalSent = 0;
    _totalLines = 0;
    _sendSkipped = 0;
    _lastSendTime = 0;
    _sendLinePos = 0;
    _sendLineOverflow = false;

    display.setBottomInfo("File->MQTT");
}

static void startGps() {
    display.setDisplayMode(DisplayManager::DISP_UART);
    display.setTopBarText("GPS 115200 G15/G13");   // H5
    display.setBottomInfo("");
    display.showMessage("GPS Server mode");

    if (!network.beginSTA(appSettings.staSsid, appSettings.staPassword,
                          AppConst::GPS_TCP_PORT)) {
        display.showMessage("Connection failed!");
        delay(2000);
        // M9 + H2: same recovery as STA mode
        knownNetworks.remove(appSettings.staSsid);
        knownNetworks.save();
        appSettings.staPassword[0] = '\0';
        failToBoot(true);
        return;
    }

    knownNetworks.add(appSettings.staSsid, appSettings.staPassword);
    knownNetworks.save();

    gps.begin();

    char msg[40];
    snprintf(msg, sizeof(msg), "GPS NMEA on TCP:%u", AppConst::GPS_TCP_PORT);
    display.showMessage(msg);
}

void startMode(AppMode mode) {
    stopMode();
    _appMode = mode;

    switch (mode) {
        case APP_SCANNER:   startScanner();   break;
        case APP_AP:        startAp();        break;
        case APP_STA:       startSta();       break;
        case APP_UART_MQTT: startUartMqtt();  break;
        case APP_FILE_MQTT: startFileMqtt();  break;
        case APP_GPS:       startGps();       break;
        default: break;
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

    ringClear();
    _mqttAsmPos = 0;
    _uartLinePos = 0;

    WiFi.mode(WIFI_OFF);
}

// ── Boot Menu integration ─────────────────────────────────────────

void handleBootMenuEnter() {
    if (bootMenu.isConfirmed()) {
        int mode = bootMenu.getSelectedMode();

        // H2: persist settings, but NOT to known.cfg — the password is
        // proven correct only after a successful connection (see start*).
        if (bootMenu.isSettingsDirty()) {
            if (settingsMan.isReady()) {
                settingsMan.save(appSettings);
            }
        }

        switch (mode) {
            case BootMenu::MODE_UART_SCANNER: startMode(APP_SCANNER);   break;
            case BootMenu::MODE_AP_SERVER:    startMode(APP_AP);        break;
            case BootMenu::MODE_STA_SERVER:   startMode(APP_STA);       break;
            case BootMenu::MODE_UART_MQTT:   startMode(APP_UART_MQTT); break;
            case BootMenu::MODE_FILE_MQTT:   startMode(APP_FILE_MQTT); break;
            case BootMenu::MODE_GPS:         startMode(APP_GPS);        break;
            case BootMenu::MODE_SETTINGS:    break;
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
        // H3: during the splash the picture is drawn directly on the
        // display — the menu sprite is still black.
        if (_splashActive) {
            M5Cardputer.Display.readRect(0, 0, w, h, pixels);
        } else {
            bootMenu.capture(pixels);
        }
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
    bool skip = _sendLineOverflow;
    _sendLinePos = 0;
    _sendLineOverflow = false;

    if (strlen(_sendLineBuf) > 0) {
        _totalLines++;
        // M5: over-long lines are skipped whole instead of being split
        // into two partial MQTT messages.
        if (skip) { _sendSkipped++; return; }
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
        if (millis() - _lastPauseMsgAt > 10000) {
            display.showMessage("MQTT lost, pausing...");
            _lastPauseMsgAt = millis();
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

        if (_sendLinePos < (int)sizeof(_sendLineBuf) - 1) {
            _sendLineBuf[_sendLinePos++] = c;
        } else {
            _sendLineOverflow = true;   // keep reading, discard the rest
        }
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

    const char* st = (WiFi.status() == WL_CONNECTED) ? "STA" : "WiFi...";
    bottomBar("%s %s %s:%u C:%d",
        st, appSettings.staSsid, network.getIPStr(), network.getPort(),
        network.getClientCount());

    if (millis() - _lastRender > 50) {
        display.render(scanner);
        _lastRender = millis();
    }
}

// ── Keyboard per-mode (H6: key × mode matrix) ─────────────────────

bool handleUartKeyboard() {
    M5Cardputer.update();
    if (!M5Cardputer.Keyboard.isChange()) return false;
    if (!M5Cardputer.Keyboard.isPressed()) return false;

    auto state = M5Cardputer.Keyboard.keysState();

    if (state.del) return true;

    // Keys that act on the UART scanner are only meaningful while a
    // scanner is actually running (modes 1, 2, 3, 5).
    bool scannerActive = (_appMode == APP_SCANNER || _appMode == APP_AP ||
                          _appMode == APP_STA || _appMode == APP_UART_MQTT);
    bool mqttMode = (_appMode == APP_UART_MQTT || _appMode == APP_FILE_MQTT);

    for (auto c : state.word) {
        if (c == 'p' || c == 'P') { takeScreenshot(); continue; }

        if ((c == ';' || c == '.') && scannerActive) {
            if (c == ';') scanner.baudUp();
            else scanner.baudDown();
            char msg[24];
            snprintf(msg, sizeof(msg), "Manual %lu baud", scanner.getConfig().baudRate);
            display.showMessage(msg);
        }
        if (c == '/' && scannerActive) {
            scanner.swapPins();
            display.showMessage("Pins swapped");
        }
        if ((c == 'r' || c == 'R') && scannerActive) {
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
        if ((c == 's' || c == 'S') && scannerActive) {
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
        if ((c == 'a' || c == 'A') && mqttMode) {
            _aivdoFilter = !_aivdoFilter;
            _uartLinePos = 0;
            display.showMessage(_aivdoFilter ? "AIVDO filter ON" : "Filter OFF");
        }
    }
    return false;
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

    _splashActive = true;    // H3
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
    _splashActive = false;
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
    bootMenu.setSdReady(settingsMan.isReady());   // L5

    // C2: keep the UART pump alive during MQTT connect waits
    mqtt.setPumpCallback(pumpUart);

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

            bottomBar("AP %s %s:%u C:%d",
                appSettings.apSsid, network.getIPStr(), network.getPort(),
                network.getClientCount());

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

            bottomBar("%s %s %s:%u C:%d",
                (WiFi.status() == WL_CONNECTED) ? "STA" : "WiFi...",
                appSettings.staSsid, network.getIPStr(), network.getPort(),
                network.getClientCount());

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
            if (mqtt.isConnected()) flushLineRing();
            pumpUart();

            bottomBar("UART->MQTT %s%s buf:%u drop:%lu sent:%lu",
                mqtt.isConnected() ? "OK" :
                    (WiFi.status() == WL_CONNECTED ? "MQTT..." : "WiFi..."),
                _aivdoFilter ? " AIVDO" : "",
                (unsigned)ringCount(), _ringDropped, mqtt.getPublished());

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

            bottomBar("File->MQTT %s%s %lu/%lu%s",
                mqtt.isConnected() ? "OK" :
                    (WiFi.status() == WL_CONNECTED ? "MQTT..." : "WiFi..."),
                _aivdoFilter ? " AIVDO" : "",
                _totalSent, _totalLines,
                _sendSkipped ? " skip" : "");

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