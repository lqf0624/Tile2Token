#pragma once
#include "Core/LayerAdapters.h"
#include <map>
namespace TileSim::Core {
// Index once per report; follow committed dependencies, never sum concurrent flows.
class NetworkWaitAttributor {
  public:
    explicit NetworkWaitAttributor(const S7ResourceSemanticReport &report);
    std::vector<NetworkWaitInterval> explain(const std::string &stage_start,
                                             const std::string &stage_finish) const;

  private:
    std::map<std::string, const SimulationEventContract *> events_;
    std::map<std::string, const Fabric::ExecutionRecord *> flows_;
};
} // namespace TileSim::Core
