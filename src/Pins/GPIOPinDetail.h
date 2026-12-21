// Copyright (c) 2021 -  Stefan de Bruijn
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#pragma once

#include "PinDetail.h"
#include "Driver/PwmPin.h"

namespace Pins {
    class GPIOPinDetail : public PinDetail {
        PinCapabilities _capabilities;
        PinAttributes   _attributes;

        static PinCapabilities GetDefaultCapabilities(pinnum_t index);

        static bool        _claimed[MAX_N_GPIO];
        static bool        _reserved[MAX_N_GPIO];
        static const char* _reservedReason[MAX_N_GPIO];

        bool _lastWrittenValue = false;

        PwmPin* _pwm;

        int8_t _driveStrength = -1;

        void setDriveStrength(uint8_t n, PinAttributes attr);

    public:
        GPIOPinDetail(pinnum_t index, PinOptionsParser options);

        // Reserve a native GPIO for a non-Pin subsystem (for example the ULP
        // RUN_EN output).  Must be called before configuration parsing so any
        // gpio.N or PARLIO data-pin reference fails with a clear conflict.
        static void reserve(pinnum_t index, const char* reason);
        static bool isReserved(pinnum_t index);
        static bool isClaimed(pinnum_t index);

        PinCapabilities capabilities() const override;

        // I/O:
        void          write(bool high) override;
        bool          read() override;
        void          setAttr(PinAttributes value, uint32_t frequency) override;
        PinAttributes getAttr() const override;

        void     setDuty(uint32_t duty) override;
        PwmPin*  pwmPin() override { return _pwm; }
        uint32_t maxDuty() override { return _pwm->period(); };

        int8_t driveStrength() override { return _driveStrength; }

        bool canStep() override { return true; }

        void registerEvent(InputPin* obj) override;
        void disarm() override;
        void rearm() override;

        ~GPIOPinDetail() override { _claimed[_index] = false; }
    };
}
