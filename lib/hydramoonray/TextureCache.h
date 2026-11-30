// Copyright 2026 theo-s | Gramoria
// SPDX-License-Identifier: Apache-2.0
// Moonray only samples tiled, MIP-mapped textures (TextureSampler: accept_untiled / accept_unmipped
// off, the DWA ".tx everywhere" policy). Assets arriving through USD (vendor kits, Karma or RenderMan
// lookdev...) carry plain PNG/JPG/scanline EXR. TextureCache converts such files ONCE with OIIO's
// maketx into a cache directory and hands Moonray the cached .tx; files that are already tiled and
// MIP-mapped are used as they are. UDIM patterns are converted tile by tile.
#pragma once

#include <string>

namespace hdMoonray {

class TextureCache
{
public:
    // Path Moonray should read for `path`: `path` itself when it is not an image or is already
    // tiled + MIP-mapped, else the cached .tx (converted on first use). Thread-safe.
    static std::string renderablePath(const std::string& path);

    // Cache directory: $HDMOONRAY_TX_CACHE, else %LOCALAPPDATA%/moonray_win/txcache (Windows) or
    // $HOME/.cache/hdmoonray/txcache.
    static std::string cacheDirectory();
};

} // namespace hdMoonray
