// Copyright (c) 2020 -	Bart Dring
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

/*
    Motor driver base.  This P4 build supports the standard step/dir and
    stepstick drivers, plus unipolar, RC servo, solenoid, Dynamixel, and the
    null motor.  Trinamic/SPI motor drivers are not built.
*/

#include "MotorDriver.h"
#include "Machine/MachineConfig.h"
#include "Limit.h"  // limitsMinPosition
namespace MotorDrivers {
    std::string MotorDriver::axisName() const {
        return std::string(Axes::axisName(axis_index())) + (dual_axis_index() ? "2" : "") + " Axis";
    }

    void MotorDriver::debug_message() {}

    bool MotorDriver::test() {
        return true;
    };  // true = OK

    axis_t MotorDriver::axis_index() const {
        Assert(config != nullptr && config->_axes != nullptr, "Expected machine to be configured before this is called");
        return Axes::findAxisIndex(this);
    }
    motor_t MotorDriver::dual_axis_index() const {
        Assert(config != nullptr && config->_axes != nullptr, "Expected machine to be configured before this is called");
        return Axes::findAxisMotor(this);
    }
    void IRAM_ATTR MotorDriver::set_disable(bool disable) {}
}
