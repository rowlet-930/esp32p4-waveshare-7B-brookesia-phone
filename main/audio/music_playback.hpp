#pragma once

#include <string>

namespace music_playback {

enum class State { Idle, Loading, Playing, Paused, Finished, Error };

struct Status {
    State state = State::Idle;
    unsigned seconds = 0;
    unsigned total_seconds = 0;
    const char *error = nullptr;
};

bool play(const std::string &path);
void seek(unsigned seconds);
void toggle_pause();
void stop();
void set_volume(int volume);
Status status();

// The caller holds internal_storage_lock().
bool uses_path(const std::string &path);

} // namespace music_playback
