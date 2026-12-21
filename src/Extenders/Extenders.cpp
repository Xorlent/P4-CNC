// Copyright (c) 2021 -  Stefan de Bruijn
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "Extenders.h"

#include <cstdio>

namespace Extenders {
    PinExtender::PinExtender() : _driver(nullptr) {}

    void PinExtender::group(Configuration::HandlerBase& handler) { PinExtenderFactory::factory(handler, _driver); }
    void PinExtender::init() {
        if (_driver) {
            _driver->init();
        }
    }

    PinExtender::~PinExtender() { delete _driver; }

    Extenders::Extenders() {
        for (int i = 0; i < 16; ++i) {
            _pinDrivers[i] = nullptr;
        }
    }

    void Extenders::group(Configuration::HandlerBase& handler) {
        for (int i = 0; i < 16; ++i) {
            char name[16];
            snprintf(name, sizeof(name), "pinextender%d", i);
            handler.section(name, _pinDrivers[i]);
        }
    }

    void Extenders::init() {
        for (int i = 0; i < 16; ++i) {
            if (_pinDrivers[i] != nullptr) {
                _pinDrivers[i]->init();
            }
        }
    }

    Extenders::~Extenders() {
        for (int i = 0; i < 16; ++i) {
            delete _pinDrivers[i];
        }
    }
}
