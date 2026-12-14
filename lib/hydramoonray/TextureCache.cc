// Copyright 2026 theo-s | Gramoria
// SPDX-License-Identifier: Apache-2.0
#include "TextureCache.h"

#include <scene_rdl2/render/logging/logging.h>
#include <scene_rdl2/scene/rdl2/SceneClass.h>
#include <scene_rdl2/scene/rdl2/SceneContext.h>
#include <scene_rdl2/scene/rdl2/SceneObject.h>

#include <OpenImageIO/imagebufalgo.h>
#include <OpenImageIO/imageio.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <filesystem>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <system_error>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

namespace fs = std::filesystem;
namespace rdl2 = scene_rdl2::rdl2;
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

// Hydra, OpenImageIO and MoonRay pass file names as UTF-8; on Windows std::string paths are in the host
// program's code page
fs::path
toPath(const std::string& utf8)
{
    return fs::u8path(utf8);
}

std::string
toString(const fs::path& p)
{
    return p.u8string();
}

fs::path
environmentPath(const char* name)
{
#if defined(_WIN32)
    const wchar_t* value = _wgetenv(std::wstring(name, name + std::strlen(name)).c_str());
#else
    const char* value = std::getenv(name);
#endif
    return value ? fs::path(value) : fs::path();
}

bool
isImageExtension(const fs::path& p)
{
    std::string ext = toString(p.extension());
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    static const char* exts[] = {".png", ".jpg", ".jpeg", ".tif", ".tiff", ".exr", ".hdr", ".tga", ".bmp", ".tx"};
    for (const char* e : exts) {
        if (ext == e) return true;
    }
    return false;
}

// tiled AND more than one MIP level: what Moonray's texture system accepts
bool
isRenderable(const fs::path& path)
{
    std::error_code ec;
    if (!fs::exists(path, ec)) return false;
    auto in = OIIO::ImageInput::open(toString(path));
    if (!in) {
        OIIO::geterror(); // left alone, OIIO reports it at exit
        return false;
    }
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
    id << fs::absolute(src, ec).generic_u8string() << '|' << size << '|' << mtime;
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

const std::string kPartial(".part-");

// A new name beside dst: conversions are written to it, then renamed, so that a file of the cache is always
// complete. It keeps the extension, from which OIIO picks the writer.
fs::path
partialName(const fs::path& dst)
{
    static std::atomic<unsigned> count{0};
    return dst.parent_path() /
        toPath(kPartial + std::to_string(processId()) + "-" + std::to_string(++count) + "-" + toString(dst.filename()));
}

// Returns whether dst exists: another process may have made it meanwhile
bool
finish(const fs::path& partial, const fs::path& dst)
{
    std::error_code ec;
    fs::rename(partial, dst, ec);
    if (ec) fs::remove(partial, ec);
    return fs::exists(dst, ec);
}

// Removes what processes that ended during a conversion left behind
void
removeOldPartials(const fs::path& directory)
{
    std::error_code ec;
    const auto yesterday = fs::file_time_type::clock::now() - std::chrono::hours(24);
    for (fs::directory_iterator it(directory, ec), end; !ec && it != end; it.increment(ec)) {
        if (toString(it->path().filename()).compare(0, kPartial.size(), kPartial) != 0) continue;
        std::error_code ignored;
        const auto written = fs::last_write_time(it->path(), ignored);
        if (!ignored && written < yesterday) fs::remove(it->path(), ignored);
    }
}

std::string
convert(const fs::path& src, const fs::path& dst)
{
    std::error_code ec;
    fs::create_directories(dst.parent_path(), ec);
    const fs::path partial = partialName(dst);
    OIIO::ImageSpec config;
    config.tile_width = 64;
    config.tile_height = 64;
    config.attribute("compression", "zip");
    std::ostringstream errors;
    if (!OIIO::ImageBufAlgo::make_texture(OIIO::ImageBufAlgo::MakeTxTexture, toString(src), toString(partial),
                                          config, &errors)) {
        fs::remove(partial, ec);
        // retrieve OIIO's global error too, or it reports a "pending error" at exit
        Logger::error("TextureCache: could not convert ", toString(src), " to .tx: ", errors.str(), OIIO::geterror());
        return toString(src); // Moonray will report the unusable texture itself
    }
    if (!finish(partial, dst)) {
        Logger::error("TextureCache: could not write ", toString(dst));
        return toString(src);
    }
    Logger::info("TextureCache: ", toString(src), " -> ", toString(dst));
    return toString(dst);
}

using File = std::shared_future<std::string>;

bool
isReady(const File& file)
{
    return file.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
}

// Runs conversions. It is never deleted: its threads end with the process.
class Workers
{
public:
    static Workers& instance()
    {
        static Workers* workers = new Workers;
        return *workers;
    }

    void add(std::function<void()> job)
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mJobs.push_back(std::move(job));
        // OIIO uses several threads for one image, and an 8k image takes about 1 GB
        static const unsigned maxThreads = std::min(std::max(std::thread::hardware_concurrency() / 4, 1u), 8u);
        if (mIdle < mJobs.size() && mThreads < maxThreads) {
            ++mThreads;
            std::thread([this] { run(); }).detach();
        }
        mWake.notify_one();
    }

private:
    void run()
    {
        std::unique_lock<std::mutex> lock(mMutex);
        while (true) {
            ++mIdle;
            mWake.wait(lock, [this] { return !mJobs.empty(); });
            --mIdle;
            const std::function<void()> job = std::move(mJobs.front());
            mJobs.pop_front();
            lock.unlock();
            job();
            lock.lock();
        }
    }

    std::mutex mMutex;
    std::condition_variable mWake;
    std::deque<std::function<void()>> mJobs;
    std::size_t mIdle = 0;
    unsigned mThreads = 0;
};

