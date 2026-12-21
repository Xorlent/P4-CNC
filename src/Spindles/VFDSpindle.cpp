// Copyright (c) 2020 -	Bart Dring
// Copyright (c) 2020 -	Stefan de Bruijn
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

/*
    This is for a VFD based spindles via RS485 Modbus. The details of the 
    VFD protocol heavily depend on the VFD in question here. We have some 
    implementations, but if yours is not here, the place to start is the 
    manual. This VFD class implements the modbus functionality.

                         WARNING!!!!
    VFDs are very dangerous. They have high voltages and are very powerful
    Remove power before changing bits.

    TODO:
      - We can report spindle_state and rpm better with VFD's that support 
        either mode, register RPM or actual RPM.
      - Destructor should break down the task.

*/
#include "VFDSpindle.h"
#include "VFD/VFDProtocol.h"

#include "Machine/MachineConfig.h"
#include "Protocol.h"  // rtAlarm
#include "Report.h"    // hex message
#include "Configuration/HandlerType.h"
#include "Driver/watchdog.h"  // feed_watchdog()

#include <freertos/task.h>
#include <freertos/queue.h>
#include <atomic>

namespace Spindles {
    // number of commands that can be queued up.
    const int VFD_RS485_QUEUE_SIZE = 10;

    // ================== Class methods ==================================

    void VFDSpindle::init() {
        _sync_dev_speed = 0;
        _syncing        = false;

        // The following lets you have either a uart: section below the VFD section,
        // or "uart_num: N" referring to an externally defined uartN: section - but not both
        if (_uart) {
            _uart->begin();
        } else {
            if (_uart_num < 1 || _uart_num >= MAX_N_UARTS) {
                log_error("VFDSpindle: uart_num " << _uart_num << " is out of range");
                return;
            }
            _uart = config->_uarts[_uart_num];
            if (!_uart) {
                log_error("VFDSpindle: Missing uart" << _uart_num << " section");
                return;
            }
        }

        if (!_uart->configured()) {
            log_error("VFDSpindle: uart:" << _uart_num << " failed configuration");
            return;
        }

        if (_uart->setHalfDuplex()) {
            log_info("VFD: RS485 UART set half duplex failed");
            return;
        }

        // These VFDs are always reversible, but most can be set via the operator panel
        // to only allow one direction.  In principle we could check that setting and
        // automatically set is_reversable.
        is_reversable = true;

        _current_state = SpindleState::Disable;


        // Initialization is complete, so now it's okay to run the queue task:
        if (!VFD::VFDProtocol::vfd_cmd_queue) {  // init can happen many times, we only want to start one task
            VFD::VFDProtocol::vfd_cmd_queue   = xQueueCreate(VFD_RS485_QUEUE_SIZE, sizeof(VFD::VFDProtocol::VFDaction));
            VFD::VFDProtocol::vfd_ack_queue   = xQueueCreate(VFD_RS485_QUEUE_SIZE, sizeof(VFD::VFDProtocol::VFDActionResult));
            VFD::VFDProtocol::vfd_speed_queue = xQueueCreate(VFD_RS485_QUEUE_SIZE, sizeof(uint32_t));

            xTaskCreateAffinitySet(VFD::VFDProtocol::vfd_cmd_task,  // task
                                    "vfd_cmdTaskHandle",             // name for task
                                    4096,                            // size of task stack
                                    this,                            // parameters
                                    1,                               // priority
                                    (1 << SUPPORT_TASK_CORE),        // affinity mask
                                    &VFD::VFDProtocol::vfd_cmdTaskHandle
            );
        }

        init_atc();
        config_message();

        set_mode(SpindleState::Disable, true, false);
    }

    void VFDSpindle::config_message() {
        std::string usage(" Spindle");
        usage += atc_info();
        _uart->config_message(name(), usage.c_str());
    }

    void VFDSpindle::set_mode(SpindleState mode, bool critical, bool ack) {
        _last_override_value = sys.spindle_speed_ovr();  // sync these on mode changes
        if (VFD::VFDProtocol::vfd_cmd_queue) {
            VFD::VFDProtocol::VFDaction action;
            action.action   = VFD::VFDProtocol::actionSetMode;
            action.arg      = uint32_t(mode);
            action.critical = critical;
            action.ack      = ack;
            if (xQueueSend(VFD::VFDProtocol::vfd_cmd_queue, &action, 0) != pdTRUE) {
                log_info("VFD Queue Full");
            }
        }
    }

