#ifndef TILESIM_CORE_TRACE_KIND_DETECTION_H
#define TILESIM_CORE_TRACE_KIND_DETECTION_H

#include <string>

namespace TileSim {
namespace Core {

std::string normalize_s2_trace_kind_arg(const std::string &value);
std::string infer_s2_trace_kind_from_content(const std::string &path);

} // namespace Core
} // namespace TileSim

#endif // TILESIM_CORE_TRACE_KIND_DETECTION_H
