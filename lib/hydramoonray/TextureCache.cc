// Copyright 2026 theo-s | Gramoria
// SPDX-License-Identifier: Apache-2.0
#include "TextureCache.h"

#include <scene_rdl2/render/logging/logging.h>

#include <OpenImageIO/imagebufalgo.h>
#include <OpenImageIO/imageio.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <map>
#include <mutex>
#include <sstream>
#include <vector>
#include <system_error>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using scene_rdl2::logging::Logger;

namespace hdMoonray {

namespace {

const std::string kUdim("<UDIM>");

unsigned long
processId()
{
#if defined(_WIN32)
    return _getpid();
#else
    return static_cast<unsigned long>(getpid());
#endif
}

bool
isImageExtension(const fs::path& p)
{
    std::string ext = p.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    static const char* exts[] = {".png", ".jpg", ".jpeg", ".tif", ".tiff", ".exr", ".hdr", ".tga", ".bmp", ".tx"};
    for (const char* e : exts) {
        if (ext == e) return true;
    }
    return false;
}

// tiled AND more than one MIP level: what Moonray's texture system accepts
bool
isRenderable(const std::string& path)
{
    auto in = OIIO::ImageInput::open(path);
    if (!in) return false;
    const OIIO::ImageSpec& spec = in->spec();
    const bool tiled = spec.tile_width > 0;
    int levels = 1;
    while (in->seek_subimage(0, levels)) ++levels;
    in->close();
    return tiled && levels > 1;
}

// identity of a source file: a changed file gets a new cache entry
std::string
fileId(const fs::path& src)
{
    std::error_code ec;
    const auto size = fs::file_size(src, ec);
    const auto mtime = fs::last_write_time(src, ec).time_since_epoch().count();
    std::ostringstream id;
    id << fs::absolute(src, ec).generic_string() << '|' << size << '|' << mtime;
    return id.str();
}

// FNV-1a, as hex
std::string
hashOf(const std::string& s)
{
    std::uint64_t h = 1469598103934665603ull;
    for (unsigned char c : s) { h ^= c; h *= 1099511628211ull; }
    std::ostringstream hex;
    hex << std::hex << h;
    return hex.str();
}

std::string
convert(const fs::path& src, const fs::path& dst)
{
    std::error_code ec;
    fs::create_directories(dst.parent_path(), ec);
    // OIIO picks the writer from the extension, so the temporary file ends in .tx too; it is per
    // process, as another one may be converting the same source
    fs::path tmp = dst;
    tmp.replace_extension("." + std::to_string(processId()) + ".part.tx");
    OIIO::ImageSpec config;
    config.tile_width = 64;
    config.tile_height = 64;
    config.attribute("compression", "zip");
    config.attribute("maketx:filtername", "lanczos3");
    std::ostringstream errors;
    if (!OIIO::ImageBufAlgo::make_texture(OIIO::ImageBufAlgo::MakeTxTexture, src.string(), tmp.string(),
                                          config, &errors)) {
        fs::remove(tmp, ec);
        // retrieve OIIO's global error too, or it reports a "pending error" at exit
        Logger::error("TextureCache: could not convert ", src.generic_string(), " to .tx: ", errors.str(),
                      OIIO::geterror());
        return src.string(); // Moonray will report the unusable texture itself
    }
    fs::rename(tmp, dst, ec);
    if (ec) {
        fs::remove(tmp, ec);
        if (!fs::exists(dst)) return src.string();
    }
    Logger::info("TextureCache: ", src.generic_string(), " -> ", dst.generic_string());
    return dst.string();
}

std::mutex gMutex;
std::map<std::string, std::shared_future<std::string>> gJobs; // source path -> renderable path

// dst names the source's current version, so a source edited during the session is converted again
std::string
renderableFile(const fs::path& src, const fs::path& dst)
{
    const std::string key = src.generic_string() + '|' + dst.generic_string();
    std::shared_future<std::string> job;
    std::promise<std::string> mine;
    bool owner = false;
    {
        std::lock_guard<std::mutex> lock(gMutex);
        auto it = gJobs.find(key);
        if (it != gJobs.end()) {
            job = it->second;
        } else {
            job = mine.get_future().share();
            gJobs.emplace(key, job);
            owner = true;
        }
    }
    if (owner) {
        std::error_code ec;
        std::string result;
        if (!fs::exists(src, ec) || isRenderable(src.string())) {
            result = src.string();
        } else if (fs::exists(dst, ec)) {
            result = dst.string();
        } else {
            result = convert(src, dst);
        }
        mine.set_value(result);
    }
    return job.get();
}

} // namespace

std::string
TextureCache::cacheDirectory()
{
    if (const char* env = std::getenv("HDMOONRAY_TX_CACHE")) {
        if (*env) return env;
    }
#if defined(_WIN32)
    if (const char* local = std::getenv("LOCALAPPDATA")) {
        return (fs::path(local) / "hdmoonray" / "txcache").string();
    }
#endif
    if (const char* home = std::getenv("HOME")) {
        return (fs::path(home) / ".cache" / "hdmoonray" / "txcache").string();
    }
    std::error_code ec;
    return (fs::temp_directory_path(ec) / "hdmoonray_txcache").string();
}

std::string
TextureCache::renderablePath(const std::string& path)
{
    // On by default: MoonRay samples only tiled, mip-mapped textures (.tx), so vendor PNG / JPG / scanline
    // EXR would not render without it. HDMOONRAY_AUTO_TX=0 gives upstream's behaviour (no conversion).
    static const bool enabled = [] {
        const char* v = std::getenv("HDMOONRAY_AUTO_TX");
        return !(v && std::string(v) == "0");
    }();
    if (!enabled) return path;
    if (path.empty()) return path;
    const fs::path cache(cacheDirectory());

    const size_t udim = path.find(kUdim);
    if (udim != std::string::npos) {
        // convert every existing tile 1001-1100; return the cached pattern if any tile needed it
        const std::string pre = path.substr(0, udim);
        const std::string post = path.substr(udim + kUdim.size());
        if (!isImageExtension(fs::path(pre + "1001" + post))) return path;
        std::vector<int> tiles;
        std::string ids;
        for (int tile = 1001; tile <= 1100; ++tile) {
            const fs::path p(pre + std::to_string(tile) + post);
            std::error_code ec;
            if (fs::exists(p, ec)) {
                tiles.push_back(tile);
                ids += fileId(p) + '\n';
            }
        }
        // one name for the whole set: editing any tile gives the set a new one
        const std::string tag = hashOf(ids) + "_" + fs::path(pre).filename().string();
        bool converted = false;
        for (int tile : tiles) {
            const fs::path src(pre + std::to_string(tile) + post);
            if (renderableFile(src, cache / (tag + std::to_string(tile) + ".tx")) != src.string()) converted = true;
        }
        if (!converted) return path;
        // the cached pattern must hold EVERY tile: copy the ones that were already usable
        for (int tile : tiles) {
            const fs::path dst = cache / (tag + std::to_string(tile) + ".tx");
            std::error_code ec;
            if (!fs::exists(dst, ec)) fs::copy_file(fs::path(pre + std::to_string(tile) + post), dst, ec);
        }
        return (cache / (tag + kUdim + ".tx")).generic_string();
    }

    const fs::path src(path);
    if (!isImageExtension(src)) return path;
    const fs::path dst = cache / (hashOf(fileId(src)) + "_" + src.stem().string() + ".tx");
    return renderableFile(src, dst);
}

} // namespace hdMoonray
