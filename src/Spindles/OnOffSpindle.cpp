#include "OnOffSpindle.h"
#include "System.h"  // sys.abort

namespace Spindles {

    void OnOff::init() {
        if (_output_pin.undefined() && _enable_pin.undefined()) {
            log_error("Either output pin or enable pin must be defined for OnOff Spindle");
            return;
        }

        _enable_pin.setAttr(Pin::Attr::Output);
        _output_pin.setAttr(Pin::Attr::Output);
        _direction_pin.setAttr(Pin::Attr::Output);

        is_reversable = _direction_pin.defined();

        if (_speeds.size() == 0) {
            // The default speed map for an On/Off spindle is off - 0% -
            // for speed 0 and on - 100% - for any nonzero speedl
            // In other words there is a step transition right at 0.
            linearSpeeds(1, 100.0f);
        }
        setupSpeeds(1);
        init_atc();
        config_message();
    }

    // prints the startup message of the spindle config
    void OnOff ::config_message() {
        log_info(name() << " Spindle Ena:" << _enable_pin.name() << " Out:" << _output_pin.name() << " Dir:" << _direction_pin.name()
                        << atc_info());
    }

    void OnOff::setState(SpindleState state, SpindleSpeed speed) {
        if (sys.abort()) {
            return;  // Block during abort.
        }

        applyState(state, speed, mapSpeed(state, speed));
    }

    void OnOff::applyState(SpindleState state, SpindleSpeed speed, uint32_t dev_speed) {
        auto delays = spinDelayTimes(state, speed);

        bool running       = _current_state == SpindleState::Cw || _current_state == SpindleState::Ccw;
        bool sameDirection = running && state == _current_state;
        bool spinDownFirst = state == SpindleState::Disable || !sameDirection;

        if (spinDownFirst) {
            if (state == SpindleState::Disable) {
                // Preserve the existing M5 output semantics: the enable pin
                // is the drive cut for the default s0_with_disable=false.
                set_output(dev_speed);
            } else {
                // Remove drive before a reversal or an unknown-state start.
                // The wait is before the new direction is applied, not after.
                set_output(0);
            }
            set_enable(false);
            if (!waitSpinDown(delays)) {
                commitSpindleState(SpindleState::Disable, 0);
                return;
            }
            if (state == SpindleState::Disable) {
                commitSpindleState(SpindleState::Disable, 0);
                return;
            }

            set_direction(state == SpindleState::Cw);
            set_output(dev_speed);
            set_enable(true);
            waitSpinUp(delays);
            commitSpindleState(state, speed);
            return;
        }

        // Same direction: update the drive and wait for the speed change.
        set_output(dev_speed);
        set_enable(true);
        waitSpinDown(delays);
        waitSpinUp(delays);
        commitSpindleState(state, speed);
    }

    void IRAM_ATTR OnOff::set_output(uint32_t dev_speed) {
        _output_pin.synchronousWrite(dev_speed != 0);
    }

    void IRAM_ATTR OnOff::setSpeedfromISR(uint32_t dev_speed) {
        set_output(dev_speed != 0);
    }

    void IRAM_ATTR OnOff::set_enable(bool enable) {
        if (_disable_with_zero_speed && sys.spindle_speed() == 0) {
            enable = false;
        }

        _enable_pin.synchronousWrite(enable);
    }

    void OnOff::set_direction(bool Clockwise) {
        _direction_pin.synchronousWrite(Clockwise);
    }

    void OnOff::deinit() {
        stop();
        _enable_pin.setAttr(Pin::Attr::Input);
        _output_pin.setAttr(Pin::Attr::Input);
        _direction_pin.setAttr(Pin::Attr::Input);
    }

    // Configuration registration
    namespace {
        SpindleFactory::InstanceBuilder<OnOff> registration("OnOff");
    }

    // Called from the step ISR in place of a virtual dispatch, which would have
    // to read this class's vtable out of flash.  IRAM_ATTR, and the qualified
    // call keeps it non-virtual.
    static void IRAM_ATTR onoff_speed_thunk(Spindle* s, uint32_t dev_speed) {
        static_cast<OnOff*>(s)->OnOff::setSpeedfromISR(dev_speed);
    }
    Spindle::IsrSpeedFn OnOff::isr_speed_fn() {
        return onoff_speed_thunk;
    }
}
