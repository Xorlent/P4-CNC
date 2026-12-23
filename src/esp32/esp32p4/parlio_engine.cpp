// Copyright (c) 2026 - FluidNC contributors
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

// Stepping engine that uses the ESP32-P4 PARLIO peripheral to shift a 16-bit
// word stream.  A circular GDMA ring keeps the TX unit fed, and the DMA EOF
// callback runs pulse_func at each step boundary.

#include "Platform.h"
#include "GCode.h"
#include "Machine/MachineConfig.h"
#include "MotionControl.h"
#include "Protocol.h"
#include "System.h"

#include "Driver/delay_usecs.h"
#include "Driver/fluidnc_gpio.h"
#include "Driver/parlio_halt.h"
#include "Driver/step_engine.h"
#include "Stepper.h"
#include "ulp_safety.h"
#include "Spindles/Spindle.h"

#include <Arduino.h>
#include <freertos/task.h>
#include <driver/gpio.h>
#include <driver/rtc_io.h>
#include <esp_attr.h>
#include <esp_timer.h>
#include <esp_cache.h>
#include <esp_clk_tree.h>
#include <esp_err.h>
#include <esp_idf_version.h>
#include <esp_private/gdma.h>
#include <esp32p4/rom/cache.h>
#include <esp_private/gdma_link.h>
#include <esp_private/periph_ctrl.h>
#include <esp_rom_gpio.h>
#include <hal/cache_ll.h>
#include <hal/parlio_ll.h>
#include <soc/ext_mem_defs.h>
#include <soc/gpio_sig_map.h>
#include <soc/parlio_periph.h>

