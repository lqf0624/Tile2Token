#include "Core/DeviceCommandProgram.h"
#include "Core/JsonValue.h"

#include <cmath>
#include <stdexcept>

namespace TileSim::Core {
namespace {
void need(bool ok, const char *reason) {
    if (!ok)
        throw std::runtime_error(std::string("DEVICE_COMMAND_PROGRAM_INVALID: ") + reason);
}

std::string text(const JsonObject &object, const char *key) {
    const auto it = object.find(key);
    need(it != object.end() && it->second.is_string() && !it->second.as_string().empty() &&
             it->second.as_string().size() <= 4096,
         "bounded nonempty string required");
    return it->second.as_string();
}

uint64_t integer(const JsonValue &value) {
    need(value.is_number(), "integer required");
    const auto number = value.as_number();
    need(std::isfinite(number) && number >= 0 && number <= 1073741824 &&
             std::floor(number) == number,
         "bounded nonnegative integer required");
    return static_cast<uint64_t>(number);
}

void keys(const JsonObject &object, const std::set<std::string> &required) {
    need(object.size() == required.size(), "missing or unknown field");
    for (const auto &key : required)
        need(object.count(key), "missing or unknown field");
}

void rename_command(FragmentResourceIntent &intent, const std::string &suffix) {
    auto &f = intent.fragment;
    f.fragment_id += "::" + suffix;
    f.local_partition_id += "::" + suffix;
    f.operation_kind += "__" + suffix;
    auto &task = *intent.device_task;
    task.task_id = f.fragment_id + "::device";
    task.fragment_id = f.fragment_id;
    task.operation_kind = f.operation_kind;
}
} // namespace

DeviceCommandProgram parse_device_command_program(const std::string &json) {
    need(!json.empty() && json.size() <= size_t{16} * 1024 * 1024, "invalid program size");
    const auto root = JsonParser(json).parse();
    need(root.is_object(), "object required");
    const auto &object = root.as_object();
    keys(object, {"schema_version", "source_id", "source_mode", "cost_boundary", "rules"});
    need(text(object, "schema_version") == "tilesim.device_command_program.v1",
         "unsupported schema");
    need(text(object, "cost_boundary") == "matrix_kernel_only",
         "matrix-only cost boundary required");
    DeviceCommandProgram program;
    program.source_id = text(object, "source_id");
    program.source_mode = text(object, "source_mode");
    need(program.source_mode == "real_trace" || program.source_mode == "synthetic_trace",
         "unsupported source mode");
    const auto &rules = object.at("rules");
    need(rules.is_array() && !rules.as_array().empty() && rules.as_array().size() <= 10000,
         "invalid rule count");
    for (const auto &item : rules.as_array()) {
        need(item.is_object(), "rule object required");
        const auto &fields = item.as_object();
        keys(fields, {"phase", "operation", "m", "n", "k", "setup_bytes", "kernel_commands",
                      "split_k_parts", "implementation"});
        const auto phase = text(fields, "phase"), operation = text(fields, "operation");
        const auto m = integer(fields.at("m")), n = integer(fields.at("n")),
                   k = integer(fields.at("k"));
        need((phase == "prefill" || phase == "decode") &&
                 operation.find("::") == std::string::npos && m && n && k && m <= 1048576 &&
                 n <= 1048576 && k <= 1048576,
             "invalid phase, operator, or matrix geometry");
        DeviceCommandRule rule;
        rule.implementation = text(fields, "implementation");
        rule.kernel_commands = integer(fields.at("kernel_commands"));
        rule.split_k_parts = integer(fields.at("split_k_parts"));
        const auto &setup = fields.at("setup_bytes");
        need(setup.is_array() && setup.as_array().size() <= 32, "invalid preparation sequence");
        for (const auto &value : setup.as_array()) {
            const auto bytes = integer(value);
            need(bytes > 0, "positive preparation writes required");
            rule.setup_bytes.push_back(bytes);
        }
        need((rule.kernel_commands == 1 && rule.split_k_parts == 1) ||
                 (rule.kernel_commands == 2 && rule.split_k_parts > 1 &&
                  rule.split_k_parts <= 128 && k % rule.split_k_parts == 0),
             "one matrix command or evenly partitioned Split-K required");
        need(program.rules
                 .emplace(DeviceCommandCoordinate{phase == "prefill", operation, m, n, k},
                          std::move(rule))
                 .second,
             "ambiguous implementation rule");
    }
    return program;
}

std::vector<FragmentResourceIntent>
expand_device_command_program(const DeviceCommandProgram &program, bool prefill,
                              uint64_t element_bytes,
                              const std::vector<FragmentResourceIntent> &input,
                              std::map<std::string, DeviceCommandIdentity> &identities,
                              std::set<DeviceCommandCoordinate> &consumed) {
    std::vector<FragmentResourceIntent> result;
    result.reserve(input.size());
    for (auto current : input) {
        if (!current.device_task) {
            result.push_back(std::move(current));
            continue;
        }
        auto &task = *current.device_task;
        const auto pos = task.operation_kind.rfind("::");
        const auto operation =
            pos == std::string::npos ? task.operation_kind : task.operation_kind.substr(pos + 2);
        const DeviceCommandCoordinate coordinate{prefill, operation, task.matrix_m, task.matrix_n,
                                                 task.matrix_k};
        const auto selected = program.rules.find(coordinate);
        if (selected == program.rules.end()) {
            result.push_back(std::move(current));
            continue;
        }
        const auto &[is_prefill, op, m, n, k] = coordinate;
        (void)is_prefill;
        (void)op;
        const auto &rule = selected->second;
        need(task.kernel_family == "matmul" && !task.kernel_launch && !task.kernel_expanded &&
                 !task.performance_selection && !task.declared_service_ps &&
                 !current.kv_operation && !current.collective_operation &&
                 current.buffer_outputs.empty() && task.matrix_batch_count == 1 &&
                 task.scalar_flops == 0 && task.flop_count == static_cast<double>(2 * m * n * k),
             "generated unfused matrix with independent device service required");
        const auto logical_id = current.fragment.fragment_id;
        const auto track = [&](const FragmentResourceIntent &command) {
            need(identities
                     .emplace(command.fragment.fragment_id,
                              DeviceCommandIdentity{logical_id, rule.implementation})
                     .second,
                 "duplicate command identity");
        };
        track(current);
        consumed.insert(selected->first);
        task.kernel_key += "/device-command/" + rule.implementation;

        for (size_t i = 0; i < rule.setup_bytes.size(); ++i) {
            const auto bytes = rule.setup_bytes[i];
            auto prepare = current;
            rename_command(prepare, "workspace_init_" + std::to_string(i));
            auto &f = prepare.fragment;
            f.tensor_shape = f.tensor_extent = {bytes};
            f.tensor_offset = {0};
            auto &setup = *prepare.device_task;
            setup.kind = S4::DeviceTaskKind::Memory;
            setup.flop_count = setup.scalar_flops = 0;
            setup.memory_bytes = setup.kernel_size = bytes;
            setup.matrix_m = setup.matrix_n = setup.matrix_k = 0;
            setup.kernel_family = "workspace_init";
            setup.kernel_key += "/workspace-init";
            setup.shape = {bytes};
            track(prepare);
            current.fragment.dependency_fragment_ids.push_back(f.fragment_id);
            result.push_back(std::move(prepare));
        }
        if (rule.kernel_commands == 2) {
            auto partial = current;
            rename_command(partial, "split_partial");
            auto &matrix = *partial.device_task;
            matrix.matrix_k = k / rule.split_k_parts;
            matrix.matrix_batch_count = rule.split_k_parts;
            // FP32 partials, with input/output widths from the logical model.
            const auto partial_bytes = 4 * rule.split_k_parts * m * n;
            matrix.memory_bytes = element_bytes * (m * k + k * n) + partial_bytes;
            matrix.kernel_key += "/split-partial";
            track(partial);

            // Only the reduction completes the original logical fragment.
            current.fragment.operation_kind += "__split_reduce";
            current.fragment.dependency_fragment_ids = {partial.fragment.fragment_id};
            task.operation_kind = current.fragment.operation_kind;
            task.kernel_family = "elementwise";
            task.matrix_k = 0;
            task.flop_count = task.scalar_flops =
                static_cast<double>((rule.split_k_parts - 1) * m * n);
            task.memory_bytes = partial_bytes + element_bytes * m * n;
            task.kernel_key += "/split-reduce";
            result.push_back(std::move(partial));
        }
        result.push_back(std::move(current));
    }
    for (auto &intent : result)
        intent.expected_fragment_count_for_call = result.size();
    return result;
}
} // namespace TileSim::Core
