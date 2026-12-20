#pragma once
#include "Core/CalibrationProfiles.h"
#include "Core/JsonValue.h"
namespace TileSim::Core {
DeviceProfileCondition parse_device_profile_condition(const JsonObject&);
DevicePerformanceProfile parse_device_performance_profile(const JsonObject&);
std::string profile_json(const JsonValue&);
}