namespace {

constexpr size_t CHUNK_WORDS = 64;
constexpr size_t CHUNK_COUNT = 8;
constexpr size_t RING_WORDS  = CHUNK_WORDS * CHUNK_COUNT;
constexpr size_t CHUNK_BYTES = CHUNK_WORDS * sizeof(uint16_t);

constexpr uint32_t HALT_MARGIN_US = 5000;
constexpr uint32_t HALT_MAX_US    = 80000;
constexpr uint32_t ABORT_MAX_US   = 20000;

// The engine runs a continuous 16-bit PARLIO stream.  A data-length EOF must
// never match, so use a legal multiple-of-8 value that cannot equal a
// 16-bit word count.  The previous 0x01 value matched IDF's internal loop
// workaround but violated the HAL multiple-of-8 contract.
constexpr uint32_t TX_FRAME_BITS = 8;

// Static L2MEM ring.  The CPU uses the non-cacheable alias so the refill ISR
// never needs cache maintenance.
alignas(64) uint16_t ring_storage[RING_WORDS];

gdma_channel_handle_t  dma   = nullptr;
gdma_link_list_handle_t link = nullptr;
uintptr_t              head  = 0;
uint16_t*              ring_dma = ring_storage;
uint16_t*              ring_cpu = nullptr;
size_t                 ring_align  = 4;
bool                   dma_started = false;
bool                   tx_paused   = false;

uint32_t pulse_words      = 4;
uint32_t dir_words        = 0;
uint32_t step_invert_mask = 0;
uint32_t step_pin_mask    = 0;

// Cached at init; avoids a config lookup on every direction change.
uint32_t data_pin_mask = 0;

uint32_t delay_words        = 1000;
uint32_t next_ticks         = 1000;
uint32_t dir_mask           = 0;
volatile uint32_t idle_word = 0;
uint32_t pulse_data         = 0;

static void IRAM_ATTR updateIdleWord(uint32_t value) {
    if (idle_word != value) {
        idle_word = value;
        parlio_ll_tx_set_idle_data_value(&PARL_IO, value);
    }
}
uint32_t remaining_dir   = 0;
uint32_t remaining_pulse = 0;
uint32_t remaining_delay = 0;

volatile bool     running          = false;
volatile bool     start_pending    = false;
volatile bool     motion_starting  = false;
volatile bool     stop_requested   = false;
bool              end_after_words = false;
volatile bool     stream_done     = false;
volatile uint32_t flash_sessions  = 0;
bool              flash_ready     = false;
volatile bool     halt_active     = false;
uint8_t           refill_chunk    = 0;
uint8_t           drain_remaining = 0;

// Set for the entire refill callback.  A task that observes this false while
// holding mux has excluded the callback and proven that it has returned.
volatile bool refill_active      = false;
volatile bool reset_in_progress  = false;
bool          step_pins_detached    = false;




bool (*pulse_cb)(void) = nullptr;

enum class ParlioFault : uint8_t {
    None,
    FlashDuringMotion,
    HaltTimeout,
    StopTimeout,
};

volatile ParlioFault fault = ParlioFault::None;

void resetGenerator();

portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;

// Wait for an ISR-updated flag from a task with a bounded timeout.
static bool waitForFlag(volatile bool* flag, bool value, uint32_t start_ms, uint32_t timeout_ms) {
    while (*flag != value) {
        if ((uint32_t)(millis() - start_ms) >= timeout_ms) {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    return true;
}

volatile bool halt_abort_done = false;

static void haltAbort(void*) {
    // Stop the spindle before sys.abort() makes Spindle::stop() a no-op.
    if (spindle) {
        spindle->stop();
    }
    mc_critical(ExecAlarm::AbortCycle);
    sys.set_abort(true);
    plan_reset();
    plan_sync_position();
    gc_sync_position();
    halt_abort_done = true;
}

static const ArgEvent haltAbortEvent{ haltAbort };

static void abortMotionFromTask() {
    if (protocol_is_current_task()) {
        haltAbort(nullptr);
    } else {
        protocol_send_event(&haltAbortEvent, nullptr);
    }
}

static bool requestHaltAbort(uint32_t timeout_ms) {
    if (protocol_is_current_task()) {
        haltAbort(nullptr);
        return true;
    }
    halt_abort_done = false;
    protocol_send_event(&haltAbortEvent, nullptr);
    return waitForFlag(&halt_abort_done, true, millis(), timeout_ms);
}

static uint32_t haltTimeoutUs() {
    portENTER_CRITICAL(&mux);
    uint32_t words = delay_words;
    portEXIT_CRITICAL(&mux);

    uint32_t timeout_us = words + RING_WORDS + HALT_MARGIN_US;
    return timeout_us > HALT_MAX_US ? HALT_MAX_US : timeout_us;
}

static void failFlashSession() {
    portENTER_CRITICAL(&mux);
    flash_sessions = 0;
    flash_ready    = false;
    portEXIT_CRITICAL(&mux);
}

// Stop at the next step boundary, drain the ring, stop the spindle, and
// abort the active job.  With haltIfMoving false, an active motion state
// rejects the session without touching the engine.
static bool beginFlash(bool haltIfMoving) {
    uint32_t start_ms   = millis();
    uint32_t timeout_ms = (haltTimeoutUs() + 999) / 1000;

    // Join a session that has already halted, or claim a new one and snapshot
    // the engine state in the same critical section.
    bool active        = false;
    bool pending_start = false;
    for (;;) {
        portENTER_CRITICAL(&mux);
        if (flash_sessions == 0) {
            flash_sessions = 1;
            if (start_pending) {
                start_pending = false;
                pending_start = true;
            }
            if (running) {
                active = true;
            }
            if (haltIfMoving && (active || pending_start)) {
                halt_active = true;
                fault       = ParlioFault::FlashDuringMotion;
                if (active) {
                    stop_requested = true;
                } else {
                    stream_done = true;
                }
            }
            portEXIT_CRITICAL(&mux);
            break;
        }
        if (flash_ready) {
            flash_sessions = flash_sessions + 1;
            portEXIT_CRITICAL(&mux);
            return true;
        }
        portEXIT_CRITICAL(&mux);
        if ((uint32_t)(millis() - start_ms) >= timeout_ms) {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }

    if (!haltIfMoving && (active || pending_start || inMotionState())) {
        failFlashSession();
        return false;
    }

    if (active) {
        if (!waitForFlag(&stream_done, true, start_ms, timeout_ms)) {
            fault = ParlioFault::HaltTimeout;
            if (spindle) {
                spindle->stop();
            }
            log_error("PARLIO flash halt timed out waiting for stream_done");
            failFlashSession();
            abortMotionFromTask();
            return false;
        }

        if (spindle) {
            spindle->stop();
        }

        // A slow spindle stop must not consume the ring-drain timeout.
        uint32_t drain_start_ms = millis();
        if (!waitForFlag(&running, false, drain_start_ms, timeout_ms)) {
            fault = ParlioFault::HaltTimeout;
            log_error("PARLIO flash halt timed out waiting for the ring drain");
            failFlashSession();
            abortMotionFromTask();
            return false;
        }
    } else if (pending_start && spindle) {
        spindle->stop();
    }

    if (active || pending_start) {
        if (!requestHaltAbort((ABORT_MAX_US + 999) / 1000)) {
            fault = ParlioFault::HaltTimeout;
            log_error("PARLIO flash halt timed out aborting the job");
            failFlashSession();
            return false;
        }
        log_error((active ? "PARLIO flash halt aborted the active job" : "PARLIO flash blocked a pending motion start"));
    }

    portENTER_CRITICAL(&mux);
    flash_ready = true;
    portEXIT_CRITICAL(&mux);
    return true;
}

static bool beginFlashWithUlp(bool haltIfMoving) {
    if (!beginFlash(haltIfMoving)) {
        return false;
    }
    portENTER_CRITICAL(&mux);
    bool first = flash_sessions == 1;
    portEXIT_CRITICAL(&mux);
    if (first) {
        ulp_safety_disarm();
    }
    return true;
}

int IRAM_ATTR bitForPin(pinnum_t pin) {
    if (pin < 0 || pin >= ParlioBus::NUM_DATA_PINS || !(data_pin_mask & (1UL << pin))) {
        return -1;
    }
    return (int)pin;
}

static inline IRAM_ATTR void syncChunk() {
    asm volatile("fence rw, rw" ::: "memory");
}

static inline IRAM_ATTR void idleChunk(uint8_t index) {
    uint16_t* dst = ring_cpu + (size_t)index * CHUNK_WORDS;
    uint16_t  v   = (uint16_t)idle_word;
    for (size_t i = 0; i < CHUNK_WORDS; ++i) {
        dst[i] = v;
    }
    syncChunk();
}

static inline IRAM_ATTR void fillChunk(uint8_t index) {
    uint16_t* dst = ring_cpu + (size_t)index * CHUNK_WORDS;

    uint32_t idle      = idle_word;
    uint32_t pdata     = pulse_data;
    uint32_t rdir      = remaining_dir;
    uint32_t rpulse    = remaining_pulse;
    uint32_t rdelay    = remaining_delay;
    size_t   i         = 0;

    while (i < CHUNK_WORDS) {
        if (rdir) {
            dst[i++] = (uint16_t)idle;
            --rdir;
            continue;
        }
        if (rpulse) {
            dst[i++] = (uint16_t)pdata;
            --rpulse;
            continue;
        }
        if (rdelay) {
            dst[i++] = (uint16_t)idle;
            --rdelay;
            continue;
        }

        if (end_after_words || stop_requested) {
            remaining_dir   = 0;
            remaining_pulse = 0;
            remaining_delay = 0;
            while (i < CHUNK_WORDS) {
                dst[i++] = (uint16_t)idle;
            }
            stream_done     = true;
            drain_remaining = CHUNK_COUNT;
            syncChunk();
            return;
        }

        // pulse_func can return false after setting the final step bits.
        // Emit those bits, then stop.
        uint32_t old_idle = idle;
        pulse_data        = old_idle;
        bool more         = pulse_cb ? pulse_cb() : false;

        pdata  = pulse_data;
        idle   = idle_word;
        uint32_t delay  = delay_words;
        // Only a change on a step pin is a step.  A direction-only change
        // must not cause a pulse word to be emitted.
        bool is_step     = ((pdata ^ idle) & step_pin_mask) != 0;
        bool dir_changed = ((old_idle ^ idle) & data_pin_mask) != 0;

        // Direction setup time is needed only after a direction edge.  Emit
        // the new direction during dir_words without shortening the interval
        // between consecutive step pulses.
        rdir   = dir_changed ? dir_words : 0;
        rpulse = is_step ? pulse_words : 0;
        rdelay = is_step ? ((delay > rpulse) ? (delay - rpulse) : 0) : delay;

        if (!more) {
            end_after_words = true;
        }
    }

    pulse_data      = pdata;
    remaining_dir   = rdir;
    remaining_pulse = rpulse;
    remaining_delay = rdelay;
    updateIdleWord(idle);
    syncChunk();
}

bool IRAM_ATTR onDmaEof(gdma_channel_handle_t chan, gdma_event_data_t* ev, void* ctx) {
    (void)chan;
    (void)ev;
    (void)ctx;

    portENTER_CRITICAL_ISR(&mux);
    refill_active = true;




    uint8_t idx   = refill_chunk;
    refill_chunk  = (uint8_t)((idx + 1) % CHUNK_COUNT);

    // A motion armed by start_timer() starts at the next chunk boundary, so
    // the direction pins hold their previous levels until the first step word.
    if (start_pending && !running) {
        start_pending = false;
        if (fault == ParlioFault::None && !flash_sessions && !halt_active) {
            stop_requested = false;
            resetGenerator();
            running = true;
        }
    }

    if (!running) {
        idleChunk(idx);
    } else if (stream_done) {
        idleChunk(idx);
        if (drain_remaining > 0) {
            drain_remaining = drain_remaining - 1;
        }
        if (drain_remaining == 0) {
            running = false;
            if (Stepper::cycleStopPending()) {
                // The final step words and the entire prefetched ring have
                // now been consumed.  Report cycle completion only here.
                Stepper::clearCycleStopPending();
                protocol_send_event_from_ISR(&cycleStopEvent);
            }
        }
    } else {
        fillChunk(idx);
    }

    ulp_safety_refill();


    refill_active = false;
    portEXIT_CRITICAL_ISR(&mux);

    return false;
}

bool initParlio() {
    PERIPH_RCC_ATOMIC() {
        parlio_ll_enable_bus_clock(0, true);
        parlio_ll_reset_register(0);
    }

    PERIPH_RCC_ATOMIC() {
        parlio_ll_tx_reset_clock(&PARL_IO);
    }
    parlio_ll_tx_reset_fifo(&PARL_IO);
    PERIPH_RCC_ATOMIC() {
        parlio_ll_tx_enable_clock(&PARL_IO, false);
    }

    parlio_ll_tx_enable_clock_gating(&PARL_IO, false);
    parlio_ll_tx_set_bus_width(&PARL_IO, 16);
    parlio_ll_tx_set_bit_pack_order(&PARL_IO, PARLIO_BIT_PACK_ORDER_LSB);
    // IDF 5.5.5 renamed the TX edge helper. Both forms select the same
    // non-inverted rising-edge clock (the old POS value became the new POS
    // enum value 0).
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 5, 5)
    parlio_ll_tx_set_shift_clock_edge(&PARL_IO, PARLIO_SHIFT_EDGE_POS);
#else
    parlio_ll_tx_set_sample_clock_edge(&PARL_IO, PARLIO_SAMPLE_EDGE_POS);
#endif
    if (!parlio_ll_tx_set_valid_delay(&PARL_IO, 0, 0)) {
        log_error("PARLIO valid delay unsupported");
        return false;
    }

    uint32_t src_hz = 0;
    if (esp_clk_tree_src_get_freq_hz((soc_module_clk_t)PARLIO_CLK_SRC_PLL_F160M,
                                     ESP_CLK_TREE_SRC_FREQ_PRECISION_CACHED,
                                     &src_hz) != ESP_OK ||
        src_hz == 0) {
        src_hz = 160000000;
    }

    uint32_t integer = (src_hz + STEPPING_FREQUENCY / 2) / STEPPING_FREQUENCY;
    if (integer < 1) {
        integer = 1;
    }
    if (integer > PARLIO_LL_TX_MAX_CLK_INT_DIV) {
        log_error("PARLIO clock divider too large");
        return false;
    }

    hal_utils_clk_div_t div = {};
    div.integer            = integer;

    PERIPH_RCC_ATOMIC() {
        parlio_ll_tx_enable_clock(&PARL_IO, true);
        parlio_ll_tx_set_clock_source(&PARL_IO, PARLIO_CLK_SRC_PLL_F160M);
        parlio_ll_tx_set_clock_div(&PARL_IO, &div);
    }
    return true;
}

bool initDma() {
    gdma_channel_alloc_config_t chan_cfg = {};
    chan_cfg.direction                   = GDMA_CHANNEL_DIRECTION_TX;

    esp_err_t err = gdma_new_axi_channel(&chan_cfg, &dma);
    if (err != ESP_OK) {
        dma = nullptr;
        log_error("PARLIO GDMA channel alloc failed");
        return false;
    }

    err = gdma_connect(dma, GDMA_MAKE_TRIGGER(GDMA_TRIG_PERIPH_PARLIO, 0));
    if (err != ESP_OK) {
        log_error("PARLIO GDMA connect failed");
        return false;
    }

    gdma_strategy_config_t strat = {};
    strat.owner_check            = false;
    strat.auto_update_desc       = false;
    strat.eof_till_data_popped   = true;
    if (gdma_apply_strategy(dma, &strat) != ESP_OK) {
        log_error("PARLIO GDMA strategy failed");
        return false;
    }

    gdma_transfer_config_t xfer = {};
    xfer.max_data_burst_size    = 32;
    xfer.access_ext_mem         = false;
    if (gdma_config_transfer(dma, &xfer) != ESP_OK) {
        log_error("PARLIO GDMA transfer config failed");
        return false;
    }

    size_t int_align = 0;
    size_t ext_align = 0;
    if (gdma_get_alignment_constraints(dma, &int_align, &ext_align) != ESP_OK || int_align == 0) {
        log_error("PARLIO GDMA alignment query failed");
        return false;
    }
    if (int_align < 64) {
        int_align = 64;
    }
    if (CHUNK_BYTES % int_align != 0) {
        log_error("PARLIO GDMA chunk alignment mismatch");
        return false;
    }
    if (int_align > alignof(ring_storage)) {
        log_error("PARLIO GDMA alignment exceeds static ring alignment");
        return false;
    }
    ring_align = int_align;

    uintptr_t ring_addr = (uintptr_t)ring_storage;
    if (ring_addr < SOC_IRAM0_ADDRESS_LOW || ring_addr >= SOC_IRAM0_ADDRESS_HIGH) {
        log_error("PARLIO ring is not in L2MEM");
        return false;
    }
    ring_dma = ring_storage;
    ring_cpu = (uint16_t*)CACHE_LL_L2MEM_NON_CACHE_ADDR(ring_dma);

    gdma_link_list_config_t link_cfg = {};
    link_cfg.num_items               = CHUNK_COUNT;
    link_cfg.item_alignment          = 8;
    link_cfg.flags.items_in_ext_mem  = 0;
    link_cfg.flags.check_owner       = 0;
    if (gdma_new_link_list(&link_cfg, &link) != ESP_OK) {
        link = nullptr;
        log_error("PARLIO GDMA link alloc failed");
        return false;
    }

    gdma_buffer_mount_config_t mounts[CHUNK_COUNT] = {};
    for (size_t i = 0; i < CHUNK_COUNT; ++i) {
        mounts[i].buffer           = ring_dma + i * CHUNK_WORDS;
        mounts[i].buffer_alignment = ring_align;
        mounts[i].length           = CHUNK_BYTES;
        mounts[i].flags.mark_eof   = 1;
        mounts[i].flags.mark_final = GDMA_FINAL_LINK_TO_DEFAULT;
    }
    mounts[CHUNK_COUNT - 1].flags.mark_final = GDMA_FINAL_LINK_TO_START;
    if (gdma_link_mount_buffers(link, 0, mounts, CHUNK_COUNT, nullptr) != ESP_OK) {
        log_error("PARLIO GDMA mount failed");
        return false;
    }

    for (size_t i = 0; i < CHUNK_COUNT; ++i) {
        gdma_link_set_owner(link, (int)i, GDMA_LLI_OWNER_DMA);
    }

    head = gdma_link_get_head_addr(link);
    if (head == 0) {
        log_error("PARLIO GDMA head address failed");
        return false;
    }

    gdma_tx_event_callbacks_t cbs = {};
    cbs.on_trans_eof              = onDmaEof;
    if (gdma_register_tx_event_callbacks(dma, &cbs, nullptr) != ESP_OK) {
        log_error("PARLIO GDMA callback register failed");
        return false;
    }

    // Flush any dirty boot-time cache lines before the CPU starts using the
    // non-cacheable alias.
    if (esp_cache_msync(ring_dma, sizeof(ring_storage),
                        ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_INVALIDATE) != ESP_OK) {
        log_error("PARLIO ring cache init failed");
        return false;
    }

    return true;
}

static gpio_drive_cap_t driveCapability(int32_t drive_ma) {
    switch (drive_ma) {
        case 5:
            return GPIO_DRIVE_CAP_0;
        case 10:
            return GPIO_DRIVE_CAP_1;
        case 20:
            return GPIO_DRIVE_CAP_2;
        case 40:
            return GPIO_DRIVE_CAP_3;
        default:
            // Should be unreachable. ParlioBus::group() accepts only 5, 10, 20 or 40.
            return GPIO_DRIVE_CAP_1;
    }
}

void routePins() {
    // Keep the idle level steady while the pads switch to PARLIO.
    parlio_ll_tx_set_idle_data_value(&PARL_IO, idle_word);

    auto bus = config->_parlio;
    auto drive = driveCapability(bus->_drive_ma);
    log_info("PARLIO drive " << bus->_drive_ma << " mA");

    pinMode(bus->_clk_native, OUTPUT);
    if (gpio_set_drive_capability((gpio_num_t)bus->_clk_native, drive) != ESP_OK) {
        log_error("PARLIO clk drive capability failed");
    }
    digitalWrite(bus->_clk_native, LOW);
    esp_rom_gpio_connect_out_signal((uint32_t)bus->_clk_native,
                                    parlio_periph_signals.groups[0].tx_units[0].clk_out_sig,
                                    false,
                                    false);

    for (int i = 0; i < ParlioBus::NUM_DATA_PINS; ++i) {
        if (!bus->_data_defined[i]) {
            continue;
        }
        int pin = bus->_data_native[i];
        pinMode(pin, OUTPUT);
        if (gpio_set_drive_capability((gpio_num_t)pin, drive) != ESP_OK) {
            log_error("PARLIO data drive capability failed for pin " << pin);
        }
        digitalWrite(pin, LOW);
        esp_rom_gpio_connect_out_signal((uint32_t)pin, parlio_periph_signals.groups[0].tx_units[0].data_sigs[i], false, false);
        gpio_input_enable((gpio_num_t)pin);
    }
    step_pins_detached = false;
}

// Force step pins to their inactive level after a hard stop.  Clearing
// tx_start alone does not stop an active PARLIO TX unit, and stopping
// mid-pulse can leave a step pin asserted.  The pins are reattached to PARLIO
// by startHardware().
void detachStepPins() {
    if (step_pins_detached || !config || !config->_parlio) {
        return;
    }
    auto bus = config->_parlio;
    for (int i = 0; i < ParlioBus::NUM_DATA_PINS; ++i) {
        if (!(step_pin_mask & (1UL << i)) || !bus->_data_defined[i]) {
            continue;
        }
        int pin  = bus->_data_native[i];
        int idle = (step_invert_mask & (1UL << i)) ? 1 : 0;
        esp_rom_gpio_connect_out_signal((uint32_t)pin, SIG_GPIO_OUT_IDX, false, false);
        gpio_set_level((gpio_num_t)pin, idle);
    }
    step_pins_detached = true;
}

void attachStepPins() {
    if (!step_pins_detached || !config || !config->_parlio) {
        return;
    }
    auto bus = config->_parlio;
    for (int i = 0; i < ParlioBus::NUM_DATA_PINS; ++i) {
        if (!(step_pin_mask & (1UL << i)) || !bus->_data_defined[i]) {
            continue;
        }
        int pin = bus->_data_native[i];
        esp_rom_gpio_connect_out_signal((uint32_t)pin, parlio_periph_signals.groups[0].tx_units[0].data_sigs[i], false, false);
    }
    step_pins_detached = false;
}

void prepareStepOutputsImpl() {
    idle_word = dir_mask | step_invert_mask;
    parlio_ll_tx_set_idle_data_value(&PARL_IO, idle_word);

    // If the engine is already running, its ring should already be idle and
    // the pins must stay attached.  Otherwise detach only the step pins and
    // drive each to its final inactive level before the drivers are enabled.
    if (!dma_started) {
        detachStepPins();
    }
}

bool startHardware(uint32_t idle_level) {
    if (dma_started) {
        return true;
    }
    if (!dma) {
        return false;
    }

    attachStepPins();

    // Follow the IDF PARLIO TX start sequence: reset the TX clock domain,
    // keep the output clock off while the FIFO is reset and configured, start
    // DMA, wait until the FIFO is ready, then make a fresh tx_start edge.
    PERIPH_RCC_ATOMIC() {
        parlio_ll_tx_enable_clock(&PARL_IO, false);
    }
    PERIPH_RCC_ATOMIC() {
        parlio_ll_tx_reset_clock(&PARL_IO);
    }
    parlio_ll_tx_reset_fifo(&PARL_IO);
    parlio_ll_tx_set_idle_data_value(&PARL_IO, idle_level);
    parlio_ll_tx_set_eof_condition(&PARL_IO, PARLIO_LL_TX_EOF_COND_DATA_LEN);
    parlio_ll_tx_set_trans_bit_len(&PARL_IO, TX_FRAME_BITS);

    // DMA restarts at chunk zero.  Clear the whole ring before it is clocked
    // out again, and align the refill cursor with the DMA head.  Otherwise the
    // first prefetched chunks after a hard stop could be old step data.
    idle_word = idle_level;
    for (size_t i = 0; i < CHUNK_COUNT; ++i) {
        idleChunk((uint8_t)i);
    }
    refill_chunk    = 0;
    drain_remaining = 0;
    stream_done     = false;

    esp_err_t err = gdma_start(dma, head);
    if (err != ESP_OK) {
        log_error("PARLIO GDMA start failed");
        return false;
    }
    dma_started = true;
    uint32_t guard = 200000;
    while (!parlio_ll_tx_is_ready(&PARL_IO) && --guard) {
    }
    if (guard == 0) {
        log_error("PARLIO FIFO not ready");
        gdma_stop(dma);
        gdma_reset(dma);
        dma_started = false;
        return false;
    }
    parlio_ll_tx_start(&PARL_IO, true);
    PERIPH_RCC_ATOMIC() {
        parlio_ll_tx_enable_clock(&PARL_IO, true);
    }
    tx_paused = false;
    return true;
}

// Real PARLIO stop.  This mirrors the IDF parlio_tx_unit_disable() sequence.
// tx_start=false is only register cleanup after the clock and GDMA have
// already been stopped, never the mechanism that stops an active stream.
bool stopHardware() {
    bool ok = true;

    PERIPH_RCC_ATOMIC() {
        parlio_ll_tx_enable_clock(&PARL_IO, false);
    }
    PERIPH_RCC_ATOMIC() {
        parlio_ll_tx_reset_clock(&PARL_IO);
    }

    if (dma_started && dma) {
        if (gdma_stop(dma) != ESP_OK) {
            ok = false;
        }
        if (gdma_reset(dma) != ESP_OK) {
            ok = false;
        }
    }

    parlio_ll_tx_reset_fifo(&PARL_IO);
    parlio_ll_tx_start(&PARL_IO, false);
    parlio_ll_enable_interrupt(&PARL_IO, PARLIO_LL_EVENT_TX_MASK, false);
    dma_started = false;
    tx_paused   = true;

    detachStepPins();

    return ok;
}

void IRAM_ATTR resetGenerator() {
    uint32_t min_ticks = 2 * pulse_words;
    delay_words        = next_ticks;
    if (delay_words < min_ticks) {
        delay_words = min_ticks;
    }
    next_ticks      = delay_words;
    remaining_dir   = 0;
    remaining_pulse = 0;
    remaining_delay = 0;
    end_after_words = false;
    stream_done     = false;
    // refill_chunk tracks the DMA ring position; do not reset it here.
    drain_remaining = 0;
    idle_word       = dir_mask | step_invert_mask;
    pulse_data      = idle_word;
}

uint32_t init_engine(uint32_t dir_delay_us, uint32_t pulse_delay_us, uint32_t& frequency, bool (*fn)(void)) {
    frequency = STEPPING_FREQUENCY;
    if (dma) {
        stopHardware();
    }
    ulp_safety_stop();

    dma_started     = false;
    tx_paused       = false;
    running         = false;
    start_pending   = false;
    motion_starting = false;
    stop_requested  = false;
    stream_done    = false;
    drain_remaining = 0;
    refill_active   = false;
    reset_in_progress = false;
    step_pins_detached    = false;

    if (!config->_parlio) {
        log_config_error("PARLIO bus is not configured");
        return 0;
    }

    data_pin_mask = 0;
    for (int i = 0; i < ParlioBus::NUM_DATA_PINS; ++i) {
        if (config->_parlio->_data_defined[i]) {
            data_pin_mask |= (1UL << i);
        }
    }

    pulse_words = pulse_delay_us ? pulse_delay_us : 1;
    dir_words   = dir_delay_us;
    next_ticks  = 2 * pulse_words;
    pulse_cb    = fn;

    if (!initParlio() || !initDma()) {
        return 0;
    }
    routePins();

    idle_word  = dir_mask | step_invert_mask;
    pulse_data = idle_word;
    for (size_t i = 0; i < CHUNK_COUNT; ++i) {
        idleChunk((uint8_t)i);
    }

    if (!ulp_safety_start()) {
        log_error("ULP safety watchdog failed to start, fault " << ulp_safety_fault());
        return 0;
    }

    log_info("ULP safety watchdog ready");

    return pulse_words;
}

uint32_t init_step_pin(pinnum_t pin, bool inverted) {
    int bit = bitForPin(pin);
    if (bit < 0) {
        log_config_error("Step pin " << pin << " is not on the PARLIO data bus");
        return INVALID_PINNUM;
    }

    if (inverted) {
        step_invert_mask |= (1UL << bit);
    } else {
        step_invert_mask &= ~(1UL << bit);
    }
    step_pin_mask |= (1UL << bit);
    idle_word = dir_mask | step_invert_mask;
    return bit;
}

uint32_t init_dir_pin(pinnum_t pin, bool inverted) {
    (void)inverted;

    if (pin < 0 || pin >= ParlioBus::NUM_DATA_PINS) {
        log_config_error("Direction pin " << pin << " is not a PARLIO data bit");
        return INVALID_PINNUM;
    }

    uint32_t mask = 1UL << pin;
    if (!(data_pin_mask & mask)) {
        log_config_error("Direction pin parlio." << pin << " has no matching parlio.data" << pin << "_pin");
        return INVALID_PINNUM;
    }
    if (step_pin_mask & mask) {
        log_config_error("Direction pin parlio." << pin << " conflicts with a step pin on the same data bit");
        return INVALID_PINNUM;
    }

    return pin;
}

void IRAM_ATTR set_dir_pin(pinnum_t pin, bool level) {
    // Direction pins change only from the stepping ISR.  Configuration-time
    // validation should make this unreachable for invalid mappings.
    if (pin < 0 || pin >= ParlioBus::NUM_DATA_PINS || !(data_pin_mask & (1UL << pin))) {
        return;
    }
    uint32_t mask = 1UL << pin;
    if (level) {
        dir_mask |= mask;
    } else {
        dir_mask &= ~mask;
    }
}

void finish_dir() {}

void IRAM_ATTR start_step() {
    uint32_t idle = dir_mask | step_invert_mask;
    updateIdleWord(idle);
    pulse_data = idle;
}

void IRAM_ATTR set_step_pin(pinnum_t id, bool level) {
    if ((uint32_t)id >= ParlioBus::NUM_DATA_PINS) {
        return;
    }
    uint32_t bit = 1UL << (uint8_t)id;
    if (level) {
        pulse_data |= bit;
    } else {
        pulse_data &= ~bit;
    }
}

void finish_step() {}

bool IRAM_ATTR start_unstep() {
    return true;
}

void finish_unstep() {}

uint32_t max_pulses_per_sec() {
    uint32_t budget = 2 * pulse_words;
    return budget ? STEPPING_FREQUENCY / budget : 0;
}

void IRAM_ATTR set_timer_ticks(uint32_t ticks) {
    uint32_t min_ticks = 2 * pulse_words;
    if (ticks < min_ticks) {
        ticks = min_ticks;
    }
    if (ticks == 0) {
        ticks = 1;
    }
    next_ticks  = ticks;
    delay_words = ticks;
}

void start_timer() {
    // The ring is stopped while idle.  Start it and arm the ULP at the first
    // motion run, after any previous run has drained.
    if (halt_active && !flash_sessions) {
        parlio_reset_after_halt();
    }

    bool blocked;
    bool active;
    bool resetting;
    portENTER_CRITICAL(&mux);
    motion_starting = true;
    resetting       = reset_in_progress;
    blocked         = flash_sessions || halt_active || fault != ParlioFault::None;
    active          = running || start_pending;
    portEXIT_CRITICAL(&mux);

    if (resetting || blocked) {
        portENTER_CRITICAL(&mux);
        motion_starting = false;
        portEXIT_CRITICAL(&mux);
        if (resetting) {
            log_error("PARLIO motion refused during reset");
        } else {
            log_error("PARLIO motion refused during flash halt");
        }
        abortMotionFromTask();
        return;
    }

    parlio_ll_tx_set_idle_data_value(&PARL_IO, idle_word);
    if (!dma_started) {
        if (!startHardware(idle_word)) {
            portENTER_CRITICAL(&mux);
            motion_starting = false;
            portEXIT_CRITICAL(&mux);
            log_error("PARLIO DMA start failed");
            abortMotionFromTask();
            return;
        }
    } else {
        parlio_ll_tx_start(&PARL_IO, true);
        tx_paused = false;
    }

    if (!ulp_safety_arm()) {
        portENTER_CRITICAL(&mux);
        motion_starting = false;
        portEXIT_CRITICAL(&mux);
        log_error("ULP safety watchdog failed to arm, fault " << ulp_safety_fault());
        stopHardware();
        abortMotionFromTask();
        return;
    }

    portENTER_CRITICAL(&mux);
    blocked         = flash_sessions || halt_active || fault != ParlioFault::None;
    start_pending   = !blocked;
    motion_starting = false;
    portEXIT_CRITICAL(&mux);

    if (blocked) {
        log_error("PARLIO motion refused during flash halt");
        if (!active) {
            ulp_safety_disarm();
            stopHardware();
        }
        abortMotionFromTask();
    }
}

void IRAM_ATTR stop_timer() {
    stop_requested = true;
}

// clang-format off
step_engine_t parlio_engine = {
    "PARLIO",
    init_engine,
    init_step_pin,
    init_dir_pin,
    set_dir_pin,
    finish_dir,
    start_step,
    set_step_pin,
    finish_step,
    start_unstep,
    finish_unstep,
    max_pulses_per_sec,
    set_timer_ticks,
    start_timer,
    stop_timer,
    nullptr,
};
// clang-format on

}  // namespace

void parlio_prepare_step_outputs() {
    prepareStepOutputsImpl();
}

void platform_poll_safety() {
    static bool reported = false;
    if (ulp_safety_faulted()) {
        if (!reported) {
            reported = true;
            log_error("ULP safety halt: " << ulp_safety_fault_name() << " (fault " << ulp_safety_fault() << ")");
            abortMotionFromTask();
        }
    } else {
        reported = false;
    }

    bool idle;
    portENTER_CRITICAL(&mux);
    idle = !running && !start_pending && !motion_starting && !refill_active && !reset_in_progress;
    portEXIT_CRITICAL(&mux);

    if (idle && dma_started) {
        ulp_safety_disarm();
        if (!stopHardware()) {
            log_error("PARLIO idle hardware stop failed");
        }
    }
}

bool parlio_wait_for_drain(uint32_t timeout_ms) {
    if (timeout_ms == 0) {
        timeout_ms = 1;
    }
    if (xPortInIsrContext()) {
        log_error("PARLIO drain wait called from ISR");
        return false;
    }

    // Completion is an intentional end of motion.  Disarm the refill watchdog
    // while waiting so a normal ring drain cannot trip ULP_FAULT_REFILL.
    ulp_safety_disarm();

    uint32_t start_ms = millis();
    for (;;) {
        bool done;
        bool faulted;
        portENTER_CRITICAL(&mux);
        faulted = fault != ParlioFault::None;
        done    = !faulted && !running && !start_pending && !motion_starting && !refill_active;
        portEXIT_CRITICAL(&mux);

        if (done) {
            return true;
        }
        if (faulted) {
            log_error("PARLIO drain wait refused because the engine is faulted");
            return false;
        }

        if ((uint32_t)(millis() - start_ms) >= timeout_ms) {
            log_error("PARLIO drain wait timed out after " << timeout_ms << " ms");
            stopHardware();
            portENTER_CRITICAL(&mux);
            fault = ParlioFault::StopTimeout;
            portEXIT_CRITICAL(&mux);
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }
}

bool parlio_stop_and_drain(uint32_t timeout_ms) {
    if (timeout_ms == 0) {
        timeout_ms = 1;
    }
    if (xPortInIsrContext()) {
        // Stepper reset callers must be on a task.  Refuse rather than call
        // vTaskDelay() or a blocking GDMA operation from an ISR.
        log_error("PARLIO stop/drain called from ISR");
        return false;
    }

    // Request the stop before taking mux.  An in-flight callback will see it
    // at its next word boundary, and a callback that is already in pulse_func
    // is still protected by refill_active.
    stop_requested = true;
    start_pending  = false;

    portENTER_CRITICAL(&mux);
    bool had_fault   = fault != ParlioFault::None;
    reset_in_progress = true;
    stop_requested  = true;
    start_pending   = false;
    portEXIT_CRITICAL(&mux);

    // The reset is intentionally stopping the stream.  Disarm the refill
    // watchdog now; otherwise a 50 ms retirement wait with no refill callback
    // would trip the ULP REFILL fault and make recovery require a reboot.
    ulp_safety_disarm();

    // Phase 1: let the normal stop_requested path drain the prefilled ring.
    uint32_t start_ms = millis();
    bool     drained  = false;
    for (;;) {
        portENTER_CRITICAL(&mux);
        drained = !running && !start_pending && !motion_starting && !refill_active;
        portEXIT_CRITICAL(&mux);
        if (drained) {
            break;
        }
        if ((uint32_t)(millis() - start_ms) >= timeout_ms) {
            log_warn("PARLIO graceful drain timeout after " << timeout_ms << " ms; hard stop");
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }

    // Phase 2: effective TX/GDMA stop.  tx_start=false is deliberately done
    // only inside stopHardware(), after the clock and DMA are stopped.
    bool stopped = stopHardware();

    // Phase 3: prove the refill callback is no longer active.  This is the
    // ownership barrier that makes it safe to clear Stepper state.
    uint32_t hard_start_ms = millis();
    bool     retired        = false;
    for (;;) {
        portENTER_CRITICAL(&mux);
        retired = !refill_active;
        portEXIT_CRITICAL(&mux);
        if (retired) {
            break;
        }
        if ((uint32_t)(millis() - hard_start_ms) >= timeout_ms) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }

    ulp_safety_disarm();

    portENTER_CRITICAL(&mux);
    if (stopped && retired) {
        running         = false;
        start_pending   = false;
        motion_starting = false;
        stream_done     = true;
        drain_remaining = 0;
        stop_requested  = true;
        reset_in_progress = false;
        portEXIT_CRITICAL(&mux);
        if (!drained) {
            log_warn("PARLIO hard stop recovered after a stalled drain");
        }
        return !had_fault;
    }

    fault             = ParlioFault::StopTimeout;
    reset_in_progress = false;
    portEXIT_CRITICAL(&mux);
    log_error("PARLIO stop/drain failed: stopped=" << stopped << " refill_retired=" << retired);
    return false;
}

bool parlio_flash_begin() {
    return beginFlashWithUlp(true);
}

bool parlio_flash_begin(bool haltIfMoving) {
    return beginFlashWithUlp(haltIfMoving);
}

void parlio_flash_end() {
    portENTER_CRITICAL(&mux);
    if (flash_sessions) {
        flash_sessions = flash_sessions - 1;
        if (!flash_sessions) {
            flash_ready = false;
        }
    }
    portEXIT_CRITICAL(&mux);
}

bool parlio_reset_after_halt() {
    portENTER_CRITICAL(&mux);
    if (!halt_active || running || start_pending || flash_sessions || !stream_done || fault == ParlioFault::None) {
        portEXIT_CRITICAL(&mux);
        return false;
    }
    halt_active    = false;
    fault          = ParlioFault::None;
    stop_requested = false;
    portEXIT_CRITICAL(&mux);
    return true;
}


REGISTER_STEP_ENGINE(Parlio, &parlio_engine);
