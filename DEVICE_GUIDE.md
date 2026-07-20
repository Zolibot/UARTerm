# M5Stack Cardputer ADV — Developer Guide

This guide is for LLMs tasked with writing firmware for the **M5Stack Cardputer ADV** (ESP32-S3). It covers the hardware, framework, toolchain, flashing methods, and how to produce launcher-compatible binaries.

---

## 1. Hardware Overview

| Spec | Value |
|------|-------|
| SoC | ESP32-S3 (Xtensa LX7 dual-core @ 240 MHz) |
| Flash | 8 MB (embedded XMC) |
| PSRAM | 8 MB OPI (Octal PSRAM) — **must be enabled** |
| Display | 240×135 TFT (ST7735-like, via M5GFX) |
| Keyboard | QWERTY (I2C, via M5Cardputer lib) |
| SD Card | microSD via SPI |
| UART | G1 (pin 1) / G2 (pin 2), 3.3V logic |
| USB | USB-C (USB-Serial/JTAG) |
| Speaker | Built-in I2S DAC |
| Battery | 1200 mAh LiPo |

The Arduino board package name is `m5stack_cardputer` (same for both original Cardputer K132 and Cardputer ADV K132-Adv).

---

## 2. Toolchain & Environment

### 2.1 Required Software

| Tool | Version | Path |
|------|---------|------|
| Arduino CLI | latest | `/home/greger/.local/bin/arduino-cli` |
| ESP32 core | 3.3.8 | `esp32:esp32` |
| M5Cardputer lib | 1.1.1 | `M5Cardputer` (depends on M5Unified, M5GFX) |

All libraries auto-resolved by Arduino CLI.

### 2.2 Install

```bash
arduino-cli core update-index
arduino-cli core install esp32:esp32
arduino-cli lib install M5Cardputer   # pulls M5Unified + M5GFX
```

### 2.3 Board FQBN

```
esp32:esp32:m5stack_cardputer:FlashSize=8M,PartitionScheme=default_8MB,PSRAM=opi
```

**Critical board options:**
- `FlashSize=8M` — 8 MB flash
- `PartitionScheme=default_8MB` — 3 MB app + 1.5 MB SPIFFS + bootloader
- `PSRAM=opi` — OPI PSRAM enabled (crash if disabled)

---

## 3. Framework — M5Cardputer

The `M5Cardputer` library wraps `M5Unified` and `M5GFX`. Typical boilerplate:

```cpp
#include <M5Cardputer.h>

void setup() {
    auto cfg = M5.config();
    M5Cardputer.begin(cfg);
    // Display, keyboard, SD are ready
}

void loop() {
    M5Cardputer.update();   // must call periodically
}
```

### 3.1 Display (`M5GFX`)

`M5Cardputer.Display` is a `M5GFX` instance (240×135). Full LovyanGFX API available.

```cpp
auto& gfx = M5Cardputer.Display;
gfx.fillScreen(TFT_BLACK);
gfx.setTextSize(2);
gfx.setCursor(10, 20);
gfx.println("Hello");
gfx.pushSprite(0, 0);      // needed if using a sprite
```

If you use sprites for flicker-free rendering:

```cpp
auto* sprite = new M5Canvas(&M5Cardputer.Display);
sprite->createSprite(240, 135);
sprite->fillSprite(TFT_BLACK);
sprite->pushSprite(0, 0);
```

### 3.2 Keyboard (I2C)

Keys are scanned via `M5Cardputer.Keyboard`. The keyboard returns pressed characters, not raw scancodes.

```cpp
M5Cardputer.update();
if (M5Cardputer.Keyboard.isChange() && M5Cardputer.Keyboard.isPressed()) {
    auto state = M5Cardputer.Keyboard.keysState();
    for (auto c : state.word) {
        // c is the character (e.g. 'a', ';', '.')
    }
    if (state.del) { /* Delete key */ }
    if (state.enter) { /* Enter key */ }
}
```

### 3.3 SD Card

Mounted via `SD` (global `fs::SD`). Paths are absolute from card root.

```cpp
if (SD.cardType() == CARD_NONE) { /* no SD */ }
File f = SD.open("/uarterm/data.txt", FILE_READ);
```

### 3.4 WiFi

ESP32 WiFi is standard:

```cpp
#include <WiFi.h>
WiFi.mode(WIFI_STA);
WiFi.begin(ssid, password);
// Or AP mode:
WiFi.softAP(ssid, password);
```

**Connection reliability note:** `WiFi.setAutoReconnect(true)` is unreliable on ESP32-S3. For production, manually check `WiFi.status()` and call `WiFi.disconnect(true, true); WiFi.mode(WIFI_OFF); delay(500); WiFi.mode(WIFI_STA); WiFi.begin(...)` on failure.

### 3.5 MQTT (if needed)

