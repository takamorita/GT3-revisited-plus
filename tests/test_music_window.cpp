// A song read through a window (audio/music_window.h): what it gives is the file's bytes, in order, from the start,
// after a loop back to it and after a jump; bytes not read yet are silence, not a wait; it ends with its thread.
// A made-up file gives the bytes; no disc and no audio device are needed.

#include "test_framework.h"

#include "audio/music_window.h"

#include <SDL3/SDL_timer.h>

#include <algorithm>
#include <atomic>
#include <memory>

using namespace gt3r;
using audio::MusicWindow;

namespace {

constexpr size_t kSize = 700 * 1000;
constexpr size_t kHead = 100 * 1000;
constexpr size_t kChunk = 4096, kAhead = 64 * 1024;

u8 byte_at(u64 i) { return u8((i * 7 + (i >> 8)) & 0xFF); }

struct Fake {
    std::atomic<int> reads{0};
    std::atomic<bool> hold{false}; // the source waits while this is set
    MusicWindow::ReadFn fn() {
        return [this](u64 off, void* out, size_t len) {
            ++reads;
            while (hold) SDL_Delay(1);
            for (size_t i = 0; i < len; ++i) static_cast<u8*>(out)[i] = byte_at(off + i);
        };
    }
};

std::shared_ptr<const Bytes> head_of(size_t n) {
    auto h = std::make_shared<Bytes>(n);
    for (size_t i = 0; i < n; ++i) (*h)[i] = byte_at(i);
    return h;
}

bool matches(MusicWindow& w, u64 off, size_t len) {
    Bytes got(len);
    w.read(off, got.data(), len);
    for (size_t i = 0; i < len; ++i)
        if (got[i] != byte_at(off + i)) return false;
    return true;
}

// Reads on until the window has the bytes (for a thread that has had time to read them), at most ~2 s.
bool eventually(MusicWindow& w, u64 off, size_t len) {
    for (int i = 0; i < 2000; ++i) {
        Bytes got(len);
        w.read(off, got.data(), len);
        bool ok = true;
        for (size_t k = 0; k < len && ok; ++k) ok = got[k] == byte_at(off + k);
        if (ok) return true;
        SDL_Delay(1);
    }
    return false;
}

} // namespace

TEST(music_window_plays_the_file_in_order) {
    Fake fake;
    MusicWindow w(fake.fn(), kSize, head_of(kHead), kChunk, kAhead);
    // (block by block, as the stream reads, with a little time between them for the thread)
    constexpr size_t kBlock = 2048 * 2;
    for (u64 off = 0; off < kSize; off += kBlock) {
        const size_t len = size_t(std::min<u64>(kBlock, kSize - off));
        CHECK(eventually(w, off, len));
    }
}

TEST(music_window_loops_back_to_the_head_without_reading) {
    Fake fake;
    MusicWindow w(fake.fn(), kSize, head_of(kHead), kChunk, kAhead);
    CHECK(eventually(w, kHead + 1000, 4096));
    CHECK(eventually(w, 500000, 4096)); // (a jump far ahead: the window moves there)
    CHECK(eventually(w, 0, 4096));      // (the loop: the head, kept)
    CHECK(matches(w, 0, kHead));
    CHECK(eventually(w, kHead, 8192)); // (and on after it: the window starts again behind the head)
}

TEST(music_window_gives_silence_not_a_wait_when_the_thread_is_behind) {
    Fake fake;
    fake.hold = true;
    MusicWindow w(fake.fn(), kSize, head_of(kHead), kChunk, kAhead);
    Bytes got(1000, 0xAA);
    const Uint64 t0 = SDL_GetTicks();
    w.read(kHead + 10, got.data(), got.size()); // (the source holds: nothing of it is there)
    CHECK(SDL_GetTicks() - t0 < 500);
    CHECK(std::all_of(got.begin(), got.end(), [](u8 b) { return b == 0; }));
    CHECK(w.underruns() >= 1u);
    fake.hold = false; // (let the thread go; the destructor joins it)
}

TEST(music_window_ends_with_its_thread_even_mid_read) {
    Fake fake;
    {
        MusicWindow w(fake.fn(), kSize, head_of(kHead), kChunk, kAhead);
        for (int i = 0; i < 2000 && fake.reads == 0; ++i) SDL_Delay(1);
        CHECK(fake.reads > 0);
    } // (the destructor stops it and waits for the piece it was reading)
    const int after = fake.reads;
    SDL_Delay(30);
    CHECK(int(fake.reads) == after); // nothing reads on after it is gone
}

TEST(music_window_a_file_inside_the_head_needs_no_thread) {
    Fake fake;
    MusicWindow w(fake.fn(), kHead, head_of(kHead), kChunk, kAhead);
    CHECK(matches(w, 0, kHead));
    CHECK(int(fake.reads) == 0);
}
