#pragma once

#include "Core/JsonValue.h"
#include "Core/TextSupport.h"
#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <string>

namespace TileSim::Core {

struct RequestBoundaryCost {
    std::string profile_id;
    uint64_t ingress_base_ps = 0;
    uint64_t ingress_per_other_request_ps = 0;
    uint64_t delivery_base_ps = 0;
    uint64_t delivery_per_other_request_ps = 0;
    uint64_t first_token_delivery_ps = 0;

    // Zero retains v1 independent per-request service. In v2 a single
    // ingress worker releases a bounded cohort atomically.
    uint64_t ingress_batch_limit = 0;
    // A closed API transaction. The caller enqueues the whole input before stepping.
    bool submit_all = false;
    // A burst first traverses the asynchronous front end. A single worker
    // then makes each request ready independently of the running model call.
    uint64_t enqueue_request_ps = 0;
    uint64_t enqueue_token_ps = 0;
    // A non-extending handoff window starts at the first pending submission.
    uint64_t handoff_window_ps = 0;

    // v3: independent preparation workers, then a serial engine submission.
    uint64_t prepare_workers = 0;
    uint64_t prepare_request_ps = 0;
    uint64_t prepare_token_ps = 0;
    uint64_t response_member_ps = 0;
    uint64_t write_ps = 0;
    // Serialized only on stream creation. Independent propagation after
    // writing is still priced by first_token_delivery_ps.
    uint64_t first_write_ps = 0;