    bool VFDSpindle::waitForVfdAck(bool mode, const char* what) {
        VFD::VFDProtocol::VFDActionResult result;
        TickType_t timeout = pdMS_TO_TICKS(_poll_ms * (_retries + 3) + 1000);
        if (xQueueReceive(VFD::VFDProtocol::vfd_ack_queue, &result, timeout) != pdTRUE) {
            log_error(name() << ": " << what << " command not acknowledged");
            return false;
        }

        auto expected = mode ? VFD::VFDProtocol::actionSetMode : VFD::VFDProtocol::actionSetSpeed;
        if (result.action != expected || !result.success) {
            log_error(name() << ": " << what << " command failed");
            return false;
        }
        return true;
    }

    bool VFDSpindle::waitForVfdSpeed(uint32_t target_dev_speed, bool stopping) {
        uint32_t min_speed = stopping ? 0 : (target_dev_speed > _slop ? target_dev_speed - _slop : 0);
        uint32_t max_speed = target_dev_speed + _slop;

        if (_debug > 1) {
            if (stopping) {
                log_info("Syncing to zero");
            } else {
                log_info("Syncing to " << int(target_dev_speed));
            }
        }

        _syncing = true;
        uint32_t   prev_sync_speed   = _sync_dev_speed;
        TickType_t last_change_ticks = xTaskGetTickCount();
        TickType_t deadline          = last_change_ticks + pdMS_TO_TICKS(15000);
        bool       reached           = false;

        while ((_last_override_value == sys.spindle_speed_ovr()) && (int32_t)(deadline - xTaskGetTickCount()) > 0) {
            if (sys.abort()) {
                break;
            }
            // Keep each receive below the task-watchdog timeout even while a
            // slow spin-up or spin-down is still making progress.
            feed_watchdog();
            TickType_t remaining = deadline - xTaskGetTickCount();
            TickType_t wait      = remaining < pdMS_TO_TICKS(3000) ? remaining : pdMS_TO_TICKS(3000);
            if (!xQueueReceive(VFD::VFDProtocol::vfd_speed_queue, &_sync_dev_speed, wait)) {
                log_error(name() << ": no speed feedback while waiting for " << int(target_dev_speed));
                break;
            }

            if (_sync_dev_speed >= min_speed && _sync_dev_speed <= max_speed) {
                reached = true;
                break;
            }

            if (_sync_dev_speed == prev_sync_speed) {
                if ((xTaskGetTickCount() - last_change_ticks) >= pdMS_TO_TICKS(3000)) {
                    break;  // speed has not changed for 3 seconds; give up waiting
                }
            } else {
                last_change_ticks = xTaskGetTickCount();
                prev_sync_speed   = _sync_dev_speed;
            }
        }

        if (_debug > 1 && reached) {
            log_info("Synced speed to " << int(_sync_dev_speed));
        }
        _syncing = false;
        return reached;
    }

