#include "audio/music_window.h"

#include "base/log.h"
#include "vfs/vfs.h"

#include <algorithm>
#include <chrono>
#include <cstring>

namespace gt3r::audio {

const Volume::Entry* disc_music_entry(const Vfs& vfs, const std::string& path) {
    if (vfs.source_of(path) != "disc") return nullptr;
    const Volume::Entry* e = vfs.base() ? vfs.base()->find(path) : nullptr;
    return e && !e->compressed ? e : nullptr;
}

MusicWindow::MusicWindow(ReadFn source, u64 size, std::shared_ptr<const Bytes> head, size_t chunk, size_t ahead)
    : source_(std::move(source)), size_(size), head_(std::move(head)), chunk_(chunk), ahead_(ahead),
      ring_(ahead + chunk) {
    head_n_ = head_ ? std::min<u64>(head_->size(), size_) : 0;
    base_ = end_ = head_n_;
    if (head_n_ < size_) thread_ = std::thread([this] { run(); });
}

MusicWindow::~MusicWindow() {
    {
        std::lock_guard lock(mutex_);
        stop_ = true;
        if (underruns_) LOG_WARN("Music: window ran dry %u times", underruns_);
    }
    wake_.notify_all();
    if (thread_.joinable()) thread_.join();
}

u32 MusicWindow::underruns() const {
    std::lock_guard lock(mutex_);
    return underruns_;
}

void MusicWindow::reposition(u64 at) {
    base_ = end_ = at;
    ++epoch_;
    wake_.notify_all();
}

void MusicWindow::run() {
    Bytes piece;
    std::unique_lock lock(mutex_);
    for (;;) {
        wake_.wait(lock, [&] { return stop_ || (end_ < size_ && end_ - base_ < ahead_); });
        if (stop_) return;
        const u64 at = end_, epoch = epoch_;
        const size_t n = size_t(std::min<u64>(chunk_, size_ - at));
        lock.unlock();
        piece.resize(n);
        bool ok = true;
        try {
            source_(at, piece.data(), n);
        } catch (const std::exception& e) {
            LOG_WARN("Music: window read failed: %s", e.what());
            ok = false;
        }
        lock.lock();
        if (!ok) { // (the rest plays as silence; the window waits for a move or the end)
            wake_.wait(lock, [&] { return stop_ || epoch_ != epoch; });
            if (stop_) return;
            continue;
        }
        if (epoch == epoch_ && at == end_) {
            const size_t cap = ring_.size(), at_ring = size_t(at % cap), first = std::min(n, cap - at_ring);
            std::memcpy(ring_.data() + at_ring, piece.data(), first);
            if (first < n) std::memcpy(ring_.data(), piece.data() + first, n - first);
            end_ += n;
        }
        // (a pause between pieces: the main thread's reads of the card go between them)
        lock.unlock();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        lock.lock();
    }
}

void MusicWindow::read(u64 offset, void* out, size_t len) {
    u8* o = static_cast<u8*>(out);
    std::lock_guard lock(mutex_);
    bool touched_head = false, from_window = false;
    size_t done = 0;
    while (done < len) {
        const u64 p = offset + done;
        const size_t left = len - done;
        if (p < head_n_) {
            const size_t n = size_t(std::min<u64>(left, head_n_ - p));
            std::memcpy(o + done, head_->data() + p, n);
            done += n;
            touched_head = true;
        } else if (p >= base_ && p < end_) {
            const size_t n = size_t(std::min<u64>(left, end_ - p));
            const size_t cap = ring_.size(), at = size_t(p % cap), first = std::min(n, cap - at);
            std::memcpy(o + done, ring_.data() + at, first);
            if (first < n) std::memcpy(o + done + first, ring_.data(), n - first);
            done += n;
            from_window = true;
        } else {
            // Not read yet (the thread is behind: silence, counted) or far from the window (it moves here).
            if (p >= size_) {
                std::memset(o + done, 0, left);
                break;
            }
            if (p < base_ || p >= end_ + ahead_) reposition(p);
            std::memset(o + done, 0, left);
            ++underruns_;
            break;
        }
    }
    if (touched_head) {
        if (base_ != head_n_ && head_n_ < size_) reposition(head_n_); // (a loop back: the window starts again after it)
    } else if (from_window && offset > base_) {
        base_ = std::min<u64>(offset, end_); // (what was played is let go)
        wake_.notify_all();
    }
}

} // namespace gt3r::audio
