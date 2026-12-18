#pragma once
#include <filesystem>
#include <string_view>

std::filesystem::path nativePath(std::string_view utf8);
void initializePlatform();
void lockStore(const std::filesystem::path &directory);
void saveStore(const std::filesystem::path &path, const std::string &data);
