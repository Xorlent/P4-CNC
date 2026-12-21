// Copyright (c) 2021 -  Stefan de Bruijn
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#pragma once

#include <cstdint>
#include "Driver/fluidnc_gpio.h"

#include "PinCapabilities.h"

namespace Pins {
    /*
    Pin attributes are what a pin _should_ do in the current configuration. Note that there's 
    an overlap with pin capabilities; in fact, pin attributes are validated with pin capabilities
    to check if they are valid.

    Pin attributes are validated against pin capabilities. Unsupported attribute
    combinations are rejected as configuration errors.
    */
    class PinAttributes {
        uint32_t _value;

        explicit constexpr PinAttributes(const uint32_t value) : _value(value) {}

    public:
        // Having a default constructor lets us use PinAttributes with std::map
        PinAttributes() { _value = Undefined; }

        PinAttributes(const PinAttributes&)            = default;
        PinAttributes& operator=(const PinAttributes&) = default;

        // All the capabilities we use and test:
        static PinAttributes Undefined;
        static PinAttributes None;
        static PinAttributes Reserved;

        static PinAttributes Input;
        static PinAttributes Output;
        static PinAttributes PullUp;
        static PinAttributes PullDown;
        static PinAttributes ISR;
        static PinAttributes PWM;
        static PinAttributes UART;
        static PinAttributes ADC;
        static PinAttributes DAC;

        static PinAttributes ActiveLow;
        static PinAttributes Exclusive;
        static PinAttributes InitialOn;

        static PinAttributes DS0;
        static PinAttributes DS1;
        static PinAttributes DS2;
        static PinAttributes DS3;

        inline PinAttributes operator|(PinAttributes rhs) { return PinAttributes(_value | rhs._value); }
        inline PinAttributes operator&(PinAttributes rhs) { return PinAttributes(_value & rhs._value); }
        inline bool          operator==(PinAttributes rhs) const { return _value == rhs._value; }
        inline bool          operator!=(PinAttributes rhs) const { return _value != rhs._value; }

        inline operator bool() { return _value != 0; }

        bool        conflictsWith(PinAttributes t);
        bool        validateWith(PinCapabilities caps);
        inline bool has(PinAttributes attr) { return ((*this) & attr).operator bool(); }
    };
}
