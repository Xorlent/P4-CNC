// Copyright 2022 - Mitch Bradley, Stefan de Bruijn
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

/*
  PWM capabilities provided by the ESP32 LEDC controller via the ESP-IDF driver
*/
#include "Config.h"
#include "Driver/PwmPin.h"

#include <soc/ledc_struct.h>  // LEDC

#include <soc/soc_caps.h>
#include <driver/ledc.h>
#include <cstdint>
#include <esp_rom_gpio.h>  // esp_rom_gpio_connect_out_signal

//Use XTAL clock if possible to avoid timer frequency error when setting APB clock < 80 Mhz
//Need to be fixed in ESP-IDF
#ifdef SOC_LEDC_SUPPORT_XTAL_CLOCK
#    define LEDC_DEFAULT_CLK LEDC_USE_XTAL_CLK
#    define CLOCK_FREQUENCY 40000000
#else
#    define LEDC_DEFAULT_CLK LEDC_USE_APB_CLK
#    define CLOCK_FREQUENCY 80000000
#endif

static objnum_t allocateChannel() {
    static objnum_t nextLedcChannel = 0;

    // Increment by 2 because there are only 4 timers so only
    // four completely independent channels.  We could be
    // smarter about this and look for an unallocated channel
    // that is already on the same frequency.  There is some
    // code for that in PinUsers/PwmPin.cpp TryGrabChannel()

    Assert(nextLedcChannel < LEDC_CHANNEL_MAX, "Out of LEDC PwmPin channels");
    auto result = nextLedcChannel;
    nextLedcChannel += (int(LEDC_CHANNEL_MAX) / int(LEDC_TIMER_MAX));
    return result;
}

// Calculate the highest PwmPin precision in bits for the desired frequency
// 80,000,000 (APB Clock) = freq * maxCount
// maxCount is a power of two between 2^1 and 2^20
// frequency is at most 80,000,000 / 2^1 = 40,000,000, limited elsewhere
// to 20,000,000 to give a period of at least 2^2 = 4 levels of control.
static uint8_t calc_pwm_precision(uint32_t frequency) {
    if (frequency == 0) {
        frequency = 1;  // Limited elsewhere but just to be safe...
    }

    // Increase the precision (bits) until it exceeds the frequency:
    const uint8_t  ledcMaxBits = LEDC_TIMER_BIT_MAX - 1;
    const uint32_t maxCount    = uint32_t(CLOCK_FREQUENCY) / frequency;
    for (uint32_t bits = 2; bits <= ledcMaxBits; ++bits) {
        if ((1u << bits) > maxCount) {
            return uint8_t(bits - 1);
        }
    }

    return ledcMaxBits;
}

PwmPin::PwmPin(pinnum_t gpio, bool isActiveLow, uint32_t frequency) : _gpio(gpio), _frequency(frequency) {
    uint8_t bits       = calc_pwm_precision(frequency);
    _period            = (1 << bits) - 1;
    _channel           = allocateChannel();
    ledc_timer_t timer = ledc_timer_t((_channel / 2) % 4);

    ledc_mode_t speedmode = LEDC_LOW_SPEED_MODE;

    ledc_timer_config_t ledc_timer = {};
    ledc_timer.speed_mode          = speedmode;
    ledc_timer.duty_resolution     = ledc_timer_bit_t(bits);
    ledc_timer.timer_num           = timer;
    ledc_timer.freq_hz             = frequency;
    ledc_timer.clk_cfg             = LEDC_DEFAULT_CLK;

    size_t attempt = 0;
    for (attempt = 0; attempt < 5; ++attempt) {
        if (ledc_timer_config(&ledc_timer) != ESP_OK) {
            log_error("ledc timer setup failed. Frequency: " << frequency << " hz; duty resolution: " << bits);
            --bits;
        } else {
            break;
        }
    }
    if (attempt == 5) {
        Assert(false, "LEDC timer setup failed");
    }

    uint32_t maxFrequency = uint32_t(CLOCK_FREQUENCY / float(1 << bits));
    log_info("    Max frequency of LEDC set at " << maxFrequency << "; duty resolution: " << bits << "; channel " << _channel);

    ledc_channel_config_t ledc_channel = { .gpio_num   = int(_gpio),
                                           .speed_mode = speedmode,
                                           .channel    = ledc_channel_t(_channel),
                                           .intr_type  = LEDC_INTR_DISABLE,
                                           .timer_sel  = timer,
                                           .duty       = 0,
                                           .hpoint     = 0,
                                           .flags      = { .output_invert = isActiveLow } };

    if (ledc_channel_config(&ledc_channel) != ESP_OK) {
        log_error("ledc channel setup failed. Frequency: " << frequency << " hz; duty resolution: " << bits << "; channel: " << _channel);
    }

    // We write 1 item to ensure the complete configuration is correct of both timer and ledc:
    auto chan_num = ledc_channel_t(_channel % 8);
    ledc_set_duty(speedmode, chan_num, 0);
    ledc_update_duty(speedmode, chan_num);
}

// cppcheck-suppress unusedFunction
void IRAM_ATTR PwmPin::setDuty(uint32_t duty) {
    // ledc_set_duty() and ledc_update_duty() are linked into flash in the
    // installed P4 package.  The step ISR can run with the flash cache
    // disabled, so write the same two registers directly.  This is the
    // sequence used by ledc_ll_set_duty_int_part() and
    // ledc_ll_set_duty_start(), with no driver call and no vtable.
    auto& channel = LEDC.channel_group[LEDC_LOW_SPEED_MODE].channel[_channel & 7];
    channel.duty_init.duty = duty << 4;
    // ledc_update_duty() also enables the channel output and then pulses the
    // parameter-update latch so the new duty and duty_start take effect.
    channel.conf0.sig_out_en = 1;
    channel.conf1.duty_start = 1;
    channel.conf0.para_up = 1;

    // log_debug("Setting duty to " << duty);
}

PwmPin::~PwmPin() {
    // XXX we need to release the channel so it can be reused by later calls to pwmInit
#define MATRIX_DETACH_OUT_SIG 0x100
    esp_rom_gpio_connect_out_signal(_gpio, MATRIX_DETACH_OUT_SIG, false, false);
}
