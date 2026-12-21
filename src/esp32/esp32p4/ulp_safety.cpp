#include "ulp_safety.h"
#include "ulp_safety_bin.h"
#include "Pins/GPIOPinDetail.h"

#include <string.h>

#include "driver/rtc_io.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_private/periph_ctrl.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hal/clk_tree_ll.h"
#include "hal/lp_core_ll.h"
#include "soc/lpperi_struct.h"
#include "soc/soc.h"

static_assert(ULP_LP_SRAM_BASE == SOC_LP_RAM_LOW, "ULP SRAM base mismatch");
static_assert(sizeof(ulp_safety_bin) <= ULP_RESERVE_BYTES, "ULP binary too large");

static bool  s_initialized = false;
static void* s_lp_ram_reservation = nullptr;

static volatile ulp_shared_t* shared() {
    return (volatile ulp_shared_t*)ULP_SHARED_ADDR;
}

// The Arduino RTC heap owns LP SRAM; reserve the ULP block before other RTC allocations.
static bool reserve_lp_ram() {
    if (s_lp_ram_reservation) {
        return true;
    }

    const uintptr_t need_start = ULP_SHARED_ADDR;
    const uintptr_t need_end   = ULP_BINARY_ADDR + ULP_RESERVE_BYTES;
    size_t          size       = 0x2800;

    void* p = heap_caps_malloc(size, MALLOC_CAP_RTCRAM);
    if (!p) {
        ESP_LOGE("ulp_safety", "LP RAM allocation failed");
        return false;
    }

    uintptr_t start = (uintptr_t)p;
    uintptr_t end   = start + size;
    if (start > need_start || end < need_end) {
        ESP_LOGE("ulp_safety", "LP RAM allocation %p..%p does not cover ULP area", (void*)start, (void*)end);
        // Keep the fail-closed range check, but release the unusable block so
        // a later retry can allocate a suitable one instead of leaking it.
        heap_caps_free(p);
        return false;
    }

    s_lp_ram_reservation = p;
    return true;
}

__attribute__((constructor(101))) static void reserve_lp_ram_early() {
    reserve_lp_ram();
}

static bool configure_pin() {
    gpio_num_t pin = (gpio_num_t)ULP_SAFETY_PIN;
    if (!rtc_gpio_is_valid_gpio(pin)) {
        return false;
    }
    if (Pins::GPIOPinDetail::isClaimed((pinnum_t)pin)) {
        ESP_LOGE("ulp_safety", "RUN_EN GPIO%d is already claimed by another function", (int)pin);
        return false;
    }
    if (rtc_gpio_init(pin) != ESP_OK) {
        return false;
    }
    rtc_gpio_set_level(pin, 0);
    if (rtc_gpio_set_direction(pin, RTC_GPIO_MODE_INPUT_OUTPUT) != ESP_OK) {
        return false;
    }
    rtc_gpio_pullup_dis(pin);
    rtc_gpio_pulldown_dis(pin);
    return true;
}

static void halt_lp_core() {
    lp_core_ll_set_wakeup_source(0);
    lp_core_ll_request_sleep();
    PERIPH_RCC_ATOMIC() {
        LPPERI.reset_en.rst_en_lp_core = 1;
    }
}

static bool wait_for_state(uint32_t state, uint32_t timeout_ms) {
    TickType_t start = xTaskGetTickCount();
    for (;;) {
        uint32_t current = shared()->ulp_state;
        if (current == state) {
            return true;
        }
        if (current == ULP_STATE_FAULT) {
            return false;
        }
        if ((xTaskGetTickCount() - start) >= pdMS_TO_TICKS(timeout_ms)) {
            return false;
        }
        vTaskDelay(1);
    }
}

