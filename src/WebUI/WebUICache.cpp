#include "WebUICache.h"

#include "Config.h"
#include "Error.h"
#include "FileStream.h"
#include "FluidPath.h"
#include "Logging.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>

#include <esp_heap_caps.h>

namespace WebUI {
    namespace {
        constexpr size_t MAX_ENTRY_SIZE = 4 * 1024 * 1024;
        constexpr size_t MAX_TOTAL_SIZE = 8 * 1024 * 1024;

        std::mutex& cacheMutex() {
            static std::mutex mutex;
            return mutex;
        }

        std::map<std::string, std::shared_ptr<WebUICache::Entry>>& cacheEntries() {
            static std::map<std::string, std::shared_ptr<WebUICache::Entry>> entries;
            return entries;
        }

        size_t& cacheBytes() {
            static size_t bytes = 0;
            return bytes;
        }

        bool hasSuffix(const std::string& s, const char* suffix) {
            size_t n = strlen(suffix);
            return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
        }

        bool cacheablePath(const std::string& path) {
            if (LocalFS.prefix.empty()) {
                return false;
            }
            std::string prefix = std::string(LocalFS.prefix) + "/";
            if (path.rfind(prefix, 0) != 0) {
                return false;
            }
            static const char* extensions[] = {
                ".html", ".htm", ".gz", ".css", ".js", ".ico", ".png", ".jpg", ".jpeg", ".svg", ".woff", ".woff2", ".ttf", ".map",
            };
            for (const char* extension : extensions) {
                if (hasSuffix(path, extension)) {
                    return true;
                }
            }
            return false;
        }

        void eraseKey(std::map<std::string, std::shared_ptr<WebUICache::Entry>>& entries, const std::string& key) {
            auto it = entries.find(key);
            if (it != entries.end()) {
                cacheBytes() -= it->second->size;
                entries.erase(it);
            }
        }
    }

    WebUICache::Entry::~Entry() {
        if (data) {
            if (psram) {
                heap_caps_free(data);
            } else {
                free(data);
            }
        }
    }

    bool WebUICache::eligible(const FluidPath& fpath) {
        return cacheablePath(fpath.string());
    }

    std::shared_ptr<WebUICache::Entry> WebUICache::load(const FluidPath& fpath) {
        if (!eligible(fpath)) {
            return nullptr;
        }

        try {
            FileStream file(fpath, "r");
            size_t     size = file.size();
            if (size == 0 || size > MAX_ENTRY_SIZE) {
                return nullptr;
            }

            bool     psram = true;
            uint8_t* data  = static_cast<uint8_t*>(heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            if (!data) {
                psram = false;
                data  = static_cast<uint8_t*>(malloc(size));
            }
            if (!data) {
                return nullptr;
            }

            auto entry   = std::make_shared<Entry>();
            entry->data  = data;
            entry->size  = size;
            entry->psram = psram;

            size_t offset = 0;
            while (offset < size) {
                int count = file.read(data + offset, size - offset);
                if (count <= 0) {
                    return nullptr;
                }
                offset += count;
            }
            return entry;
        } catch (const ErrorException&) {
            return nullptr;
        }
    }

    std::shared_ptr<const WebUICache::Entry> WebUICache::get(const FluidPath& fpath) {
        std::string key = fpath.string();
        {
            std::lock_guard<std::mutex> lock(cacheMutex());
            auto                        it = cacheEntries().find(key);
            if (it != cacheEntries().end()) {
                return it->second;
            }
        }

        auto entry = load(fpath);
        if (!entry) {
            return nullptr;
        }

        {
            std::lock_guard<std::mutex> lock(cacheMutex());
            auto                        it = cacheEntries().find(key);
            if (it != cacheEntries().end()) {
                return it->second;
            }
            if (cacheBytes() + entry->size <= MAX_TOTAL_SIZE) {
                cacheBytes() += entry->size;
                cacheEntries()[key] = entry;
            }
        }
        return entry;
    }

    void WebUICache::invalidate(const std::string& path) {
        std::lock_guard<std::mutex> lock(cacheMutex());
        eraseKey(cacheEntries(), path);
        if (hasSuffix(path, ".gz")) {
            eraseKey(cacheEntries(), path.substr(0, path.size() - 3));
        } else {
            eraseKey(cacheEntries(), path + ".gz");
        }
    }

    void WebUICache::clear() {
        std::lock_guard<std::mutex> lock(cacheMutex());
        cacheEntries().clear();
        cacheBytes() = 0;
    }

    void WebUICache::logStats() {
        std::lock_guard<std::mutex> lock(cacheMutex());
        size_t                      psramBytes = 0;
        for (const auto& item : cacheEntries()) {
            if (item.second->psram) {
                psramBytes += item.second->size;
            }
        }
        log_info("WebUI cache: " << cacheEntries().size() << " files, " << cacheBytes() << " bytes, " << psramBytes << " in PSRAM");
    }

    void WebUICache::preload() {
        std::error_code ec;
        for (const char* name : { "/index.html.gz", "/index.html", "/favicon.ico" }) {
            ec = {};
            FluidPath fpath { name, LocalFS, ec };
            if (!ec) {
                get(fpath);
            }
        }
        logStats();
    }
}
