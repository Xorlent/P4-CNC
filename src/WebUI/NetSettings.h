// Copyright (c) 2026 Mitch Bradley
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

// Settings and types shared by the Ethernet network module (EthConfig.cpp).
// This module must init() before EthConfig, so it is registered at a lower
// init_priority.

#pragma once

#include "Settings.h"
#include <string>

namespace WebUI {
    // True if the Ethernet interface is configured, regardless of link/IP
    // state. Services like TelnetServer and WebUIServer gate startup on this.
    bool networkEnabled();

    // True if the Ethernet interface currently has a usable IP address /
    // active connection.
    bool networkConnected();

    // True if the Ethernet PHY initialized. Does not require an IP yet;
    // mDNS binds to the interface and picks the address up when it arrives.
    bool networkReady() __attribute__((weak));

    // Ethernet IP address as a string (EthConfig.cpp).
    std::string ethIp();

    // Hostname is meaningful regardless of which interface is active, so
    // it is shared rather than duplicated as e.g. Ethernet/Hostname.
    class HostnameSetting : public StringSetting {
    public:
        HostnameSetting(const char* description, const char* grblName, const char* name, const char* defVal);
        Error setStringValue(std::string_view s) override;
    };
    extern HostnameSetting* _hostname;

    std::string myHostname();
}
