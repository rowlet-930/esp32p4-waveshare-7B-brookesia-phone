#pragma once

#include <string>
#include "file_manager_fs.hpp"
#include "recording_dsp.hpp"

namespace voice_recording {

enum class State { Idle, Starting, Recording, Saving, Saved, Error };

struct Status {
    State state = State::Idle;
    unsigned seconds = 0;
    unsigned left = 0;
    unsigned right = 0;
    Spectrum spectrum{};
    std::string last_file;
    const char *message = nullptr;
};

bool start(file_manager::Volume volume, bool denoise);
void stop();
Status status();
// The caller holds internal_storage_lock().
bool uses_path(const std::string &path);

} // namespace voice_recording
