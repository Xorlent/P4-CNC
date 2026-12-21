#pragma once

#include <cstdint>

// 32 bits from the ESP32-P4 hardware RNG.  Arduino's random() is not a
// substitute: it is an unseeded rand(), which repeats the same sequence on
// every boot.
uint32_t random_u32();
