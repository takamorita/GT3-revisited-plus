#pragma once

// A song's file read through a window, for a disc whose reads must not happen on the audio thread (the Switch's SD
// card: a read there left gaps in the sound). The first part of the file (`head`, read ahead by music_ahead.h) stays
// in memory, so a start and a loop back to it need no read; behind it a thread keeps a few hundred KB-to-1 MB of the
// file read in front of the playing position, in small pieces with a pause between them. read() only copies from
// memory. A song is then never held whole (a race song is 10-18 MB; the ADPCM plays at about 50 KB a second).

#include "base/bytes.h"
#include "disc/volume.h"

#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace gt3r {
class Vfs;
} // namespace gt3r

namespace gt3r::audio {

// The disc file `path` of `vfs` when a song can be read in pieces from the disc image: an uncompressed one that no
// mod or folder replaces; else null.
const Volume::Entry* disc_music_entry(const Vfs& vfs, const std::string& path);

class MusicWindow {
public:
    using ReadFn = std::function<void(u64 offset, void* out, size_t len)>;
    static constexpr size_t kHeadBytes = 1u << 20; // what music_ahead reads of a song's start

    // `source` reads the file (only on the window's thread); `size` is the file's size; `head` its first bytes
    // (all of it, when it is shorter than kHeadBytes).
    MusicWindow(ReadFn source, u64 size, std::shared_ptr<const Bytes> head, size_t chunk = 64 * 1024,
                size_t ahead = 1u << 20);
    ~MusicWindow(); // stops the thread (waits for the piece it is reading)
    MusicWindow(const MusicWindow&) = delete;
    MusicWindow& operator=(const MusicWindow&) = delete;

    // Copies [offset, offset + len) of the file. Bytes the thread has not read yet are filled with zeros (silence)
    // rather than waited for, and counted in underruns(); a position far from the window moves it there.
    void read(u64 offset, void* out, size_t len);
    u32 underruns() const;

private:
    void run();
    void reposition(u64 at); // (locked)

    ReadFn source_;
    u64 size_;
    std::shared_ptr<const Bytes> head_;
    u64 head_n_;
    size_t chunk_, ahead_;
    std::vector<u8> ring_;
    mutable std::mutex mutex_;
    std::condition_variable wake_;
    u64 base_, end_; // the file's [base_, end_) is in ring_ (at offset % ring_.size())
    u64 epoch_ = 0;  // +1 when the window moves: a piece read meanwhile is dropped
    u32 underruns_ = 0;
    bool stop_ = false;
    std::thread thread_;
};

} // namespace gt3r::audio
