#!/bin/bash
set -e

FQBN="esp32:esp32:m5stack_cardputer:FlashSize=8M,PartitionScheme=default_8MB,PSRAM=opi"
SKETCH="/home/greger/Arduino/uarterm"
BUILD_DIR="/tmp/uarterm_build"
OUT_DIR="$SKETCH"
APP_BIN="$OUT_DIR/UARTerm_v1.1_8MB_app.bin"
MERGED_BIN="$OUT_DIR/UARTerm_v1.1_8MB_merged.bin"

echo "=== Compiling ==="
rm -rf "$BUILD_DIR"
arduino-cli compile --fqbn "$FQBN" --output-dir "$BUILD_DIR" "$SKETCH" 2>&1

echo "=== Copying binaries ==="
cp "$BUILD_DIR/uarterm.ino.bin" "$APP_BIN"
cp "$BUILD_DIR/uarterm.ino.merged.bin" "$MERGED_BIN"

echo "=== Done ==="
echo "  App:  $APP_BIN"
echo "  Merg: $MERGED_BIN"
ls -lh "$APP_BIN" "$MERGED_BIN"
