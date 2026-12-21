// Copyright (c) 2026 Mitch Bradley
// Use of this source code is governed by a GPLv3 license that can be found in
// the LICENSE file.

#pragma once

#include "Configuration/Configurable.h"
#include "EnumItem.h"
#include "Pin.h"

#include <cstdint>

namespace Machine {
    // The M5Stack Unit PoE-P4 uses a TLK110/IP101 RMII PHY on the fixed
    // esp32p4 RMII pins.  Only the management pins, reset pin and clock
    // direction are configurable; there is no SPI Ethernet controller.
    class EthPhy : public Configuration::Configurable {
    public:
        EthPhy() = default;

        // Optional hardware reset pin.
        Pin _rst;

        Pin _mdc;
        Pin _mdio;

        enum ClockMode {
            ClockExtIn = 0,  // 50 MHz REF_CLK driven by the PHY/oscillator
            ClockOut   = 1,  // ESP32-P4 drives the 50 MHz RMII clock
        };
        static const EnumItem clockModes[];

        uint32_t _clock_mode = ClockExtIn;

        uint32_t _phy_addr = 1;

        bool config_ok = false;

        void group(Configuration::HandlerBase& handler) override {
            // @config rst_pin
            // @default NO_PIN
            // @pin_attributes output
            // Optional PHY hardware reset pin, passed to ETH.begin().
            handler.item("rst_pin", _rst);

            // @config mdc_pin
            // @default NO_PIN
            // @pin_attributes output
            // RMII management clock (MDC).
            handler.item("mdc_pin", _mdc);

            // @config mdio_pin
            // @default NO_PIN
            // @pin_attributes io
            // RMII management data (MDIO), bidirectional.
            handler.item("mdio_pin", _mdio);

            // @config clock_mode
            // @default ext_in
            // @ignore_drift YAML token is ext_in; the C++ field initializer is the ClockExtIn enum constant.
            // RMII REF_CLK direction: ext_in or out.
            handler.item("clock_mode", _clock_mode, clockModes);

            // @config phy_addr
            // @default 1
            // Management address of the PHY chip.
            handler.item("phy_addr", _phy_addr, 0, 31);
        }

        void validate() override;
        void afterParse() override;

        // Brings up the PHY via ETH.begin(). Returns true on success.
        bool init();

        ~EthPhy() = default;
    };
}
