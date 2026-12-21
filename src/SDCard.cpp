#include "Config.h"
#if MAX_N_SDCARD

#    include "SDCard.h"

#    if MAX_N_USB_MSC
#        include "Driver/usb_msc.h"
#    endif

SDCard::SDCard() {}

void SDCard::init() {
#if MAX_N_USB_MSC
    config_ok = usb_msc_init();
#endif
}

std::error_code SDCard::mount(uint32_t max_files) {
#if MAX_N_USB_MSC
    return usb_msc_mount(max_files);
#else
    return std::make_error_code(std::errc::function_not_supported);
#endif
}

void SDCard::unmount() {
#if MAX_N_USB_MSC
    usb_msc_unmount();
#endif
}

SDCard::~SDCard() {}
#endif