There is no WiFi + MQTT library in the Arduino ecosystem that works out of the box with this board config. The project uses a custom `SimpleMqttClient` (based on `WiFiClient`, plain TCP, ~400 lines) when PubSubClient couldn't be installed. If you need MQTT and can install PubSubClient, prefer that. If using TLS, `WiFiClientSecure` works but requires certificate handling.

---

## 4. Flashing Methods

### 4.1 Via USB (arduino-cli)

```bash
FQBN="esp32:esp32:m5stack_cardputer:FlashSize=8M,PartitionScheme=default_8MB,PSRAM=opi"
PORT="/dev/ttyACM0"

# Compile
arduino-cli compile --fqbn "$FQBN" --output-dir /tmp/build .

# Upload
arduino-cli upload --fqbn "$FQBN" --port "$PORT" --input-dir /tmp/build .
```

The device appears as `/dev/ttyACM0` on Linux. Upload uses esptool over USB-Serial/JTAG at 921600 baud.

### 4.2 Via SD + Launcher (OTA partition)

The **bmorcelli/Launcher** firmware can install app-only binaries from SD card. The app-only binary writes only the application partition (offset 0x10000) without touching bootloader or partition table.

**To produce the app-only binary:**
```bash
# After compiling:
cp /tmp/build/uarterm.ino.bin ./UARTerm_app.bin
```

Copy `UARTerm_app.bin` to SD card root, insert in Cardputer, and use Launcher's "Install from SD" feature.

### 4.3 Binary types

| File | Size | Offset | Use case |
|------|------|--------|----------|
| `*.ino.bin` (app) | ~1.2 MB | 0x10000 | Launcher OTA, SD install, or manual flash at 0x10000 |
| `*.ino.merged.bin` | 8 MB | 0x0 | Full flash — bootloader + partitions + app, USB only |

To flash app-only binary manually via esptool:
```bash
esptool.py --port /dev/ttyACM0 write_flash 0x10000 UARTerm_app.bin
```

---

## 5. Partition Scheme

The `default_8MB` partition scheme (required for this board) gives:

| Partition | Offset | Size |
|-----------|--------|------|
| bootloader | 0x0 | 48 KB |
| partition table | 0x8000 | 3 KB |
| nvs | 0x9000 | 20 KB |
| otadata | 0xE000 | 8 KB |
| app0 | 0x10000 | 3 MB |
| spiffs | 0x310000 | 1.5 MB |

The app binary (`uarterm.ino.bin`) maps to `app0` at 0x10000. The merged binary is the full flash dump from 0x0.

---

## 6. Creating Apps for Launcher

The Launcher (github.com/bmorcelli/Launcher) loads standalone app binaries that must:

1. Be compiled with the same FQBN and partition scheme
2. Use the `app0` partition layout (3 MB max)
3. Be flashed as app-only binary (the `.ino.bin` from the build output)

**What NOT to do:**
- Do NOT compile with a different partition scheme — Launcher expects the standard layout
- Do NOT change `PSRAM` setting — Cardputer crashes without OPI PSRAM
- Do NOT use the merged binary for Launcher — it would overwrite Launcher itself

---

## 7. Common Pitfalls

### 7.1 Compilation fails with `gfx` / `WiFi` not naming a type
Caused by placing executable code outside a function. Check for missing `void foo()` around blocks.

### 7.2 M5Cardputer.Keyboard returns nothing
Ensure `M5Cardputer.update()` is called before checking keyboard state.

### 7.3 WiFi won't connect after reset
`WiFi.setAutoReconnect(true)` often fails. Use manual reconnect loop:
```cpp
WiFi.disconnect(true, true);
WiFi.mode(WIFI_OFF);
delay(500);
WiFi.mode(WIFI_STA);
WiFi.begin(ssid, pass);
```

### 7.4 OTA upload via Launcher fails
The app binary (`uarterm.ino.bin`) must be placed at SD card root. Launcher expects it to start at 0x10000.

### 7.5 Board won't boot after flashing
If you flashed a merged binary that doesn't match the expected partition layout, re-flash via USB with the correct FQBN.

---

## 8. Project Environment (this repo)

| Parameter | Value |
|-----------|-------|
| Host OS | Linux |
| Compiler | Arduino CLI (not IDE) |
| Arduino CLI path | `/home/greger/.local/bin/arduino-cli` |
| ESP32 core | `esp32:esp32` 3.3.8 |
| Board | `m5stack_cardputer` |
| Arduino libraries dir | `/home/greger/Arduino/libraries/` |
| M5Cardputer lib | 1.1.1 |
| M5Unified | 0.2.15 |
| M5GFX | 0.2.21 |

To recompile this project from scratch:
```bash
./build.sh
```

The build script compiles, copies app and merged binaries to the project root, and uploads via USB.
