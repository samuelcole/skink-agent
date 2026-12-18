#pragma once
#include <filesystem>

void initializePlatform();
void lockStore(const std::filesystem::path &directory);
void saveStore(const std::filesystem::path &path, const std::string &data);
