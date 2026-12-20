#include "S0_Workload/WorkloadModel.h"

namespace TileSim {
namespace Workload {

std::string to_string(InputMode mode) {
    return mode == InputMode::Synthetic ? "synthetic" : "replay";
}

} // namespace Workload
} // namespace TileSim
