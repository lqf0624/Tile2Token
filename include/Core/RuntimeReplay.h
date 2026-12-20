#pragma once
#include "Core/JsonValue.h"
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>
namespace TileSim::Core {
struct RankFailover {
    std::string failed_device, standby_device;
    uint64_t detection_ps = 0, ready_after_ps = 0, retry_backoff_ps = 0, timeout_ps = 0;
    bool weights_preloaded = false;
    uint64_t max_attempts = 0;
};
struct RuntimeInterruption {
    std::string request_id;
    uint64_t after_output_tokens = 0, resume_delay_ps = 0;
    std::string cache_policy = "retain";
    std::optional<RankFailover> rank_failover;
};
std::vector<RuntimeInterruption> parse_runtime_interruptions(const JsonObject &root);
std::string runtime_interruptions_json(const std::vector<RuntimeInterruption> &program);
void validate_runtime_interruptions(const std::vector<RuntimeInterruption> &program);
struct RuntimeReplayCall {
    std::string call_id, batch_id, iteration_id;
    bool prefill = true;
    std::vector<std::string> request_ids;
    std::map<std::string, uint64_t> token_begin, token_end;
};
struct RuntimeReplayProgram {
    std::string source_id;
    std::vector<RuntimeReplayCall> calls;
    bool enabled() const {
        return !source_id.empty();
    }
};
RuntimeReplayProgram parse_runtime_replay(const JsonObject &root);
std::string runtime_replay_json(const RuntimeReplayProgram &program);
void validate_runtime_replay(const RuntimeReplayProgram &program);
} // namespace TileSim::Core