    bool enabled() const {
        return !profile_id.empty();
    }
};

inline RequestBoundaryCost parse_request_boundary_cost(const JsonObject &parent) {
    const auto it = parent.find("request_boundary_cost");
    if (it == parent.end())
        return {};
    const auto &obj = it->second.as_object();
    const auto schema = get_string(obj, "schema_version", "");
    const bool submit_all = schema == "tilesim.request_boundary_cost.submit_all.v1";
    const bool grouped = submit_all || schema == "tilesim.request_boundary_cost.v2";
    const bool window = schema == "tilesim.request_boundary_cost.pipeline.v2";
    const bool concurrent = schema == "tilesim.request_boundary_cost.pipeline.v3";
    const bool stream_open = concurrent && obj.count("first_write_ps");
    const bool pipeline =
        concurrent || window || schema == "tilesim.request_boundary_cost.pipeline.v1";
    if ((!pipeline && !grouped && schema != "tilesim.request_boundary_cost.v1") ||
        obj.size() != (concurrent ? 15U + stream_open
                       : window   ? 10U
                       : pipeline ? 9U
                       : grouped  ? 8U
                                  : 7U))
        throw std::invalid_argument("REQUEST_BOUNDARY_COST_SCHEMA_INVALID");
    const auto id = get_string(obj, "profile_id", "");
    if (id.empty() || id.size() > 256 || id.find_first_not_of(" \t\r\n") == std::string::npos)
        throw std::invalid_argument("REQUEST_BOUNDARY_COST_PROFILE_REQUIRED");
    const auto parse_ps = [&](const char *key) {
        const auto value = obj.at(key).as_number();
        if (!std::isfinite(value) || value < 0 || value > 1.0e12 || std::floor(value) != value)
            throw std::invalid_argument(std::string("REQUEST_BOUNDARY_COST_INVALID: ") + key);
        return static_cast<uint64_t>(value);
    };
    const auto workers = concurrent ? parse_ps("prepare_workers") : 0;
    if (concurrent && (!workers || workers > 256))
        throw std::invalid_argument("REQUEST_PREPARATION_WORKERS_INVALID");
    const auto limit = grouped ? parse_ps("ingress_batch_limit") : 0;
    if (grouped && (!limit || !parse_ps("ingress_base_ps")))
        throw std::invalid_argument("REQUEST_INGRESS_GROUP_INVALID");
    if (window && !parse_ps("handoff_window_ps"))
        throw std::invalid_argument("REQUEST_HANDOFF_WINDOW_REQUIRED");
    if (pipeline && !parse_ps("enqueue_request_ps"))
        throw std::invalid_argument("REQUEST_ENQUEUE_SERVICE_REQUIRED");
    return {id,
            parse_ps("ingress_base_ps"),
            parse_ps("ingress_per_other_request_ps"),
            parse_ps("delivery_base_ps"),
            parse_ps("delivery_per_other_request_ps"),
            parse_ps("first_token_delivery_ps"),
            limit,
            submit_all,
            pipeline ? parse_ps("enqueue_request_ps") : 0,
            pipeline ? parse_ps("enqueue_token_ps") : 0,
            (window || concurrent) ? parse_ps("handoff_window_ps") : 0,
            workers,
            concurrent ? parse_ps("prepare_request_ps") : 0,
            concurrent ? parse_ps("prepare_token_ps") : 0,
            concurrent ? parse_ps("response_member_ps") : 0,
            concurrent ? parse_ps("write_ps") : 0,
            stream_open ? parse_ps("first_write_ps") : 0};
}

inline std::string request_boundary_cost_json(const RequestBoundaryCost &cost) {
    const std::string prefix =
        cost.enqueue_request_ps
            ? (cost.prepare_workers
                   ? std::string("{\"schema_version\":\"tilesim.request_boundary_cost.pipeline."
                                 "v3\",\"prepare_workers\":") +
                         std::to_string(cost.prepare_workers) +
                         ",\"prepare_request_ps\":" + std::to_string(cost.prepare_request_ps) +
                         ",\"prepare_token_ps\":" + std::to_string(cost.prepare_token_ps) +
                         ",\"response_member_ps\":" + std::to_string(cost.response_member_ps) +
                         ",\"write_ps\":" + std::to_string(cost.write_ps) +
                         (cost.first_write_ps
                              ? ",\"first_write_ps\":" + std::to_string(cost.first_write_ps)
                              : "") +
                         ",\"handoff_window_ps\":" + std::to_string(cost.handoff_window_ps) +
                         ",\"enqueue_request_ps\":"
               : cost.handoff_window_ps
                   ? std::string("{\"schema_version\":\"tilesim.request_boundary_cost.pipeline."
                                 "v2\",\"handoff_window_ps\":") +
                         std::to_string(cost.handoff_window_ps) + ",\"enqueue_request_ps\":"
                   : std::string("{\"schema_version\":\"tilesim.request_boundary_cost.pipeline."
                                 "v1\",\"enqueue_request_ps\":")) +
                  std::to_string(cost.enqueue_request_ps) +
                  ",\"enqueue_token_ps\":" + std::to_string(cost.enqueue_token_ps)
        : cost.ingress_batch_limit
            ? std::string(cost.submit_all ? "{\"schema_version\":\"tilesim.request_boundary_cost."
                                            "submit_all.v1\",\"ingress_batch_limit\":"
                                          : "{\"schema_version\":\"tilesim.request_boundary_cost."
                                            "v2\",\"ingress_batch_limit\":") +
                  std::to_string(cost.ingress_batch_limit)
            : "{\"schema_version\":\"tilesim.request_boundary_cost.v1\"";
    return prefix + ",\"profile_id\":\"" + escape_json_string(cost.profile_id) +
           "\",\"ingress_base_ps\":" + std::to_string(cost.ingress_base_ps) +
           ",\"ingress_per_other_request_ps\":" +
           std::to_string(cost.ingress_per_other_request_ps) +
           ",\"delivery_base_ps\":" + std::to_string(cost.delivery_base_ps) +
           ",\"delivery_per_other_request_ps\":" +
           std::to_string(cost.delivery_per_other_request_ps) +
           ",\"first_token_delivery_ps\":" + std::to_string(cost.first_token_delivery_ps) + "}";
}

} // namespace TileSim::Core
