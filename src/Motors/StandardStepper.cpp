// Copyright (c) 2020 -	Bart Dring
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

/*
    This is for stepper motors that just require step and direction pins.
*/

#include "StandardStepper.h"

#include "Machine/MachineConfig.h"
#include "Stepping.h"     // Stepping::_engine
#include "string_util.h"  // starts_with_ignore_case()
#if MAX_N_PARLIO
#    include "Machine/ParlioBus.h"
#endif
#include <cstring>

using namespace Machine;

namespace MotorDrivers {

    void StandardStepper::init() {
        config_message();
        init_step_dir_pins();
        // Start with the driver disabled.  Stepper::wake_up() enables it on
        // the first motion, so an expander-driven enable cannot be asserted
        // before the machine is ready to move.
        set_disable(true);
    }

    void StandardStepper::init_step_dir_pins() {
        auto axisIndex     = axis_index();
        auto dualAxisIndex = dual_axis_index();

        _step_pin.setAttr(Pin::Attr::Output);
        _dir_pin.setAttr(Pin::Attr::Output);

        if (_disable_pin.defined()) {
            _disable_pin.setAttr(Pin::Attr::Output);
        }

        if (_step_pin.canStep()) {
            pinnum_t dir_index = _dir_pin.defined() ? _dir_pin.index() : INVALID_PINNUM;
            Stepping::assignMotor(axisIndex, dualAxisIndex, _step_pin.index(), _step_pin.inverted(), dir_index, _dir_pin.inverted());
        }
    }

    void StandardStepper::config_message() {
        log_info("    " << name() << " Step:" << _step_pin.name() << " Dir:" << _dir_pin.name() << " Disable:" << _disable_pin.name());
    }

    void IRAM_ATTR StandardStepper::set_disable(bool disable) {
        _disable_pin.synchronousWrite(disable);
    }

    // Configuration registration
    namespace {
        MotorFactory::InstanceBuilder<StandardStepper> registration("standard_stepper");
    }

    void StandardStepper::validate() {
        Assert(_step_pin.defined(), "Step pin must be configured");

        // This target has only the PARLIO engine, so all step/direction pins
        // must come from the parlio.N namespace.
        Assert(string_util::starts_with_ignore_case(_step_pin.name(), "parlio"),
               "Step pin %s must be a PARLIO pin",
               _step_pin.name());

#if MAX_N_PARLIO
        auto parlio = config->_parlio;
        Assert(parlio, "PARLIO bus must be configured for standard_stepper");

        int step_index = _step_pin.index();
        Assert(step_index >= 0 && step_index < ParlioBus::NUM_DATA_PINS && parlio->dataPinConfigured(step_index),
               "Step pin %s has no matching parlio.data%d_pin mapping",
               _step_pin.name(),
               step_index);

        Assert(_dir_pin.defined(), "Direction pin must be configured for PARLIO");
        Assert(string_util::starts_with_ignore_case(_dir_pin.name(), "parlio"),
               "Direction pin %s must be a PARLIO pin",
               _dir_pin.name());

        int dir_index = _dir_pin.index();
        Assert(dir_index >= 0 && dir_index < ParlioBus::NUM_DATA_PINS && parlio->dataPinConfigured(dir_index),
               "Direction pin %s has no matching parlio.data%d_pin mapping",
               _dir_pin.name(),
               dir_index);
        Assert(step_index != dir_index, "Step and direction pins must use different PARLIO data bits");
#else
        if (_dir_pin.defined()) {
            Assert(string_util::starts_with_ignore_case(_dir_pin.name(), "parlio"),
                   "Direction pin %s must be a PARLIO pin",
                   _dir_pin.name());
        }
#endif
    }
}
