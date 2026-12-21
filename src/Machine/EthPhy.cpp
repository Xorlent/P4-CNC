// Copyright (c) 2026 Mitch Bradley
// Use of this source code is governed by a GPLv3 license that can be found in
// the LICENSE file.

#include "Config.h"
#if MAX_N_ETH

#    include "EthPhy.h"
#    include "Assertion.h"

#    include <ETH.h>

namespace Machine {
    const EnumItem EthPhy::clockModes[] = {
        { EthPhy::ClockExtIn, "ext_in" },
        { EthPhy::ClockOut, "out" },
        EnumItem(EthPhy::ClockExtIn),
    };

    static eth_clock_mode_t arduinoClockMode(uint32_t mode) {
        return mode == EthPhy::ClockOut ? EMAC_CLK_OUT : EMAC_CLK_EXT_IN;
    }

    void EthPhy::validate() {
        Assert(_mdc.defined() && _mdio.defined(), "Ethernet mdc_pin and mdio_pin must be configured");
    }

    void EthPhy::afterParse() {}

    bool EthPhy::init() {
        if (!_mdc.defined() || !_mdio.defined()) {
            log_error("Ethernet RMII needs mdc_pin and mdio_pin");
            return false;
        }

        _mdc.setAttr(Pin::Attr::Output);
        _mdio.setAttr(Pin::Attr::Input);
        pinnum_t mdc  = _mdc.getNative(Pin::Capabilities::Output | Pin::Capabilities::Native);
        pinnum_t mdio = _mdio.getNative(Pin::Capabilities::Input | Pin::Capabilities::Native);

        int power = -1;
        if (_rst.defined()) {
            _rst.setAttr(Pin::Attr::Output);
            power = _rst.getNative(Pin::Capabilities::Output | Pin::Capabilities::Native);
        }

        log_info("Ethernet RMII PHY ip101 mdc:" << _mdc.name() << " mdio:" << _mdio.name() << " rst:" << _rst.name());

        bool ok = ETH.begin(ETH_PHY_IP101, _phy_addr, int(mdc), int(mdio), power, arduinoClockMode(_clock_mode));
        if (!ok) {
            log_error("Ethernet RMII PHY init failed");
            return false;
        }
        config_ok = true;
        return true;
    }
}
#endif
