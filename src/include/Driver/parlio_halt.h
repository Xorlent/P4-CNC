// Copyright (c) 2026 - FluidNC contributors
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#pragma once

#include <stdint.h>

#if defined(CONFIG_IDF_TARGET_ESP32P4)

// Begin a flash session.  Callable from any task; the motion abort runs on the
// protocol task when needed.  When haltIfMoving is false, an active motion
// state rejects the session without touching the engine.  Returns false if the
// session could not be acquired, in which case parlio_flash_end() must not be
// called.
bool parlio_flash_begin(bool haltIfMoving);
bool parlio_flash_begin();

// End one flash session; the engine remains halted.
void parlio_flash_end();

// Stop the PARLIO stream at the next word boundary, drain the prefilled ring,
// disarm the ULP, and pause TX.  Must be called from task context before
// Stepper state is cleared or a new generation is prepared.  Returns false on
// timeout; the engine is left paused and faulted so new motion is refused.
bool parlio_stop_and_drain(uint32_t timeout_ms);

// Wait, without stopping or clearing anything, until the active DMA ring and
// refill callback have physically drained.  Task context only.  Returns false
// and latches a fault on timeout.
bool parlio_wait_for_drain(uint32_t timeout_ms);

// Drive step outputs to their final inactive levels while the drivers are
// still disabled.  Called after Axes::init() has registered inversions.
void parlio_prepare_step_outputs();


// Clear a completed halt after the engine is idle and drained.  A new motion
// start also clears it once the flash session has ended.
bool parlio_reset_after_halt();

#endif
