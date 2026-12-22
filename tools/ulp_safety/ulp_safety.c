#include <stdint.h>
#include <stdbool.h>

#include "soc/soc.h"
#include "soc/lp_clkrst_struct.h"
#include "ulp_lp_core_gpio.h"
#include "ulp_lp_core_utils.h"

#include "../../src/esp32/esp32p4/ulp_safety_shared.h"

static volatile ulp_shared_t* const sh = (volatile ulp_shared_t*)ULP_SHARED_ADDR;
static bool run_en_state;

static inline void memory_fence(void) {
    __sync_synchronize();
}

static inline void set_run_en(bool on) {
    if (on == run_en_state) {
        return;
    }
    run_en_state = on;
    ulp_lp_core_gpio_set_level((lp_io_num_t)ULP_SAFETY_PIN, on ? 1 : 0);
}

static void safe_off(uint32_t fault) {
    sh->ulp_fault = fault;
    sh->ulp_state = ULP_STATE_FAULT;
    memory_fence();
    set_run_en(false);
}

int main(void) {
    uint32_t state = ULP_STATE_BOOT;
    uint32_t last_seq = 0;
    uint32_t last_time = 0;

    sh->ulp_state = ULP_STATE_BOOT;
    sh->ulp_fault = ULP_FAULT_NONE;

    ulp_lp_core_gpio_init((lp_io_num_t)ULP_SAFETY_PIN);
    ulp_lp_core_gpio_output_enable((lp_io_num_t)ULP_SAFETY_PIN);
    ulp_lp_core_gpio_set_level((lp_io_num_t)ULP_SAFETY_PIN, 0);
    run_en_state = false;

    if (LP_AON_CLKRST.lp_clk_conf.fast_clk_sel != 1) {
        safe_off(ULP_FAULT_CLOCK);
        state = ULP_STATE_FAULT;
    }

    for (;;) {
        uint32_t now = ulp_lp_core_get_cpu_cycles();

        if (state == ULP_STATE_BOOT) {
            set_run_en(false);
            if (sh->magic == ULP_MAGIC) {
                state = ULP_STATE_READY;
                sh->ulp_state = state;
            }
            continue;
        }

        if (state == ULP_STATE_READY) {
            set_run_en(false);
            if (sh->arm) {
                last_seq = sh->refill_seq;
                last_time = now;
                set_run_en(true);
                state = ULP_STATE_RUNNING;
                sh->ulp_state = state;
            }
            continue;
        }

        if (state == ULP_STATE_RUNNING) {
            if (!sh->arm) {
                state = ULP_STATE_READY;
                sh->ulp_state = state;
                set_run_en(false);
                continue;
            }

            if (sh->refill_seq != last_seq) {
                last_seq = sh->refill_seq;
                last_time = now;
            } else if ((uint32_t)(now - last_time) > ULP_REFILL_TIMEOUT_CYCLES) {
                safe_off(ULP_FAULT_REFILL);
                state = ULP_STATE_FAULT;
                continue;
            }

            set_run_en(true);
            continue;
        }

        set_run_en(false);
    }
}
