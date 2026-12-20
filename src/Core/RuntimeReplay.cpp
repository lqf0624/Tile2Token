#include "Core/RuntimeReplay.h"
#include "Core/TextSupport.h"
#include <cmath>
#include <set>
#include <sstream>
#include <stdexcept>
namespace TileSim::Core {
namespace {
void need(bool ok) {
    if (!ok)
        throw std::runtime_error("RUNTIME_REPLAY_INVALID");
}
std::string identity(const JsonObject &o, const char *key) {
    auto it = o.find(key);
    need(it != o.end() && it->second.is_string());
    auto value = it->second.as_string();
    need(!value.empty() && value.find_first_not_of(" \t\r\n") != std::string::npos);
    return value;
}
uint64_t integer(const JsonObject &o, const char *key, double maximum = 2097152) {
    auto it = o.find(key);
    need(it != o.end() && it->second.is_number());
    const auto value = it->second.as_number();
    need(std::isfinite(value) && value >= 0 && value <= maximum && std::floor(value) == value);
    return static_cast<uint64_t>(value);
}
void keys(const JsonObject &o, const std::set<std::string> &expected) {
    need(o.size() == expected.size());
    for (const auto &[key, value] : o) {
        (void)value;
        need(expected.count(key) != 0);
    }
}
} // namespace
void validate_runtime_replay(const RuntimeReplayProgram &p) {
    if (!p.enabled()) {
        need(p.calls.empty());
        return;
    }
    need(!p.calls.empty() && p.calls.size() <= 100000);
    std::set<std::string> calls, batches, iterations;
    for (const auto &c : p.calls) {
        need(!c.call_id.empty() && !c.batch_id.empty() && !c.iteration_id.empty() &&
             calls.insert(c.call_id).second && batches.insert(c.batch_id).second &&
             iterations.insert(c.iteration_id).second);
        const std::set<std::string> members(c.request_ids.begin(), c.request_ids.end());
        need(!members.empty() && members.size() == c.request_ids.size() &&
             c.token_begin.size() == members.size() && c.token_end.size() == members.size());
        for (const auto &id : members) {
            need(!id.empty() && c.token_begin.count(id) && c.token_end.count(id));
            need(c.token_end.at(id) > c.token_begin.at(id) && c.token_end.at(id) <= 1048576);
            need(c.prefill || c.token_end.at(id) == c.token_begin.at(id) + 1);
        }
    }
}
RuntimeReplayProgram parse_runtime_replay(const JsonObject &root) {
    RuntimeReplayProgram p;
    auto it = root.find("runtime_replay");
    if (it == root.end())
        return p;
    need(it->second.is_object());
    const auto &o = it->second.as_object();
    keys(o, {"schema_version", "source_id", "calls"});
    need(identity(o, "schema_version") == "tilesim.runtime_replay.v1");
    p.source_id = identity(o, "source_id");
    need(o.at("calls").is_array());
    for (const auto &row : o.at("calls").as_array()) {
        need(row.is_object());
        const auto &r = row.as_object();
        keys(r, {"call_id", "batch_id", "iteration_id", "phase", "members"});
        RuntimeReplayCall c;
        c.call_id = identity(r, "call_id");
        c.batch_id = identity(r, "batch_id");
        c.iteration_id = identity(r, "iteration_id");
        const auto phase = identity(r, "phase");
        need(phase == "prefill" || phase == "decode");
        c.prefill = phase == "prefill";
        need(r.at("members").is_array());
        for (const auto &item : r.at("members").as_array()) {
            need(item.is_object());
            const auto &m = item.as_object();
            keys(m, {"request_id", "token_begin", "token_end"});
            const auto id = identity(m, "request_id");
            c.request_ids.push_back(id);
            c.token_begin[id] = integer(m, "token_begin");
            c.token_end[id] = integer(m, "token_end");
        }
        p.calls.push_back(std::move(c));
    }
    validate_runtime_replay(p);
    return p;
}
std::string runtime_replay_json(const RuntimeReplayProgram &p) {
    validate_runtime_replay(p);
    std::ostringstream out;
    out << "{\"schema_version\":\"tilesim.runtime_replay.v1\",\"source_id\":\""
        << escape_json_string(p.source_id) << "\",\"calls\":[";
    for (size_t i = 0; i < p.calls.size(); ++i) {
        const auto &c = p.calls[i];
        if (i)
            out << ',';
        out << "{\"call_id\":\"" << escape_json_string(c.call_id) << "\",\"batch_id\":\""
            << escape_json_string(c.batch_id) << "\",\"iteration_id\":\""
            << escape_json_string(c.iteration_id) << "\",\"phase\":\""
            << (c.prefill ? "prefill" : "decode") << "\",\"members\":[";
        for (size_t j = 0; j < c.request_ids.size(); ++j) {
            const auto &id = c.request_ids[j];
            if (j)
                out << ',';
            out << "{\"request_id\":\"" << escape_json_string(id)
                << "\",\"token_begin\":" << c.token_begin.at(id)
                << ",\"token_end\":" << c.token_end.at(id) << '}';
        }
        out << "]}";
    }
    out << "]}";
    return out.str();
}
void validate_runtime_interruptions(const std::vector<RuntimeInterruption> &program) {
    if (program.size() > 100000)
        throw std::runtime_error("RUNTIME_INTERRUPTION_LIMIT");
    std::set<std::pair<std::string, uint64_t>> identities;
    for (const auto &item : program) {
        if (item.request_id.empty() || !item.after_output_tokens ||
            item.after_output_tokens > 1048576 || item.resume_delay_ps > 9007199254740991ULL ||
            (item.cache_policy != "retain" && item.cache_policy != "recompute") ||
            !identities.emplace(item.request_id, item.after_output_tokens).second)
            throw std::runtime_error("RUNTIME_INTERRUPTION_INVALID");
        if (!item.rank_failover) continue;
        const auto &f = *item.rank_failover;
        constexpr uint64_t limit = 9007199254740991ULL;
        if (program.size() != 1 || item.cache_policy != "recompute" || !item.resume_delay_ps ||
            f.failed_device.empty() || f.standby_device.empty() || f.failed_device == f.standby_device ||
            !f.weights_preloaded || !f.detection_ps || !f.retry_backoff_ps || !f.timeout_ps ||
            !f.max_attempts || f.max_attempts > 256 || f.detection_ps > limit ||
            f.retry_backoff_ps > limit || f.timeout_ps > limit || f.ready_after_ps > limit)
            throw std::runtime_error("RANK_FAILOVER_INVALID");
    }
}
std::vector<RuntimeInterruption> parse_runtime_interruptions(const JsonObject &root) {
    std::vector<RuntimeInterruption> out;
    const auto it = root.find("runtime_interruptions");
    if (it == root.end())
        return out;
    need(it->second.is_array());
    for (const auto &value : it->second.as_array()) {
        need(value.is_object());
        const auto &row = value.as_object();
        std::set<std::string> fields{"request_id", "after_output_tokens", "resume_delay_ps", "cache_policy"};
        if (row.count("rank_failover")) fields.insert("rank_failover");
        keys(row, fields);
        out.push_back({identity(row, "request_id"), integer(row, "after_output_tokens"),
                       integer(row, "resume_delay_ps", 9007199254740991.),
                       identity(row, "cache_policy")});
        if (row.count("rank_failover")) {
            need(row.at("rank_failover").is_object());
            const auto &f = row.at("rank_failover").as_object();
            keys(f, {"failed_device", "standby_device", "detection_ps", "ready_after_ps",
                     "retry_backoff_ps", "timeout_ps", "weights_preloaded", "max_attempts"});
            constexpr double limit = 9007199254740991.;
            need(f.at("weights_preloaded").is_bool());
            out.back().rank_failover = RankFailover{
                identity(f, "failed_device"), identity(f, "standby_device"),
                integer(f, "detection_ps", limit), integer(f, "ready_after_ps", limit),
                integer(f, "retry_backoff_ps", limit), integer(f, "timeout_ps", limit),
                f.at("weights_preloaded").as_bool(), integer(f, "max_attempts", 256)};
        }
    }
    validate_runtime_interruptions(out);
    return out;
}
std::string runtime_interruptions_json(const std::vector<RuntimeInterruption> &program) {
    validate_runtime_interruptions(program);
    std::ostringstream out;
    out << '[';
    for (size_t i = 0; i < program.size(); ++i) {
        if (i)
            out << ',';
        const auto &item = program[i];
        out << "{\"request_id\":\"" << escape_json_string(item.request_id)
            << "\",\"after_output_tokens\":" << item.after_output_tokens
            << ",\"resume_delay_ps\":" << item.resume_delay_ps << ",\"cache_policy\":\""
            << item.cache_policy << "\"";
        if (item.rank_failover) {
            const auto &f = *item.rank_failover;
            out << ",\"rank_failover\":{\"failed_device\":\"" << escape_json_string(f.failed_device)
                << "\",\"standby_device\":\"" << escape_json_string(f.standby_device)
                << "\",\"detection_ps\":" << f.detection_ps << ",\"ready_after_ps\":" << f.ready_after_ps
                << ",\"retry_backoff_ps\":" << f.retry_backoff_ps << ",\"timeout_ps\":" << f.timeout_ps
                << ",\"weights_preloaded\":true,\"max_attempts\":" << f.max_attempts << "}";
        }
        out << "}";
    }
    out << ']';
    return out.str();
}
} // namespace TileSim::Core
