// Copyright (c) 2014-2016 Sungeun K. Jeon for Gnea Research LLC
// Copyright (c) 2018 -	Bart Dring
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#ifndef UNIT_TEST

#    include "Machine/MachineConfig.h"

#    include "Config.h"
#    include "Report.h"
#    include "Settings.h"
#    include "SettingsDefinitions.h"
#    include "Limit.h"
#    include "Protocol.h"
#    include "System.h"
#    include "Driver/Console.h"
#    include "MotionControl.h"
#    include "Platform.h"
#    include "StartupLog.h"
#    include "Module.h"
#    include "FluidPath.h"
#    include "PsramJob.h"

#    include "Driver/localfs.h"

#    include "ToolChangers/atc.h"

#    if MAX_N_PARLIO
#        include "Pins/GPIOPinDetail.h"
#        include "esp32/esp32p4/ulp_safety_shared.h"
#    endif

#    include <Arduino.h>

extern void make_user_commands();

void setup() {
    platform_preinit();

    // The ULP safety output is a direct RTC GPIO, so it bypasses the Pin
    // registry.  Reserve it before config parsing to prevent a silent
    // collision with a normal GPIO or a PARLIO data pin.
#if MAX_N_PARLIO
    Pins::GPIOPinDetail::reserve(ULP_SAFETY_PIN, "ULP RUN_EN");
#endif

    set_state(State::Starting);

    try {
        timing_init();

        // Load settings from non-volatile storage
        settings_init();

        Console.init();  // Setup main interaction channel
        log_info("PSRAM size " << ESP.getPsramSize());

        // Setup input polling loop after loading the configuration,
        // because the polling may depend on the config
        allChannels.init();

        protocol_init();

        make_coordinates();

        log_info("FluidNC-compatible " << project_name << " " << git_info << " " << git_url);

        if (localfs_mount()) {
            log_info("Local filesystem is " << LocalFS.prefix);
        }

        config->load();

        make_user_commands();

        log_info("Machine " << config->_name);
        log_info("Board " << config->_board);

        // The initialization order reflects dependencies between the subsystems
        // UARTs used as channels get a TX ring buffer (see UartChannel::TX_BUFFER_SIZE).
        for (size_t i = 1; i < MAX_N_UARTS; i++) {
            auto channel = config->_uart_channels[i];
            if (channel && channel->uart_num() < MAX_N_UARTS && config->_uarts[channel->uart_num()]) {
                config->_uarts[channel->uart_num()]->setTxBufferSize(UartChannel::TX_BUFFER_SIZE);
            }
        }
        for (size_t i = 1; i < MAX_N_UARTS; i++) {
            if (config->_uarts[i]) {
                config->_uarts[i]->begin();
            }
        }
        for (size_t i = 1; i < MAX_N_UARTS; i++) {
            if (config->_uart_channels[i]) {
                config->_uart_channels[i]->init();
            }
        }

#    if MAX_N_I2C
        for (size_t i = 0; i < MAX_N_I2C; i++) {
            if (config->_i2c[i]) {
                config->_i2c[i]->init();
            }
        }
#    endif

#    if MAX_N_PARLIO
        if (config->_parlio) {
            config->_parlio->init();
        }
#    endif

#    if MAX_N_SDCARD
        // Storage uses the P4 USB host path.
        if (config->_sdCard != nullptr) {
            config->_sdCard->init();
        }
#    endif

#    if SUPPORT_PIN_EXTENDERS
        // Extenders must be initialized before any pinextN.M pin is resolved.
        if (config->_extenders) {
            config->_extenders->init();
        }
#    endif

        Stepping::init();  // Configure stepper interrupt timers

        plan_init();

        config->_userOutputs->init();

        config->_userInputs->init();

        Axes::init();

        // Step-pin inversions are registered by Axes::init().  Apply the
        // final idle levels now, while all drivers are still disabled, so a
        // later enable path cannot assert an active-low step line.
        Stepping::prepareOutputs();

        config->_control->init();

        config->_kinematics->init();

        limits_init();

        // Initialize system state.  Configurable modules (status outputs) go
        // first so they are ready when the network modules start and log
        // their Ethernet/link messages.
        for (auto const& module : ConfigurableModules()) {
            module->init();
        }
        for (auto const& module : Modules()) {
            module->init();
        }

        auto atcs = ATCs::ATCFactory::objects();
        for (auto const& atc : atcs) {
            atc->init();
        }

        if (!state_is(State::ConfigAlarm)) {
            auto spindles = Spindles::SpindleFactory::objects();
            for (auto const& spindle : spindles) {
                spindle->init();
            }
            bool stopped_spindle, new_spindle;
            Spindles::Spindle::switchSpindle(0, spindles, spindle, stopped_spindle, new_spindle);

            config->_coolant->init();
            config->_probe->init();
        }

        make_proxies();

        // Reserve the PSRAM job-staging pool once boot initialization and the
        // modules that allocate PSRAM have settled.  The pool size is derived
        // from the measured free PSRAM heap rather than a configured limit.
        psramJobPool.init();

    } catch (std::exception& ex) {
        // Log exception:
        log_config_error("Critical error in setup(): " << ex.what());
    }

    poll_gpios();  // Initial poll to send events for initial pin states

    allChannels.ready();
    allChannels.deregistration(&startupLog);
    protocol_send_event(&startEvent);
}

void loop() {
    vTaskPrioritySet(NULL, 2);
    static size_t tries = 0;
    try {
        // Start the main loop. Processes program inputs and executes them.
        // This can exit on a system abort condition, in which case loop()
        // is re-executed by an enclosing loop.  It can also exit via a
        // throw that is caught and handled below.
        protocol_main_loop();
    } catch (std::exception& ex) {
        // If an assertion fails, we display a message and restart.
        // This could result in repeated restarts if the assertion
        // happens before waiting for input, but that is unlikely
        // because the code in reset_variables() and the code
        // that precedes the input loop has few configuration
        // dependencies.  The safest approach would be to set
        // a "reconfiguration" flag and redo the configuration
        // step, but that would require combining setup()
        // and loop() into a single control flow, and it would
        // require careful teardown of the existing configuration
        // to avoid memory leaks. It is probably worth doing eventually.
        log_config_error("Critical error in loop(): " << ex.what());
    }
    // sys.abort is a user-initiated exit via ^x so we don't limit the number of occurrences
    if (!sys.abort() && ++tries > 1) {
        log_info("Stalling due to too many failures");
        while (1) {}
    }
}
#endif

void WEAK_LINK machine_init() {}
