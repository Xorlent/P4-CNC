#include <stdint.h>

extern const uint8_t ulp_watchdog_bin_start[] asm("_binary_ulp_watchdog_bin_start");
extern const uint8_t ulp_watchdog_bin_end[] asm("_binary_ulp_watchdog_bin_end");

void app_main(void) {
    (void)ulp_watchdog_bin_start;
    (void)ulp_watchdog_bin_end;
}
