#include "Core/TraceKindDetection.h"

#include "Core/TextSupport.h"

#include <algorithm>
#include <cctype>
#include <stdexcept>

namespace TileSim {
namespace Core {

namespace {

std::string to_lower_copy(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](const unsigned char character) {
        return static_cast<char>(std::tolower(character));
    });
    return value;
}

} // namespace

std::string normalize_s2_trace_kind_arg(const std::string &value) {
    std::string lowered = to_lower_copy(value);
    if (lowered.empty() || lowered == "auto") {
        return lowered;
    }
    if (lowered == "execution" || lowered == "s2_execution") {
        return "s2_execution";
    }
    if (lowered == "kernel" || lowered == "s2_kernel") {
        return "s2_kernel";
    }
    return "";
}

std::string infer_s2_trace_kind_from_content(const std::string &path) {
    const std::string content = read_text_file_or_empty(path);
    if (content.empty()) {
        throw std::runtime_error("failed to read S2 trace for content-based trace-kind detection");
    }

    const bool has_nodes = content.find("\"nodes\"") != std::string::npos;
    const bool has_kernels = content.find("\"kernels\"") != std::string::npos;
    if (has_nodes == has_kernels) {
        throw std::runtime_error("unable to infer S2 trace kind from content; use --trace-kind "
                                 "execution or --trace-kind kernel");
    }
    return has_kernels ? "s2_kernel" : "s2_execution";
}

} // namespace Core
} // namespace TileSim
