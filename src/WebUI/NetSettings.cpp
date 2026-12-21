// Copyright (c) 2026 Mitch Bradley
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "NetSettings.h"
#include "Module.h"
#include "Config.h"
#include "Machine/MachineConfig.h"

#if MAX_N_ETH
#    include <ETH.h>
#endif

#include <cctype>

namespace WebUI {
    HostnameSetting* _hostname = nullptr;

    static constexpr int MAX_HOSTNAME_LENGTH = 32;
    static constexpr int MIN_HOSTNAME_LENGTH = 1;

    // Create on first use: module init order is not guaranteed.
    static void ensureSettings() {
        if (_hostname == nullptr) {
            _hostname = new HostnameSetting("Hostname", "ESP112", "Hostname", "p4-cnc");
        }
    }

    std::string myHostname() {
        ensureSettings();
        return _hostname ? _hostname->get() : "";
    }

    std::string webServerIp() {
        return ethIp();
    }

    bool networkEnabled() {
#if MAX_N_ETH
        return config->_ethernet != nullptr;
#else
        return false;
#endif
    }

    bool networkConnected() {
#if MAX_N_ETH
        return config->_ethernet && config->_ethernet->config_ok && ETH.hasIP();
#else
        return false;
#endif
    }

    bool networkReady() {
#if MAX_N_ETH
        return config->_ethernet && config->_ethernet->config_ok;
#else
        return false;
#endif
    }

    HostnameSetting::HostnameSetting(const char* description, const char* grblName, const char* name, const char* defVal) :
        StringSetting(description, WEBSET, WA, grblName, name, defVal, MIN_HOSTNAME_LENGTH, MAX_HOSTNAME_LENGTH) {
        load();
    }
    Error HostnameSetting::setStringValue(std::string_view s) {
        // Hostname strings may contain only letters, digits and -
        for (auto const& c : s) {
            if (c == ' ' || !(isdigit(c) || isalpha(c) || c == '-')) {
                return Error::InvalidValue;
            }
        }
        return StringSetting::setStringValue(s);
    }

    class NetSettingsModule : public Module {
    public:
        NetSettingsModule(const char* name) : Module(name) {}
        void init() override { ensureSettings(); }
    };

    // Register before the Ethernet module (106).
    ModuleFactory::InstanceBuilder<NetSettingsModule> __attribute__((init_priority(104))) net_settings_module("netsettings", true);
}
