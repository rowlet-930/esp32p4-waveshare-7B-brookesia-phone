#pragma once

#include <string>

inline constexpr char MUSIC_APP_NAME[] = "音乐播放器";
void register_music_app();
bool open_music_file(const std::string &path);
