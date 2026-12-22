#pragma once

#include <sys/types.h>

#include <cstdint>
#include <string>
#include <vector>

namespace Utils {

pid_t getSurfaceFlingerPid(std::string& error);
bool stabilizeSurfaceFlingerPid(pid_t& pid, std::string& error);

int acquireLock(const char* path, std::string& error);
bool writeUniqueLibrary(const std::vector<uint8_t>& elf,
                        const std::string& directory,
                        std::string& path,
                        std::string& error);

bool absoluteExecutablePath(const char* argv0, std::string& path,
                            std::string& error);
std::string format(const char* format, ...);
std::string errorString(int value);

} // namespace Utils
