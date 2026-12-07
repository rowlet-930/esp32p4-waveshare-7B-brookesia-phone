#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace file_manager {

enum class Action { Mount, Eject, List, Info, Rename, NewFolder, Paste, Remove, Format };
enum class Volume { Internal, Sd };

const char *root_path(Volume volume);
bool is_audio_path(const std::string &path);

struct Entry {
    std::string name;
    bool directory;
};

struct Job {
    Action action;
    Volume volume;
    std::string directory;
    std::string path;
    std::string name;
    size_t page = 0;
    std::vector<Entry> entries;
    bool available = true;
    bool mounted = false;
    bool listed = false;
    bool has_next = false;
    uint64_t total_bytes = 0;
    uint64_t free_bytes = 0;
    std::string info;
    std::string error;
    bool music_only = false;
};

void execute(Job &job);

} // namespace file_manager