std::mutex gMutex;
std::map<std::string, File> gFiles; // by source and cached path

// dst names the source's current version, so a source edited during the session is converted again
File
convertedFile(const fs::path& src, const fs::path& dst)
{
    const std::string key = src.generic_u8string() + '|' + dst.generic_u8string();
    auto result = std::make_shared<std::promise<std::string>>();
    const File file = result->get_future().share();
    {
        std::lock_guard<std::mutex> lock(gMutex);
        const auto inserted = gFiles.emplace(key, file);
        if (!inserted.second) return inserted.first->second;
    }
    const auto failed = [src, result](const std::exception& e) {
        Logger::error("TextureCache: could not convert ", toString(src), ": ", e.what());
        result->set_value(toString(src));
    };
    try {
        if (!fs::exists(src)) {
            result->set_value(toString(src));
        } else if (fs::exists(dst)) {
            result->set_value(toString(dst));
        } else {
            static std::once_flag cleaned;
            std::call_once(cleaned, removeOldPartials, dst.parent_path());
            Workers::instance().add([src, dst, result, failed] {
                try {
                    result->set_value(convert(src, dst));
                } catch (const std::exception& e) {
                    failed(e);
                }
            });
        }
    } catch (const std::exception& e) {
        failed(e);
    }
    return file;
}

// Whether MoonRay can read all of these files as they are; id names their current versions
bool
areRenderable(const std::string& id, const std::vector<fs::path>& files)
{
    static std::mutex mutex;
    static std::map<std::string, bool> known;
    {
        std::lock_guard<std::mutex> lock(mutex);
        const auto found = known.find(id);
        if (found != known.end()) return found->second;
    }
    const bool renderable = std::all_of(files.begin(), files.end(), isRenderable);
    std::lock_guard<std::mutex> lock(mutex);
    return known[id] = renderable;
}

