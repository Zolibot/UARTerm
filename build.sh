#!/bin/bash
set -e

# Resolve arduino-cli (may not be on PATH in non-interactive shells)
ARDUINO_CLI="$(command -v arduino-cli || echo "$HOME/.local/bin/arduino-cli")"
if [ ! -x "$ARDUINO_CLI" ]; then
    echo "ERROR: arduino-cli not found (tried PATH and ~/.local/bin)" >&2
    exit 1
fi

FQBN="esp32:esp32:m5stack_cardputer:FlashSize=8M,PartitionScheme=default_8MB,PSRAM=opi"
SKETCH="/home/greger/Arduino/uarterm"
BUILD_DIR="/tmp/uarterm_build"
OUT_DIR="$SKETCH"
APP_BIN="$OUT_DIR/UARTerm_v1.1_8MB_app.bin"
MERGED_BIN="$OUT_DIR/UARTerm_v1.1_8MB_merged.bin"

echo "=== Compiling ==="
rm -rf "$BUILD_DIR"
"$ARDUINO_CLI" compile --fqbn "$FQBN" --output-dir "$BUILD_DIR" "$SKETCH" 2>&1

echo "=== Copying binaries ==="
cp "$BUILD_DIR/uarterm.ino.bin" "$APP_BIN"
cp "$BUILD_DIR/uarterm.ino.merged.bin" "$MERGED_BIN"

echo "=== Done ==="
echo "  App:  $APP_BIN"
echo "  Merg: $MERGED_BIN"
ls -lh "$APP_BIN" "$MERGED_BIN"
