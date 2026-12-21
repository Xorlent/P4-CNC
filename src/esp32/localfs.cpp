#include "Driver/localfs.h"
#include "Driver/littlefs.h"
#include "FluidPath.h"
#include <cstddef>
#include <cstring>
#include <string>
#include "string_util.h"
#include "Config.h"
#include "Logging.h"

const char* littlefsName      = "littlefs";
const char* littlefsPartition = "littlefs";
const char* littlefsPrefix    = "/littlefs";

bool createme = false;

bool localfs_mount() {
    SDVolume.prefix = "/sd";

    if (littlefs_mount(littlefsPartition, true) == ESP_OK) {
        LocalFS.prefix = littlefsPrefix;
        return true;
    }
    log_error("Cannot mount or create LittleFS");
    return false;
}

void localfs_unmount() {
    if (LocalFS.prefix == littlefsPrefix) {
        littlefs_unmount();
    }
    LocalFS.prefix = "";
}

bool localfs_format(std::string fsname) {
    if (fsname != "format" && fsname != LocalFS.name) {
        fsname = littlefsName;
    }
    if (fsname == littlefsName) {
        localfs_unmount();
        if (littlefs_format(littlefsPartition) == ESP_OK) {
            if (littlefs_mount(littlefsPartition) == ESP_OK) {
                LocalFS.prefix = littlefsPrefix;
                return false;
            }
        }
        localfs_mount();
        return true;
    }
    LocalFS.prefix = "";
    return true;
}

uint64_t localfs_size() {
    std::error_code ec;

    auto space = std::filesystem::space(LocalFS.prefix, ec);
    if (ec) {
        return 0;
    }
    return space.capacity;
}
