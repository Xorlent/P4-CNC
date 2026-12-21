// Copyright (c) 2026 - FluidNC contributors
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#pragma once

#include "FluidPath.h"

#include <cctype>
#include <filesystem>
#include <string>
#include <string_view>

namespace GcodeStorage {
inline bool isGCodeExtension(std::string_view extension) {
    if (extension.empty()) {
        return false;
    }
    char lower[8] = {};
    if (extension.size() >= sizeof(lower)) {
        return false;
    }
    for (size_t i = 0; i < extension.size(); ++i) {
        lower[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(extension[i])));
    }
    constexpr std::string_view extensions = ".g .gc .gco .gcode .nc .ngc .ncc .txt .cnc .tap";
    size_t                         pos        = 0;
    while (pos < extensions.size()) {
        size_t next = extensions.find(' ', pos);
        if (next == std::string_view::npos) {
            next = extensions.size();
        }
        if (std::string_view(lower, extension.size()) == extensions.substr(pos, next - pos)) {
            return true;
        }
        pos = next + 1;
    }
    return false;
}

inline bool isGCodeFilename(std::string_view name) {
    auto slash = name.find_last_of("/\\");
    if (slash != std::string_view::npos) {
        name.remove_prefix(slash + 1);
    }
    auto dot = name.find_last_of('.');
    if (dot == std::string_view::npos) {
        return false;
    }
    return isGCodeExtension(name.substr(dot));
}

// Resolve a filename against the volume that will actually hold it.  Explicit
// /localfs/... paths (and paths that traverse through them) resolve to LocalFS
// even when the command's default volume is SD, and vice versa.
inline std::string resolvedPath(const Volume& fs, std::string_view name) {
    std::string canon = FluidPath::canonPath(name, fs);
    return std::filesystem::path(canon).lexically_normal().generic_string();
}

inline bool isSDPath(const std::string& path) {
    const std::string& prefix = SDVolume.prefix;
    if (prefix.empty()) {
        return false;
    }
    return path == prefix || (path.size() > prefix.size() && path.compare(0, prefix.size(), prefix) == 0 &&
                              path[prefix.size()] == '/');
}

inline bool isSDTarget(const Volume& fs, std::string_view name) {
    return isSDPath(resolvedPath(fs, name));
}

inline bool isLocalGCode(const Volume& fs, std::string_view name) {
    return isGCodeFilename(name) && !isSDTarget(fs, name);
}
}  // namespace GcodeStorage