// The numbers of the files that match <pre><UDIM><post>
std::set<int>
udimTiles(const std::string& pre, const std::string& post)
{
    std::set<int> tiles;
    const auto add = [&](int tile) {
        std::error_code ec;
        if (tile > 1000 && fs::exists(toPath(pre + std::to_string(tile) + post), ec)) tiles.insert(tile);
    };
    if (post.find_first_of("/\\") != std::string::npos) {
        for (int tile = 1001; tile <= 1100; ++tile) add(tile);
        return tiles;
    }
    const size_t start = pre.size() - std::min(pre.find_last_of("/\\") + 1, pre.size()); // npos + 1 is 0
    std::error_code ec;
    const fs::path directory = toPath(pre).parent_path();
    for (fs::directory_iterator it(directory.empty() ? fs::path(".") : directory, ec), end; !ec && it != end;
         it.increment(ec)) {
        const std::string name = toString(it->path().filename());
        if (name.size() != start + 4 + post.size()) continue;
        const std::string number = name.substr(start, 4);
        if (number.find_first_not_of("0123456789") == std::string::npos) add(std::stoi(number));
    }
    return tiles;
}

// What an attribute waits for: files, and the path they give once all are ready
struct Request
{
    std::vector<File> files;
    std::function<std::string()> path;

    bool ready() const { return std::all_of(files.begin(), files.end(), isReady); }
};

using Target = std::pair<rdl2::SceneObject*, const rdl2::Attribute*>;
std::mutex gWaitingMutex;
std::map<const rdl2::SceneContext*, std::map<Target, Request>> gWaiting;

const rdl2::SceneContext*
contextOf(const rdl2::SceneObject* object)
{
    return object->getSceneClass().getSceneContext();
}

} // namespace

std::string
TextureCache::cacheDirectory()
{
    fs::path directory = environmentPath("HDMOONRAY_TX_CACHE");
    if (!directory.empty()) return toString(directory);
#if defined(_WIN32)
    directory = environmentPath("LOCALAPPDATA");
    if (!directory.empty()) return toString(directory / "hdmoonray" / "txcache");
#endif
    directory = environmentPath("HOME");
    if (!directory.empty()) return toString(directory / ".cache" / "hdmoonray" / "txcache");
    std::error_code ec;
    return toString(fs::temp_directory_path(ec) / "hdmoonray_txcache");
}

static Request
request(const std::string& path)
{
    const Request unchanged{{}, [path] { return path; }};
    // On by default: MoonRay samples only tiled, mip-mapped textures (.tx), so vendor PNG / JPG / scanline
    // EXR would not render without it. HDMOONRAY_AUTO_TX=0 gives upstream's behaviour (no conversion).
    static const bool enabled = [] {
        const char* v = std::getenv("HDMOONRAY_AUTO_TX");
        return !(v && std::string(v) == "0");
    }();
    if (!enabled || path.empty()) return unchanged;
    const fs::path cache = toPath(TextureCache::cacheDirectory());

    const size_t udim = path.find(kUdim);
    if (udim != std::string::npos) {
        const std::string pre = path.substr(0, udim);
        const std::string post = path.substr(udim + kUdim.size());
        if (!isImageExtension(toPath(pre + "1001" + post))) return unchanged;
        const std::set<int> tiles = udimTiles(pre, post);
        std::vector<fs::path> sources;
        std::string ids;
        for (int tile : tiles) {
            sources.push_back(toPath(pre + std::to_string(tile) + post));
            ids += fileId(sources.back()) + '\n';
        }
        // MoonRay needs one pixel format for all tiles, and a conversion can change it: convert all or none
        if (areRenderable(ids, sources)) return unchanged;
        // one name for the whole set: editing any tile gives the set a new one
        const std::string tag = hashOf(ids) + "_" + toString(toPath(pre).filename());
        std::vector<File> files;
        std::vector<std::string> cached;
        for (int tile : tiles) {
            const fs::path dst = cache / toPath(tag + std::to_string(tile) + ".tx");
            cached.push_back(toString(dst));
            files.push_back(convertedFile(sources[cached.size() - 1], dst));
        }
        const std::string pattern = (cache / toPath(tag + kUdim + ".tx")).generic_u8string();
        return {files, [files, cached, pattern, path] {
            for (size_t i = 0; i < files.size(); ++i) {
                if (files[i].get() == cached[i]) return pattern;
            }
            return path;
        }};
    }

    const fs::path src = toPath(path);
    if (!isImageExtension(src)) return unchanged;
    const std::string id = fileId(src);
    if (areRenderable(id, {src})) return unchanged;
    const File file = convertedFile(src, cache / toPath(hashOf(id) + "_" + toString(src.stem()) + ".tx"));
    return {{file}, [file] { return file.get(); }};
}

