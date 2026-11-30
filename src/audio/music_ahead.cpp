#include "audio/music_ahead.h"

#include "audio/music_window.h"
#include "base/log.h"
#include "vfs/vfs.h"

#include <algorithm>
#include <chrono>
#include <future>
#include <mutex>
#include <system_error>

namespace gt3r::audio {

namespace {

struct Ahead {
    std::mutex mutex;
    const Vfs* vfs = nullptr;
    std::string path;
    std::future<std::shared_ptr<Bytes>> work;
};

Ahead& ahead() {
    static Ahead a;
    return a;
}

} // namespace

void start_music_ahead(std::shared_ptr<Vfs> vfs, const std::string& path) {
    if (!vfs || path.empty()) return;
    Ahead& a = ahead();
    std::lock_guard lock(a.mutex);
    if (a.work.valid()) {
        // One under way is left; one done and not taken (for a song that did not play) gives way to this one.
        if (a.vfs == vfs.get() && a.path == path) return;
        if (a.work.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
        a.work = {};
    }
    const Vfs* key = vfs.get();
    try {
        // (`vfs` is kept by the thread: the disc may be closed meanwhile.)
        a.work = std::async(std::launch::async, [vfs = std::move(vfs), path]() -> std::shared_ptr<Bytes> {
            try {
                if (const Volume::Entry* e = disc_music_entry(*vfs, path)) { // (a song of the disc: its start only)
                    Bytes head(std::min<size_t>(e->size, MusicWindow::kHeadBytes));
                    vfs->base()->read_range(*e, 0, head.data(), head.size());
                    return std::make_shared<Bytes>(std::move(head));
                }
                std::optional<Bytes> bytes = vfs->read(path);
                if (bytes) return std::make_shared<Bytes>(std::move(*bytes));
            } catch (const std::exception& e) {
                LOG_WARN("Music: %s not read ahead: %s", path.c_str(), e.what());
            }
            return nullptr;
        });
    } catch (const std::system_error& e) { // no thread to give: the song is read when it starts
        LOG_WARN("Music: %s not read ahead: %s", path.c_str(), e.what());
        return;
    }
    a.vfs = key, a.path = path;
}

std::shared_ptr<Bytes> take_music_ahead(const Vfs* vfs, const std::string& path) {
    Ahead& a = ahead();
    std::unique_lock lock(a.mutex);
    if (!a.work.valid()) return nullptr;
    if (a.vfs != vfs || a.path != path) return nullptr; // (kept for the song it was read for: not this play)
    std::future<std::shared_ptr<Bytes>> work = std::move(a.work);
    lock.unlock();
    std::shared_ptr<Bytes> bytes = work.get(); // (waits for it; one for another song is let go)
    return bytes;
}

void forget_music_ahead() {
    std::future<std::shared_ptr<Bytes>> work;
    {
        std::lock_guard lock(ahead().mutex);
        work = std::move(ahead().work);
    }
    if (work.valid()) work.wait();
}

} // namespace gt3r::audio
