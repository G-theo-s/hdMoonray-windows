// Copyright 2026 theo-s | Gramoria
// SPDX-License-Identifier: Apache-2.0
// Moonray only samples tiled, MIP-mapped textures (TextureSampler: accept_untiled / accept_unmipped
// off, the DWA ".tx everywhere" policy). Assets arriving through USD (vendor kits, Karma or RenderMan
// lookdev...) carry plain PNG/JPG/scanline EXR. TextureCache converts such files ONCE with OIIO's
// maketx into a cache directory and hands Moonray the cached .tx; files that are already tiled and
// MIP-mapped are used as they are. UDIM patterns are converted tile by tile.
//
// Conversions run on worker threads, several at a time. An attribute whose file is still being converted
// keeps its value until assign(), so a viewport can show the scene before its textures are ready.
#pragma once

#include <scene_rdl2/scene/rdl2/Types.h>

#include <cstddef>
#include <set>
#include <string>

namespace hdMoonray {

class TextureCache
{
public:
    // Sets a file name attribute to the path Moonray should read for `path`: `path` itself when it is not
    // an image or is already tiled + MIP-mapped, else the cached .tx. A file that has to be converted first
    // is set by assign(). The object must be in an update. Thread-safe.
    static void setFilename(scene_rdl2::rdl2::SceneObject* object, const scene_rdl2::rdl2::Attribute* attribute,
                            const std::string& path);

    // Forgets the file an attribute waits for, because the attribute is set to something else
    static void cancel(const scene_rdl2::rdl2::SceneObject* object, const scene_rdl2::rdl2::Attribute* attribute);
    // Makes a copy of an object wait for the same files
    static void copyWaiting(const scene_rdl2::rdl2::SceneObject* from, scene_rdl2::rdl2::SceneObject* to);
    // Forgets everything that waits in a scene, before the scene is deleted
    static void cancelAll(const scene_rdl2::rdl2::SceneContext& context);

    // Attributes of a scene that wait for a file, and how many of those files are ready
    struct Progress { std::size_t ready = 0, total = 0; };
    static Progress progress(const scene_rdl2::rdl2::SceneContext& context);

    // Objects of a scene with an empty file name that waits for a file
    static std::set<const scene_rdl2::rdl2::SceneObject*> objectsWithoutFile(const scene_rdl2::rdl2::SceneContext& context);

    // Sets the attributes that wait, once all their files are ready. Not to be called during a sync.
    static void assign(const scene_rdl2::rdl2::SceneContext& context);

    // Cache directory: $HDMOONRAY_TX_CACHE, else %LOCALAPPDATA%/hdmoonray/txcache (Windows) or
    // $HOME/.cache/hdmoonray/txcache.
    static std::string cacheDirectory();
};

} // namespace hdMoonray
