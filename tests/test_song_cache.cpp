// Songs kept in memory (audio/song_cache.h): a song reads whole on a thread and plays from memory, what is not
// read yet is silence (no wait), a second get is the same song with no new read, the budget lets the song used
// longest ago go, and the threads end with their songs. Made-up files; no disc and no audio device are needed.

#include "test_framework.h"

#include "audio/song_cache.h"

#include <SDL3/SDL_timer.h>

#include <algorithm>
#include <atomic>
#include <memory>

using namespace gt3r;
using audio::SongBuffer;
using audio::SongCache;

namespace {

constexpr size_t kChunk = 4096;

u8 byte_at(u64 i) { return u8((i * 7 + (i >> 8)) & 0xFF); }

struct Fake {
    std::atomic<int> reads{0};
    std::atomic<bool> hold{false}; // the source waits while this is set
    SongBuffer::ReadFn fn() {
        return [this](u64 off, void* out, size_t len) {
            ++reads;
            while (hold) SDL_Delay(1);
            for (size_t i = 0; i < len; ++i) static_cast<u8*>(out)[i] = byte_at(off + i);
        };
    }
};

bool matches(SongBuffer& b, u64 off, size_t len) {
    Bytes got(len);
    b.read(off, got.data(), len);
    for (size_t i = 0; i < len; ++i)
        if (got[i] != byte_at(off + i)) return false;
    return true;
}

} // namespace

TEST(song_buffer_reads_the_file_and_plays_it_in_order) {
    Fake fake;
    SongBuffer b(fake.fn(), 300 * 1000, kChunk);
    CHECK(b.wait_filled(300 * 1000, 5000));
    CHECK(b.filled() == 300 * 1000);
    for (u64 off = 0; off < 300 * 1000; off += 4096) CHECK(matches(b, off, size_t(std::min<u64>(4096, 300 * 1000 - off))));
    CHECK(b.underruns() == 0);
    // (a loop back to the start reads nothing more)
    const int reads = fake.reads;
    CHECK(matches(b, 0, 4096));
    CHECK(int(fake.reads) == reads);
}

TEST(song_buffer_gives_silence_not_a_wait_for_what_is_not_read) {
    Fake fake;
    fake.hold = true;
    SongBuffer b(fake.fn(), 300 * 1000, kChunk);
    Bytes got(1000, 0xAA);
    const Uint64 t0 = SDL_GetTicks();
    b.read(50, got.data(), got.size()); // (the source holds: nothing of it is there)
    CHECK(SDL_GetTicks() - t0 < 500);
    CHECK(std::all_of(got.begin(), got.end(), [](u8 x) { return x == 0; }));
    CHECK(b.underruns() >= 1u);
    CHECK(!b.wait_filled(kChunk, 20)); // (and a wait for it times out)
    fake.hold = false;
    CHECK(b.wait_filled(kChunk, 5000));
}

TEST(song_buffer_ends_with_its_thread_even_mid_read) {
    Fake fake;
    {
        SongBuffer b(fake.fn(), 3000 * 1000, kChunk);
        for (int i = 0; i < 2000 && fake.reads == 0; ++i) SDL_Delay(1);
        CHECK(fake.reads > 0);
    } // (the destructor stops it and waits for the piece it was reading)
    const int after = fake.reads;
    SDL_Delay(30);
    CHECK(int(fake.reads) == after);
}

TEST(song_cache_keeps_a_song_and_reads_it_once) {
    Fake fake;
    SongCache cache(1u << 30);
    int made = 0;
    auto make = [&] { return ++made, fake.fn(); };
    auto a = cache.get(&fake, "race_1", 100 * 1000, make);
    CHECK(a->wait_filled(100 * 1000, 5000));
    const int reads = fake.reads;
    auto b = cache.get(&fake, "race_1", 100 * 1000, make); // (the same song: the one kept)
    CHECK(a.get() == b.get());
    CHECK(made == 1 && int(fake.reads) == reads);
    auto c = cache.get(&fake, "race_2", 50 * 1000, make); // (another song, another owner)
    CHECK(c.get() != a.get() && made == 2);
    CHECK(cache.count() == 2 && cache.bytes() == 150 * 1000);
}

TEST(song_cache_over_its_budget_lets_the_oldest_go_but_not_a_song_playing) {
    Fake fake;
    SongCache cache(250 * 1000);
    auto make = [&] { return fake.fn(); };
    auto first = cache.get(&fake, "a", 100 * 1000, make); // (playing: this holds it)
    cache.get(&fake, "b", 100 * 1000, make);
    cache.get(&fake, "a", 100 * 1000, make); // (a used again: b is now the oldest)
    cache.get(&fake, "c", 100 * 1000, make); // (300 KB: over 250)
    CHECK(cache.count() == 2 && cache.bytes() == 200 * 1000);
    CHECK(cache.get(&fake, "a", 100 * 1000, make).get() == first.get()); // (a stayed)
    CHECK(first->wait_filled(100 * 1000, 5000));
    CHECK(matches(*first, 0, 4096));
    cache.clear(); // (every thread stops; the one held plays on from memory)
    CHECK(cache.count() == 0);
    CHECK(matches(*first, 0, 4096));
}

TEST(song_cache_clear_stops_the_threads) {
    Fake fake;
    SongCache cache(1u << 30);
    cache.get(&fake, "a", 3000 * 1000, [&] { return fake.fn(); });
    for (int i = 0; i < 2000 && fake.reads == 0; ++i) SDL_Delay(1);
    cache.clear();
    const int after = fake.reads;
    SDL_Delay(30);
    CHECK(int(fake.reads) == after);
}