    void VFDSpindle::setState(SpindleState state, SpindleSpeed speed) {
        log_debug(name() << ": setState:" << uint8_t(state) << " SpindleSpeed:" << speed);
        if (sys.abort()) {
            return;  // Block during abort.
        }

        if (speed == 0 && _disable_with_zero_speed) {
            log_debug("Disabling because speed is 0");
            state = SpindleState::Disable;
        }

        bool critical      = (state_is(State::Cycle) || state != SpindleState::Disable);
        uint32_t dev_speed = mapSpeed(state, speed);
        auto     delays    = spinDelayTimes(state, speed);
        bool     feedback  = detail_->use_speed_feedback();

        SpindleState old_state = _current_state;
        bool         running   = old_state == SpindleState::Cw || old_state == SpindleState::Ccw;
        bool         reversal  = state != SpindleState::Disable && running && state != old_state;
        bool         unknown   = state != SpindleState::Disable && old_state == SpindleState::Unknown;
        bool         starting  = state != SpindleState::Disable && old_state == SpindleState::Disable;

        auto waitDown = [&]() { return feedback ? waitForVfdSpeed(0, true) : waitSpinDown(delays); };
        auto waitUp   = [&]() { return feedback ? waitForVfdSpeed(dev_speed, false) : waitSpinUp(delays); };
        auto fail     = [&](const char* what) {
            log_error(name() << ": " << what << " sequence failed");
            mc_critical(ExecAlarm::SpindleControl);
        };
        auto commit = [&](SpindleState new_state, SpindleSpeed new_speed) {
            commitSpindleState(new_state, new_speed);
            _last_override_value = sys.spindle_speed_ovr();
        };

        // Stopping for a direction change (or an M5 from a running state)
        // discards any pending speed commands.  The stop action itself is
        // queued after the reset, so it cannot discard the subsequent target
        // direction command.
        if ((state == SpindleState::Disable && old_state != SpindleState::Disable) || reversal || unknown) {
            if (VFD::VFDProtocol::vfd_cmd_queue) {
                xQueueReset(VFD::VFDProtocol::vfd_cmd_queue);
            }
        }

        if (state == SpindleState::Disable) {
            if (old_state != SpindleState::Disable) {
                set_mode(SpindleState::Disable, true);
                if (!waitForVfdAck(true, "stop")) {
                    fail("stop");
                    commit(SpindleState::Disable, 0);
                    return;
                }
                if (!waitDown()) {
                    commit(SpindleState::Disable, 0);
                    return;
                }
            }
            commit(SpindleState::Disable, 0);
            return;
        }

        if (reversal || unknown) {
            // Stop first and wait for the drive to coast down before applying
            // the opposite direction.  This is the key difference from a
            // same-direction speed change.
            set_mode(SpindleState::Disable, true);
            if (!waitForVfdAck(true, "stop")) {
                fail("stop");
                commit(SpindleState::Disable, 0);
                return;
            }
            if (!waitDown()) {
                commit(SpindleState::Disable, 0);
                return;
            }

            if (_current_dev_speed != dev_speed) {
                setSpeed(dev_speed);
                if (!waitForVfdAck(false, "speed")) {
                    fail("speed");
                    commit(SpindleState::Disable, 0);
                    return;
                }
            }

            set_mode(state, critical);
            if (!waitForVfdAck(true, "direction")) {
                fail("direction");
                commit(SpindleState::Disable, 0);
                return;
            }
            if (!waitUp()) {
                if (!sys.abort()) {
                    fail("spin-up");
                }
                commit(state, speed);
                return;
            }
            commit(state, speed);
            return;
        }

        // Same direction, or starting from a stopped state.  Apply the speed
        // first; for a start, the direction is applied afterwards.
        if (_current_dev_speed != dev_speed) {
            setSpeed(dev_speed);
            if (!waitForVfdAck(false, "speed")) {
                fail("speed");
                commit(state, speed);
                return;
            }
        }

        if (starting) {
            set_mode(state, critical);
            if (!waitForVfdAck(true, "direction")) {
                fail("direction");
                commit(SpindleState::Disable, 0);
                return;
            }
            if (!waitUp()) {
                if (!sys.abort()) {
                    fail("spin-up");
                }
                commit(state, speed);
                return;
            }
            commit(state, speed);
            return;
        }

        // Same direction speed change: wait for the proportional spin-up or
        // spin-down interval after the speed command.
        if (delays.down_ms) {
            if (!waitDown()) {
                commit(state, speed);
                return;
            }
        } else if (delays.up_ms) {
            if (!waitUp()) {
                if (!sys.abort()) {
                    fail("spin-up");
                }
                commit(state, speed);
                return;
            }
        }
        commit(state, speed);
    }

    void IRAM_ATTR VFDSpindle::setSpeedfromISR(uint32_t dev_speed) {
        if (_current_dev_speed == dev_speed || _last_speed == dev_speed) {
            return;
        }

        _last_speed = dev_speed;

        if (VFD::VFDProtocol::vfd_cmd_queue) {
            VFD::VFDProtocol::VFDaction action;
            action.action   = VFD::VFDProtocol::actionSetSpeed;
            action.arg      = dev_speed;
            action.critical = (dev_speed == 0);
            action.ack      = false;
            // Ignore errors because reporting is not safe from an ISR.
            // Perhaps set a flag instead?
            xQueueSendFromISR(VFD::VFDProtocol::vfd_cmd_queue, &action, 0);
        }
    }

