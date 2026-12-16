#pragma once
// Shared constants used across modules (S1: single baud table).

namespace Const {

static const unsigned long BAUD_RATES[] = {
    300, 1200, 2400, 4800, 9600, 19200, 38400, 57600,
    115200, 230400, 460800, 921600
};
static constexpr int BAUD_COUNT = sizeof(BAUD_RATES) / sizeof(BAUD_RATES[0]);

}  // namespace Const