void
TextureCache::setFilename(rdl2::SceneObject* object, const rdl2::Attribute* attribute, const std::string& path)
{
    Request wanted{{}, [path] { return path; }};
    try {
        wanted = request(path);
    } catch (const std::exception& e) { // not a valid path
        Logger::error("TextureCache: ", path, ": ", e.what());
    }
    if (wanted.ready()) {
        cancel(object, attribute);
        object->set(rdl2::AttributeKey<rdl2::String>(*attribute), wanted.path());
        return;
    }
    std::lock_guard<std::mutex> lock(gWaitingMutex);
    gWaiting[contextOf(object)][{object, attribute}] = wanted;
}

void
TextureCache::cancel(const rdl2::SceneObject* object, const rdl2::Attribute* attribute)
{
    std::lock_guard<std::mutex> lock(gWaitingMutex);
    const auto waiting = gWaiting.find(contextOf(object));
    if (waiting != gWaiting.end()) waiting->second.erase({const_cast<rdl2::SceneObject*>(object), attribute});
}

void
TextureCache::copyWaiting(const rdl2::SceneObject* from, rdl2::SceneObject* to)
{
    std::lock_guard<std::mutex> lock(gWaitingMutex);
    const auto waiting = gWaiting.find(contextOf(from));
    if (waiting == gWaiting.end()) return;
    std::vector<std::pair<const rdl2::Attribute*, Request>> copies;
    for (const auto& entry : waiting->second) {
        if (entry.first.first == from) copies.emplace_back(entry.first.second, entry.second);
    }
    for (const auto& copy : copies) waiting->second[{to, copy.first}] = copy.second;
}

void
TextureCache::cancelAll(const rdl2::SceneContext& context)
{
    std::lock_guard<std::mutex> lock(gWaitingMutex);
    gWaiting.erase(&context);
}

TextureCache::Progress
TextureCache::progress(const rdl2::SceneContext& context)
{
    Progress progress;
    std::lock_guard<std::mutex> lock(gWaitingMutex);
    const auto waiting = gWaiting.find(&context);
    if (waiting == gWaiting.end()) return progress;
    progress.total = waiting->second.size();
    for (const auto& entry : waiting->second) {
        if (entry.second.ready()) ++progress.ready;
    }
    return progress;
}

std::set<const rdl2::SceneObject*>
TextureCache::objectsWithoutFile(const rdl2::SceneContext& context)
{
    std::set<const rdl2::SceneObject*> objects;
    std::lock_guard<std::mutex> lock(gWaitingMutex);
    const auto waiting = gWaiting.find(&context);
    if (waiting == gWaiting.end()) return objects;
    for (const auto& entry : waiting->second) {
        const Target& target = entry.first;
        if (target.first->get(rdl2::AttributeKey<rdl2::String>(*target.second)).empty()) objects.insert(target.first);
    }
    return objects;
}

void
TextureCache::assign(const rdl2::SceneContext& context)
{
    std::map<Target, Request> requests;
    {
        std::lock_guard<std::mutex> lock(gWaitingMutex);
        const auto waiting = gWaiting.find(&context);
        if (waiting == gWaiting.end()) return;
        requests.swap(waiting->second);
        gWaiting.erase(waiting);
    }
    for (const auto& entry : requests) {
        const std::string path = entry.second.path();
        rdl2::SceneObject::UpdateGuard guard(entry.first.first);
        entry.first.first->set(rdl2::AttributeKey<rdl2::String>(*entry.first.second), path);
    }
}

} // namespace hdMoonray
