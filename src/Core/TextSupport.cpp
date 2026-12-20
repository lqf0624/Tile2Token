#include "Core/TextSupport.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace TileSim {
namespace Core {
namespace {

thread_local std::map<std::string, const std::string *> in_memory_text_files;
std::atomic<uint64_t> next_in_memory_text_file_id{0U};

const std::string *find_in_memory_text_file(const std::string &path) {
    const auto found = in_memory_text_files.find(path);
    return found == in_memory_text_files.end() ? nullptr : found->second;
}

} // namespace

ScopedInMemoryTextFile::ScopedInMemoryTextFile(std::string content)
    : content_(std::move(content)),
      path_("tilesim-verified-memory://" +
            std::to_string(next_in_memory_text_file_id.fetch_add(1U))) {
    if (!in_memory_text_files.emplace(path_, &content_).second) {
        throw std::runtime_error("failed to register in-memory text snapshot");
    }
}

ScopedInMemoryTextFile::~ScopedInMemoryTextFile() {
    in_memory_text_files.erase(path_);
}

const std::string &ScopedInMemoryTextFile::path() const noexcept {
    return path_;
}

std::string escape_json_string(const std::string &value) {
    std::ostringstream out;
    for (const char ch : value) {
        switch (ch) {
        case '\\':
            out << "\\\\";
            break;
        case '"':
            out << "\\\"";
            break;
        case '\b':
            out << "\\b";
            break;
        case '\f':
            out << "\\f";
            break;
        case '\n':
            out << "\\n";
            break;
        case '\r':
            out << "\\r";
            break;
        case '\t':
            out << "\\t";
            break;
        default:
            if (static_cast<unsigned char>(ch) < 0x20U) {
                constexpr char hexadecimal[] = "0123456789abcdef";
                const unsigned char value = static_cast<unsigned char>(ch);
                out << "\\u00" << hexadecimal[(value >> 4U) & 0x0FU]
                    << hexadecimal[value & 0x0FU];
            } else {
                out << ch;
            }
            break;
        }
    }
    return out.str();
}

std::string read_text_file_or_throw(const std::string &path) {
    if (const std::string *content = find_in_memory_text_file(path)) {
        return *content;
    }
    std::ifstream in(path);
    if (!in.is_open()) {
        throw std::runtime_error("failed to open file: " + path);
    }

    std::stringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

std::string read_text_file_or_empty(const std::string &path) {
    if (const std::string *content = find_in_memory_text_file(path)) {
        return *content;
    }
    std::ifstream in(path);
    if (!in.is_open()) {
        return "";
    }

    std::stringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

bool write_text_file(const std::string &path, const std::string &content) {
    const std::filesystem::path filesystem_path(path);
    const auto parent = filesystem_path.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent);
    }

    std::ofstream out(path, std::ios::trunc);
    if (!out.is_open()) {
        return false;
    }

    out << content;
    out.close();
    return out.good();
}

} // namespace Core
} // namespace TileSim