    void VFDSpindle::setSpeed(uint32_t dev_speed) {
        if (VFD::VFDProtocol::vfd_cmd_queue) {
            VFD::VFDProtocol::VFDaction action;
            action.action   = VFD::VFDProtocol::actionSetSpeed;
            action.arg      = dev_speed;
            action.critical = dev_speed == 0;
            action.ack      = true;
            if (xQueueSend(VFD::VFDProtocol::vfd_cmd_queue, &action, 0) != pdTRUE) {
                log_info("VFD Queue Full");
            }
        }
    }

    void VFDSpindle::validate() {
        Spindle::validate();

        // A nested uart: section is the legacy form and leaves _uart_num at
        // its -1 sentinel.  An external selector must name a real uartN
        // section: 1..MAX_N_UARTS-1.  Do not infer this from _uart: init()
        // resolves an external selector into _uart after configuration load.
        if (_uart_nested) {
            Assert(_uart != nullptr, "VFD: missing nested UART configuration");
            Assert(_uart_num == -1, "VFD: cannot combine uart and uart_num");
        } else {
            Assert(_uart_num >= 1 && _uart_num < MAX_N_UARTS, "VFD: uart_num is out of range");
        }
    }

    void VFDSpindle::afterParse() {
        detail_->afterParse();
    }

    void VFDSpindle::group(Configuration::HandlerBase& handler) {
        // RS485/Modbus-controlled VFD (Variable Frequency Drive) spindle. Shares a
        // uartN: section like any other UART consumer (uart_num:), or -- legacy form,
        // still supported -- can nest its own uart: subsection directly.
        if (handler.handlerType() == Configuration::HandlerType::Generator) {
            if (_uart_num == -1) {
                handler.section("uart", _uart, 1);
            } else {
                // @config uart_num
                // @default -1
                // @default_note not configured
                // Which top-level uartN: section this VFD's Modbus link runs over.
                handler.item_strict("uart_num", _uart_num, 1, MAX_N_UARTS - 1);
            }
        } else {
            Uart* before = _uart;
            handler.section("uart", _uart, 1);
            if (handler.handlerType() == Configuration::HandlerType::Parser && _uart && !before) {
                _uart_nested = true;
            }
            // @config uart_num
            // @default -1
            // @default_note not configured
            // Which top-level uartN: section this VFD's Modbus link runs over.
            // Include the -1 sentinel in the item range so a nested-UART
            // configuration can round-trip/rollback; validate() rejects -1 for
            // external configurations and rejects any selector when nested.
            handler.item_strict("uart_num", _uart_num, -1, MAX_N_UARTS - 1);
        }

        // @config modbus_id
        // @default 1
        // @tuning typical
        // Modbus slave address of the VFD -- must match the VFD's own configured value
        // (per https://modbus.org/docs/PI_MBUS_300.pdf). When in doubt, try 1.
        handler.item("modbus_id", _modbus_id, 0, 247);  // per https://modbus.org/docs/PI_MBUS_300.pdf

        // @config debug
        // @default 1
        // Debug message verbosity: 0-1 no debug info, 2 shows missing responses and speed
        // info, 3+ also shows raw Rx/Tx Modbus messages.
        handler.item("debug", _debug, 0, 5);

        // @config poll_ms
        // @default 250
        // How often, in milliseconds, to poll the VFD over Modbus for status/speed.
        handler.item("poll_ms", _poll_ms, 250, 20000);

        // @config retries
        // @default 5
        // Number of failed Modbus exchanges tolerated before raising an alarm.
        handler.item("retries", _retries);

        Spindle::group(handler);
        Spindle::groupDelaySettings(handler);
        detail_->group(handler);
    }

    // Called from the step ISR in place of a virtual dispatch, which would have
    // to read this class's vtable out of flash.  IRAM_ATTR, and the qualified
    // call keeps it non-virtual.
    static void IRAM_ATTR vfdspindle_speed_thunk(Spindle* s, uint32_t dev_speed) {
        static_cast<VFDSpindle*>(s)->VFDSpindle::setSpeedfromISR(dev_speed);
    }
    Spindle::IsrSpeedFn VFDSpindle::isr_speed_fn() {
        return vfdspindle_speed_thunk;
    }
}
