#pragma once

#include <filesystem>

int msaeDumpAllTexturesFromPaks(const std::filesystem::path &gameDataDir,
                                const std::filesystem::path &outDir);
