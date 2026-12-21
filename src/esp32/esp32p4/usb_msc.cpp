// Copyright (c) 2026 - FluidNC contributors
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "Config.h"
#if MAX_N_USB_MSC

#    include "Driver/usb_msc.h"
#    include "Driver/watchdog.h"
#    include "Logging.h"

#    include <Arduino.h>
#    include <USBHost.h>
#    include <USBHostMSC.h>
#    include <USBMSCFS.h>

namespace {
    constexpr const char* mount_point = "/sd";
    constexpr uint32_t    mount_wait_ms = 1000;

    USBMSCFSClass usb_fs;
    bool          fs_acquired = false;  // usb_fs.begin() may own VFS/FatFs resources


    static bool host_present() {
        return USBHostMSC.mounted();
    }
}

bool usb_msc_init() {
    if (!USBHost.begin()) {
        log_error("USB MSC: host initialization failed");
        return false;
    }
    log_info("USB MSC: host initialized");
    return true;
}

std::error_code usb_msc_mount(uint32_t max_files) {
    // The drive may have been removed while this volume was still mounted.
    // Drop stale VFS/FatFs state whenever the host is gone, even if the last
    // begin() failed before the success point was reached.
    if (fs_acquired && !host_present()) {
        usb_fs.end();
        fs_acquired = false;
    }
    if (fs_acquired) {
        return {};
    }

    bool mounted_ok = false;
    {
        // Enumeration and FAT probing can both block on a slow or failing
        // drive. Do not let either one trip the task watchdog.
        WatchdogSuspend wdt_off;
        const uint32_t start = millis();
        while (!host_present() && (millis() - start) < mount_wait_ms) {
            delay(5);
        }
        if (host_present()) {
            mounted_ok = usb_fs.begin(mount_point, max_files, false);
            if (mounted_ok) {
                fs_acquired = true;
            }
        }
    }

    bool host = host_present();
    if (!mounted_ok || !host) {
        // end() is idempotent for a failed/partial begin and releases the
        // VFS, FatFs registration, disk I/O slot, and mountpoint.
        usb_fs.end();
        fs_acquired = false;
        return host ? std::make_error_code(std::errc::io_error) : std::make_error_code(std::errc::no_such_device);
    }

    log_verbose("USB MSC: mounted " << USBHostMSC.blockCount() << " x " << USBHostMSC.blockSize() << " byte blocks at " << mount_point);
    return {};
}

void usb_msc_unmount() {
    if (fs_acquired) {
        usb_fs.end();
        fs_acquired = false;
    }
}

bool usb_msc_host_present() {
    return host_present();
}


#endif
