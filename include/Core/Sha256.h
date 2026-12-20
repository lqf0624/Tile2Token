#pragma once

#include <string>

namespace TileSim::Core {

std::string sha256_content(const std::string &content);
// Hash a binary file of at most 64 MiB. Throws on a missing or unreadable file.
std::string sha256_file(const std::string &path);

} // namespace TileSim::Core
