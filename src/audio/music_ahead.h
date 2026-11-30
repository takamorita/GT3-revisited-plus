#pragma once

// A race song read ahead (the file of a song that is not streamed from the disc image: a compressed one, or one
// from a mod or a folder). Reading it whole (and unpacking it) on the main thread, as AudioEngine::play_music
// does, stopped the race for about 150 ms on a Switch each time a song started, so the song that plays next is
// read on a thread while the current one plays, and play_music takes the result. RaceMusic::prefetch_next
// starts it (race/race_audio.h); the disc may be closed meanwhile (App::close_disc: forget_music_ahead).

#include "base/bytes.h"

#include <memory>
#include <string>

namespace gt3r {
class Vfs;
}

namespace gt3r::audio {

// Starts reading `path` on a thread (the thread keeps `vfs`). Nothing starts while another read is under way
// or has not been taken (play_music then reads its own song as before).
void start_music_ahead(std::shared_ptr<Vfs> vfs, const std::string& path);

// (A song of the disc image is read only as far as its start, MusicWindow::kHeadBytes: the rest comes through the
// window, audio/music_window.h.)
// The song `path` of `vfs` as the thread read it (waiting for it if it is still reading); null when none was
// started for it, or it could not read it. A read for another song is let go.
std::shared_ptr<Bytes> take_music_ahead(const Vfs* vfs, const std::string& path);

// Waits for the read and lets go of what it made (the disc closes; nothing stays in memory).
void forget_music_ahead();

} // namespace gt3r::audio
