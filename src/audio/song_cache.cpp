#include "audio/song_cache.h"

#include "base/log.h"

#include <algorithm>
#include <chrono>
#include <cstring>

namespace gt3r::audio {

SongBuffer::SongBuffer(ReadFn source, u64 size, size_t chunk)
    : source_(std::move(source)), size_(size), chunk_(chunk), buf_(std::make_unique_for_overwrite<u8[]>(size_t(size))) {
    if (size_ > 0) thread_ = std::thread([this] { run(); });
}

SongBuffer::~SongBuffer() {
    {
        std::lock_guard lock(mutex_);
        stop_ = true;
    }
    wake_.notify_all();
    if (thread_.joinable()) thread_.join();
    if (underruns()) LOG_WARN("Music: a song ran dry %u times", underruns());
}

void SongBuffer::run() {
    u64 at = 0;
    while (at < size_) {
        {
            std::lock_guard lock(mutex_);
            if (stop_) return;
        }
        const size_t n = size_t(std::min<u64>(chunk_, size_ - at));
        try {
            source_(at, buf_.get() + at, n);
        } catch (const std::exception& e) {
            LOG_WARN("Music: a song's read failed: %s", e.what());
            std::lock_guard lock(mutex_);
            failed_ = true;
            wake_.notify_all();
            return;
        }
        at += n;
        {
            std::lock_guard lock(mutex_);
            filled_.store(at, std::memory_order_release);
        }
        wake_.notify_all();
        // (a pause between pieces: the main thread's reads of the card go between them)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

bool SongBuffer::wait_filled(u64 n, int ms) const {
    n = std::min(n, size_);
    std::unique_lock lock(mutex_);
    wake_.wait_for(lock, std::chrono::milliseconds(ms), [&] { return failed_ || filled() >= n; });
    return filled() >= n;
}

void SongBuffer::read(u64 offset, void* out, size_t len) {
    u8* o = static_cast<u8*>(out);
    const u64 have = filled();
    size_t done = 0;
    if (offset < have) {
        done = size_t(std::min<u64>(len, have - offset));
        std::memcpy(o, buf_.get() + offset, done);
    }
    if (done < len) {
        std::memset(o + done, 0, len - done);
        if (offset + done < size_) underruns_.fetch_add(1, std::memory_order_relaxed); // (not the end of the file)
    }
}

std::shared_ptr<SongBuffer> SongCache::get(const void* owner, const std::string& path, u64 size,
                                           const std::function<SongBuffer::ReadFn()>& make_source) {
    std::lock_guard lock(mutex_);
    for (auto it = items_.begin(); it != items_.end(); ++it)
        if (it->owner == owner && it->path == path) {
            items_.splice(items_.begin(), items_, it);
            return items_.front().buffer;
        }
    auto buffer = std::make_shared<SongBuffer>(make_source(), size);
    items_.push_front({owner, path, buffer});
    u64 total = 0;
    for (const Item& i : items_) total += i.buffer->size();
    while (total > budget_ && items_.size() > 1) { // (the oldest goes; the new one stays whatever its size)
        total -= items_.back().buffer->size();
        items_.pop_back();
    }
    return buffer;
}

void SongCache::clear() {
    std::list<Item> gone;
    {
        std::lock_guard lock(mutex_);
        gone = std::move(items_);
        items_.clear();
    }
    gone.clear(); // (the threads stop here, outside the lock)
}

u64 SongCache::bytes() const {
    std::lock_guard lock(mutex_);
    u64 total = 0;
    for (const Item& i : items_) total += i.buffer->size();
    return total;
}

size_t SongCache::count() const {
    std::lock_guard lock(mutex_);
    return items_.size();
}

SongCache& song_cache() {
    static SongCache cache(512ull << 20);
    return cache;
}

} // namespace gt3r::audio
