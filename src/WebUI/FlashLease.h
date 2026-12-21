// Copyright (c) 2026 - FluidNC contributors
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#pragma once

#include "System.h"  // inMotionState(), state_is(), State

#if defined(__has_include)
#    if __has_include("Driver/FlashSession.h")
#        include "Driver/FlashSession.h"
#        define WEBUI_HAS_FLASH_SESSION 1
#    endif
#endif

#ifndef WEBUI_HAS_FLASH_SESSION
#    define WEBUI_HAS_FLASH_SESSION 0
#endif

#include <memory>

namespace WebUI {
    // Short-lived guard for a flash operation that is not already covered by a
    // FileStream close.  On targets with FlashSession it keeps the motion
    // engine from starting while the operation runs.  On targets without it,
    // this is a best-effort motion/Hold check only.
    class FlashLease {
        bool _held = false;

#if WEBUI_HAS_FLASH_SESSION
        std::unique_ptr<FlashSession> _session;
#endif

    public:
        FlashLease() {
            if (inMotionState() || state_is(State::Hold)) {
                return;
            }

#if WEBUI_HAS_FLASH_SESSION
            _session = std::make_unique<FlashSession>();
            _held    = static_cast<bool>(*_session);
#else
            _held = true;
#endif
        }

        explicit operator bool() const { return _held; }
    };
}
