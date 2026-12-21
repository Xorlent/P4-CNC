#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

class FluidPath;

namespace WebUI {
    // PSRAM cache for WebUI static assets (HTML, gzip, CSS, JS, icons).
    // Files are loaded once from LittleFS and served from RAM afterwards.
    class WebUICache {
    public:
        struct Entry {
            uint8_t* data  = nullptr;
            size_t   size  = 0;
            bool     psram = false;
            ~Entry();
        };

        static void                         preload();
        static std::shared_ptr<const Entry> get(const FluidPath& fpath);
        static void                         invalidate(const std::string& path);
        static void                         clear();
        static void                         logStats();

    private:
        static bool                      eligible(const FluidPath& fpath);
        static std::shared_ptr<Entry>    load(const FluidPath& fpath);
    };
}
