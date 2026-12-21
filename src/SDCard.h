#pragma once

#include "Configuration/Configurable.h"

#include <cstdint>
#include <system_error>

// Logical /sd volume. It is backed exclusively by the USB MSC host. There is
// no SD-card hardware support in this build.
class SDCard : public Configuration::Configurable {
public:
    SDCard();
    SDCard(const SDCard&)            = delete;
    SDCard& operator=(const SDCard&) = delete;

    void init();
    std::error_code mount(uint32_t max_files = 2);
    void            unmount();

    void group(Configuration::HandlerBase&) override {}

    bool config_ok = false;

    ~SDCard();
};
