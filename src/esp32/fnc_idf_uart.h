/*
 * SPDX-FileCopyrightText: 2015-2021 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

// clang-format off
#include <esp_idf_version.h>

#if ESP_IDF_VERSION_MAJOR == 5 && ESP_IDF_VERSION_MINOR == 5
#include "fnc_idf_uart_5_5_4.h"
#else
#error "P4-CNC requires ESP-IDF 5.5.x (Arduino-ESP32 core 3.3.13)"
#endif