bool ulp_safety_start() {
    if (s_initialized) {
        ulp_safety_stop();
    }
    halt_lp_core();
    if (!configure_pin()) {
        return false;
    }

    clk_ll_rtc_fast_set_src(SOC_RTC_FAST_CLK_SRC_XTAL);
    if (clk_ll_rtc_fast_get_src() != SOC_RTC_FAST_CLK_SRC_XTAL) {
        return false;
    }

    if (!reserve_lp_ram()) {
        ESP_LOGE("ulp_safety", "LP RAM reservation failed");
        return false;
    }

    memset((void*)ULP_BINARY_ADDR, 0, ULP_RESERVE_BYTES);
    memcpy((void*)ULP_BINARY_ADDR, ulp_safety_bin, sizeof(ulp_safety_bin));
    memset((void*)ULP_SHARED_ADDR, 0, sizeof(ulp_shared_t));

    lp_core_ll_set_boot_address(ULP_RESET_VECTOR);
    lp_core_ll_set_app_boot_address(ULP_RESET_VECTOR);
    PERIPH_RCC_ATOMIC() {
        lp_core_ll_reset_register();
        lp_core_ll_enable_bus_clock(true);
    }
    lp_core_ll_stall_at_sleep_request(true);
    lp_core_ll_rst_at_sleep_enable(true);
    lp_core_ll_debug_module_enable(true);
    lp_core_ll_set_wakeup_source(LP_CORE_LL_WAKEUP_SOURCE_HP_CPU);
    lp_core_ll_hp_wake_lp();
    s_initialized = true;

    if (!wait_for_state(ULP_STATE_BOOT, 100)) {
        ESP_LOGE("ulp_safety", "BOOT wait failed state=%u fault=%u", (unsigned)shared()->ulp_state, (unsigned)shared()->ulp_fault);
        ulp_safety_stop();
        return false;
    }

    shared()->magic = ULP_MAGIC;
    __sync_synchronize();

    if (!wait_for_state(ULP_STATE_READY, 100)) {
        ESP_LOGE("ulp_safety", "READY wait failed state=%u fault=%u", (unsigned)shared()->ulp_state, (unsigned)shared()->ulp_fault);
        ulp_safety_stop();
        return false;
    }

    return true;
}

bool ulp_safety_arm() {
    if (!s_initialized || shared()->ulp_state == ULP_STATE_FAULT) {
        ESP_LOGE("ulp_safety", "ARM blocked state=%u fault=%u", (unsigned)shared()->ulp_state, (unsigned)shared()->ulp_fault);
        return false;
    }

    shared()->arm = 1;
    __sync_synchronize();

    if (!wait_for_state(ULP_STATE_RUNNING, 100)) {
        ESP_LOGE("ulp_safety", "RUNNING wait failed state=%u fault=%u", (unsigned)shared()->ulp_state, (unsigned)shared()->ulp_fault);
        return false;
    }

    uint32_t pin = rtc_gpio_get_level((gpio_num_t)ULP_SAFETY_PIN);
    if (!pin) {
        ESP_LOGE("ulp_safety", "RUN_EN pin low state=%u fault=%u", (unsigned)shared()->ulp_state, (unsigned)shared()->ulp_fault);
        return false;
    }
    return true;
}

void ulp_safety_disarm() {
    if (!s_initialized) {
        return;
    }

    shared()->arm = 0;
    __sync_synchronize();
    rtc_gpio_set_level((gpio_num_t)ULP_SAFETY_PIN, 0);
}

void ulp_safety_stop() {
    if (!s_initialized) {
        return;
    }

    shared()->arm = 0;
    __sync_synchronize();
    rtc_gpio_set_level((gpio_num_t)ULP_SAFETY_PIN, 0);
    halt_lp_core();
    s_initialized = false;
}

bool ulp_safety_ok() {
    return s_initialized && shared()->ulp_state == ULP_STATE_RUNNING && shared()->ulp_fault == ULP_FAULT_NONE;
}

bool ulp_safety_faulted() {
    return s_initialized && shared()->ulp_state == ULP_STATE_FAULT && shared()->ulp_fault != ULP_FAULT_NONE;
}

uint32_t ulp_safety_fault() {
    return shared()->ulp_fault;
}

const char* ulp_safety_fault_name() {
    switch (shared()->ulp_fault) {
        case ULP_FAULT_CLOCK:
            return "clock fault";
        case ULP_FAULT_REFILL:
            return "refill timeout";
        case ULP_FAULT_NONE:
            return "none";
        default:
            return "unknown";
    }
}
