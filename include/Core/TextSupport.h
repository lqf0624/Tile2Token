#ifndef TILESIM_CORE_TEXT_SUPPORT_H
#define TILESIM_CORE_TEXT_SUPPORT_H

#include <string>

namespace TileSim {
namespace Core {

class ScopedInMemoryTextFile {
  public:
    explicit ScopedInMemoryTextFile(std::string content);
    ~ScopedInMemoryTextFile();

    ScopedInMemoryTextFile(const ScopedInMemoryTextFile &) = delete;
    ScopedInMemoryTextFile &operator=(const ScopedInMemoryTextFile &) = delete;
    ScopedInMemoryTextFile(ScopedInMemoryTextFile &&) = delete;
    ScopedInMemoryTextFile &operator=(ScopedInMemoryTextFile &&) = delete;

    const std::string &path() const noexcept;

  private:
    std::string content_;
    std::string path_;
};

std::string escape_json_string(const std::string &value);
std::string read_text_file_or_throw(const std::string &path);
std::string read_text_file_or_empty(const std::string &path);
bool write_text_file(const std::string &path, const std::string &content);

} // namespace Core
} // namespace TileSim

#endif // TILESIM_CORE_TEXT_SUPPORT_H
