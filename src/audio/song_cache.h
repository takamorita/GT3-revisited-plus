#pragma once

// Songs kept in memory, for a disc whose reads must not happen on the audio thread (the Switch's SD card: a read
// there left gaps in the sound). A song of the disc image is read whole once, on a thread of its own in small pieces
// with a pause between them, and then stays: the next play of it (a race song comes round again) reads nothing.
// Playing reads only memory; a part the thread has not read yet plays as silence (counted), never a wait. The cache
// holds at most a budget of bytes (512 MiB on the Switch, which has about 2 GB spare: the disc's whole music is
// 330 MB); beyond it the song used longest ago goes (one that is playing stays alive in its stream).

#include "base/bytes.h"

#include <atomic>
#include <condition_variable>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace gt3r::audio {

class SongBuffer {
public:
    using ReadFn = std::function<void(u64 offset, void* out, size_t len)>;
    // Starts reading `size` bytes through `source` (only on its own thread) in pieces of `chunk`.
    SongBuffer(ReadFn source, u64 size, size_t chunk = 64 * 1024);
    ~SongBuffer(); // stops the thread (waits for the piece it is reading)
    SongBuffer(const SongBuffer&) = delete;
    SongBuffer& operator=(const SongBuffer&) = delete;

    u64 size() const { return size_; }
    u64 filled() const { return filled_.load(std::memory_order_acquire); }
    // Waits until the first `n` bytes are read (false: not within `ms`, or the read failed).
    bool wait_filled(u64 n, int ms) const;
    const u8* data() const { return buf_.get(); } // (valid up to filled())
    // Copies [offset, offset + len); what is not read yet (or past the end) is zeros, counted in underruns().
    void read(u64 offset, void* out, size_t len);
    u32 underruns() const { return underruns_.load(std::memory_order_relaxed); }

private:
    void run();

    ReadFn source_;
    u64 size_;
    size_t chunk_;
    std::unique_ptr<u8[]> buf_;
    std::atomic<u64> filled_{0};
    std::atomic<u32> underruns_{0};
    mutable std::mutex mutex_;
    mutable std::condition_variable wake_;
    bool stop_ = false, failed_ = false;
    std::thread thread_;
};

class SongCache {
public:
    explicit SongCache(u64 budget_bytes) : budget_(budget_bytes) {}
    // The song `path` of `owner` (any key for the disc), started if it is not there. `make_source` is called only
    // then, under the cache's lock.
    std::shared_ptr<SongBuffer> get(const void* owner, const std::string& path, u64 size,
                                    const std::function<SongBuffer::ReadFn()>& make_source);
    void clear(); // (the disc closes: every thread stops)
    u64 bytes() const;
    size_t count() const;

private:
    struct Item {
        const void* owner;
        std::string path;
        std::shared_ptr<SongBuffer> buffer;
    };
    mutable std::mutex mutex_;
    std::list<Item> items_; // most recently used first
    u64 budget_;
};

SongCache& song_cache(); // the app's (512 MiB)

} // namespace gt3r::audio
