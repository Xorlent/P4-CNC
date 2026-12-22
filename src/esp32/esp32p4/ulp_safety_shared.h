#pragma once

#include <stdint.h>

// Fixed LP SRAM layout in the free RTC heap region.
#define ULP_LP_SRAM_BASE 0x50108000u
#define ULP_SHARED_ADDR 0x5010a000u
#define ULP_BINARY_ADDR 0x5010a100u
#define ULP_RESET_VECTOR 0x5010a180u
#define ULP_RESERVE_BYTES 8192u

// Rebuild the ULP binary (tools/ulp_safety) after changing this pin.
#ifndef ULP_SAFETY_PIN
#define ULP_SAFETY_PIN 13
#endif

#define ULP_MAGIC 0x554C5031u
#define ULP_REFILL_TIMEOUT_US 448u
#define ULP_REFILL_TIMEOUT_CYCLES (ULP_REFILL_TIMEOUT_US * 40u)

enum {
    ULP_STATE_BOOT = 0,
    ULP_STATE_READY = 1,
    ULP_STATE_RUNNING = 2,
    ULP_STATE_FAULT = 3,
};

enum {
    ULP_FAULT_NONE = 0,
    ULP_FAULT_CLOCK = 1,
    ULP_FAULT_REFILL = 2,
};

typedef struct {
    volatile uint32_t magic;
    volatile uint32_t arm;
    volatile uint32_t refill_seq;
    volatile uint32_t ulp_state;
    volatile uint32_t ulp_fault;
} ulp_shared_t;

#if defined(__cplusplus)
static_assert(sizeof(ulp_shared_t) == 20, "ulp_shared_t size");
#else
_Static_assert(sizeof(ulp_shared_t) == 20, "ulp_shared_t size");
#endif
