// A song read ahead on a thread (audio/music_ahead.h): taken by the play of the song it was started for, let go
// for another, and gone when the disc closes. A tiny GT3.VOL gives the file; no audio device is needed.

#include "test_framework.h"

#include "audio/music_ahead.h"
#include "disc/volume.h"
#include "vfs/vfs.h"

#include <SDL3/SDL_timer.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <string>

using namespace gt3r;

namespace {

constexpr size_t kSector = 2048; // (GT3.VOL's, disc/volume.h)

// A GT3.VOL with one file, "a" (4 bytes in sector 1): the header, a root directory and the file's node and name.
class OneFileVolume : public Reader {
public:
    OneFileVolume() : bytes_(kSector + 4, 0) {
        wr(0x00, Volume::kMagic);
        wr(0x08, 0x32);       // the table of contents' size
        wr(0x14, 0x01000000); // the root: a directory
        wr(0x18, 2);          // its parent link and the file
        wr(0x1C, 0x14);
        wr(0x20, 0x24);
        wr(0x24, 0x30); // the file: its name's offset, plain
        wr(0x28, 1);    // sector
        wr(0x2C, 4);    // size
        bytes_[0x30] = u8(~'a');
        bytes_[0x31] = 0xFF;
        std::memcpy(bytes_.data() + kSector, "data", 4);
    }
    u64 size() const override { return bytes_.size(); }
    const std::string& path() const override { return path_; }
    void read_at(u64 offset, void* out, size_t len) override {
        std::memset(out, 0, len);
        if (offset >= bytes_.size()) return;
        std::memcpy(out, bytes_.data() + offset, std::min<size_t>(len, bytes_.size() - size_t(offset)));
    }

private:
    void wr(size_t at, u32 v) {
        for (size_t i = 0; i < 4; ++i) bytes_[at + i] = u8(v >> (8 * i));
    }
    Bytes bytes_;
    std::string path_ = "one file";
};

} // namespace

TEST(music_ahead_taken_by_the_play_of_its_song) {
    OneFileVolume file;
    Volume vol(file, 0, file.size());
    auto vfs = std::make_shared<Vfs>(&vol);
    audio::start_music_ahead(vfs, "a");
    audio::start_music_ahead(vfs, "a"); // (one under way, or not taken yet: nothing more starts)
    std::shared_ptr<Bytes> got = audio::take_music_ahead(vfs.get(), "a");
    CHECK(got && std::string(got->begin(), got->end()) == "data");
    CHECK(!audio::take_music_ahead(vfs.get(), "a")); // (taken: the next play reads its own)
}

TEST(music_ahead_waits_for_its_own_song) {
    OneFileVolume file;
    Volume vol(file, 0, file.size());
    auto vfs = std::make_shared<Vfs>(&vol);
    audio::start_music_ahead(vfs, "a");
    // The plays of other songs (the start jingle plays before the race song) do not take it, and do not let it go.
    CHECK(!audio::take_music_ahead(vfs.get(), "b"));
    const Vfs other(nullptr);
    CHECK(!audio::take_music_ahead(&other, "a"));
    CHECK(audio::take_music_ahead(vfs.get(), "a") != nullptr);
}

TEST(music_ahead_not_played_gives_way_to_the_next) {
    OneFileVolume file;
    Volume vol(file, 0, file.size());
    auto vfs = std::make_shared<Vfs>(&vol);
    auto vfs2 = std::make_shared<Vfs>(&vol); // (another disc's: the song of the first is never played)
    audio::start_music_ahead(vfs, "a");
    std::shared_ptr<Bytes> got;
    for (int i = 0; i < 400 && !got; ++i) { // (the first read finishes, then this one starts)
        audio::start_music_ahead(vfs2, "a");
        got = audio::take_music_ahead(vfs2.get(), "a");
        if (!got) SDL_Delay(5);
    }
    CHECK(got != nullptr);
    audio::forget_music_ahead();
}

TEST(music_ahead_gone_when_the_disc_closes) {
    OneFileVolume file;
    Volume vol(file, 0, file.size());
    auto vfs = std::make_shared<Vfs>(&vol);
    const std::weak_ptr<Vfs> seen = vfs;
    audio::start_music_ahead(vfs, "a");
    vfs.reset();
    CHECK(!seen.expired()); // (the thread keeps the disc while it reads)
    audio::forget_music_ahead(); // (App::close_disc)
    CHECK(seen.expired());
    CHECK(!audio::take_music_ahead(nullptr, "a"));
}
