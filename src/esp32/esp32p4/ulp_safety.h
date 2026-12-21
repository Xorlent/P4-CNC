#pragma once

#include <stdint.h>

#include "esp_attr.h"
#include "ulp_safety_shared.h"

bool ulp_safety_start();
void ulp_safety_stop();
bool ulp_safety_arm();
void ulp_safety_disarm();
bool ulp_safety_ok();
bool ulp_safety_faulted();
uint32_t ulp_safety_fault();
const char* ulp_safety_fault_name();

static inline void IRAM_ATTR ulp_safety_refill() {
    volatile uint32_t* seq = &((volatile ulp_shared_t*)ULP_SHARED_ADDR)->refill_seq;
    *seq = *seq + 1;
}
