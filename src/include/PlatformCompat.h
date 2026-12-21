// Platform compatibility header for the ESP32-P4 only.
// This project targets the M5Stack Unit PoE-P4 and no other MCU.

#pragma once

#include <stddef.h>
#include <cstdint>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#include <freertos/queue.h>
#include <freertos/timers.h>
#define HAS_FREERTOS 1

#define HAS_WIFI      0
#define HAS_BLUETOOTH 0
#define HAS_BT_CLASSIC 0
#define HAS_BT_BLE     0

#include <sys/time.h>
typedef uint64_t micros_t;

#define HAS_EXTERNAL_RAM 1
#define TASK_STACK_SIZE 4096

#include <esp_log.h>
#define DEBUG_LOG(fmt, ...) ESP_LOGI("FNC", fmt, ##__VA_ARGS__)
