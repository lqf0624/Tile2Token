#include "Core/AdaptiveSharedLink.h"
#include "Core/AgentOrchestration.h"
#include "Core/CanonicalTraceGeneration.h"
#include "Core/CreditLinkWindowExport.h"
#include "Core/JsonValue.h"
#include "Core/ResourceBoundaryExecution.h"
#include "Core/RuntimeCapabilities.h"
#include "Core/SimulationTypes.h"
#include "Core/TextSupport.h"
#include "Core/TileLangKernelProgram.h"
#include "Core/TracePackageAdapter.h"
#include "Core/TracePackageObjects.h"
#include "Core/TransitionalPathRegistry.h"
#include "Core/WindTunnel.h"
#include "S6_Fabric/ModularFabric.h"
#include "S8_Validation/CalibrationWorkflow.h"
#include "S9_Metrics/EvidenceContracts.h"
#ifdef TILESIM_LEGACY_FABRIC
#include "S6_Fabric/LegacyS6CliSupport.h"
#endif
#if TILESIM_ENABLE_VERILATOR_CYCLE
#include "S6_Fabric/VerilatorCreditLinkBackend.h"
#endif

#include <charconv>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>

// Simple argument parser
std::string get_arg(int argc, char *argv[], const std::string &option) {
    for (int i = 0; i < argc - 1; ++i) {
        if (std::string(argv[i]) == option) {
            return std::string(argv[i + 1]);
        }
    }
    return "";
}

int main(int argc, char *argv[]) {
#if TILESIM_ENABLE_VERILATOR_CYCLE
    TileSim::Fabric::register_live_credit_link_module();
#endif
    std::string command = argc > 1 ? std::string(argv[1]) : "";
    if (command == "run" && get_arg(argc, argv, "--trace-kind") == "resource_boundary") {
        try {
            const std::set<std::string> allowed={"--trace-kind","--trace","--topology","--from","--to","--mode","--fidelity-policy","--stop-time-ps"};
            for(int i=2;i<argc;i+=2)
                if(i+1>=argc || !allowed.count(argv[i])) throw std::invalid_argument("BOUNDARY_CLI_OPTION_UNSUPPORTED");
            const auto read = [](const std::string &path) { std::ifstream f(path); if (!f) throw std::invalid_argument("boundary input file unavailable"); return std::string(std::istreambuf_iterator<char>(f), {}); };
            const auto trace = read(get_arg(argc, argv, "--trace"));
            const auto from = get_arg(argc, argv, "--from");
            const auto to = get_arg(argc, argv, "--to");
            const auto value = TileSim::Core::JsonParser(trace).parse();
            const auto entry = TileSim::Core::get_string(value.as_object(), "entry_kind");
            const auto expected = entry == "kv_cache" ? "S3" : entry == "device" ? "S4" : "S5";
            if (from != expected || (to != expected && to != "S6") || get_arg(argc, argv, "--mode") != "dev" || get_arg(argc, argv, "--fidelity-policy") != "des" || !get_arg(argc, argv, "--trace-package").empty())
                throw std::invalid_argument("BOUNDARY_CLI_RANGE_OR_MODE_UNSUPPORTED");
            uint64_t stop = UINT64_MAX;
            const auto token = get_arg(argc, argv, "--stop-time-ps");
            if (!token.empty()) { auto parsed = std::from_chars(token.data(), token.data()+token.size(), stop); if (parsed.ec != std::errc{} || parsed.ptr != token.data()+token.size()) throw std::invalid_argument("BOUNDARY_STOP_TIME_INVALID"); }
            const auto result = TileSim::Core::execute_resource_boundary(trace, get_arg(argc, argv, "--topology"), stop, {}, to != "S6");
            std::cout << TileSim::Core::to_json(result) << '\n'; return 0;
        } catch (const std::exception &e) { std::cerr << "Error: " << e.what() << '\n'; return 1; }
    }

    std::string topo_file = get_arg(argc, argv, "--topology");
    std::string scenario_file = get_arg(argc, argv, "--scenario");
    std::string mode_arg = get_arg(argc, argv, "--mode");
    std::string from_arg = get_arg(argc, argv, "--from");
    std::string to_arg = get_arg(argc, argv, "--to");
    std::string boundary_arg = get_arg(argc, argv, "--boundary");
    std::string trace_file = get_arg(argc, argv, "--trace");
    if (command == "version" || command == "--version") {
        std::cout << "{\"version\":\"" << TILESIM_RELEASE_VERSION
                  << "\",\"calibration_status\":\"uncalibrated_prototype\"}" << '\n';
        return 0;
    }
    std::string trace_package_file = get_arg(argc, argv, "--trace-package");
    std::string verified_trace_content;
    std::string verified_partition_content;
    std::string verified_iteration_event_content;
    std::string verified_kv_event_content;
    std::string verified_network_event_content;
    std::string out_file = get_arg(argc, argv, "--out");
    std::string runtime_events_out = get_arg(argc, argv, "--runtime-events-out");
    std::string runtime_summary_out = get_arg(argc, argv, "--runtime-summary-out");
    std::string runtime_requests_out = get_arg(argc, argv, "--runtime-requests-out");
    std::string runtime_analysis_out = get_arg(argc, argv, "--runtime-analysis-out");
    std::string metrics_report_out = get_arg(argc, argv, "--metrics-report-out");
    std::string tail_report_out = get_arg(argc, argv, "--tail-report-out");
    const auto request_attribution_out = get_arg(argc, argv, "--request-attribution-out");
    const auto execution_replay_out = get_arg(argc, argv, "--execution-replay-out");
    std::string execution_envelope_out = get_arg(argc, argv, "--execution-envelope-out");
    std::string validation_report_out = get_arg(argc, argv, "--validation-report-out");
    std::string design_space_report_out = get_arg(argc, argv, "--design-space-report-out");
    std::string run_bound_des_evidence_out =
        get_arg(argc, argv, "--run-bound-des-evidence-out");
    const auto optional_des_out = get_arg(argc, argv, "--optional-run-bound-des-evidence-out");
    if (!optional_des_out.empty()) {
        if (command != "run" || !run_bound_des_evidence_out.empty()) {
            std::cerr << "Optional partitioned DES output requires run and excludes strict output\n";
            return 1;
        }
        run_bound_des_evidence_out = optional_des_out;
    }
    std::string design_space_candidates = get_arg(argc, argv, "--design-space-candidates");
    std::string source_mode_arg = get_arg(argc, argv, "--source-mode");
    std::string calibration_level_arg = get_arg(argc, argv, "--calibration-level");
    std::string claim_scope_arg = get_arg(argc, argv, "--claim-scope");
    std::string fidelity_policy_arg = get_arg(argc, argv, "--fidelity-policy");
    std::string trace_kind_arg = get_arg(argc, argv, "--trace-kind");
    std::string intent_file = get_arg(argc, argv, "--intent");
    std::string calibration_assets = get_arg(argc, argv, "--calibration-assets");
    std::string run_id_arg = get_arg(argc, argv, "--run-id");

    if (command == "run-shared-link") {
        try {
            using namespace TileSim::Core;
            if (trace_file.empty()) throw std::runtime_error("run-shared-link requires --trace");
            const auto text = read_text_file_or_throw(trace_file);
            const auto root = JsonParser(text).parse().as_object();
            if (get_string(root, "schema_version") != "tilesim.shared_link.fluid.v1" ||
                get_string(root, "time_unit") != "ps") throw std::runtime_error("SHARED_LINK_SCHEMA_OR_UNIT");
            const auto integer = [](const JsonObject& object, const std::string& key) {
                const auto token = object.at(key).as_number_token();
                if (token.empty() || token.find_first_not_of("0123456789") != std::string::npos)
                    throw std::runtime_error("SHARED_LINK_UNSIGNED_INTEGER_REQUIRED");
                const auto value = std::stoull(token);
                if (value > 1000000000ULL) throw std::runtime_error("SHARED_LINK_INPUT_LIMIT");
                return static_cast<uint64_t>(value);
            };
            std::vector<SharedLinkDemand> demands;
            for (const auto& value : root.at("demands").as_array()) {
                const auto& d=value.as_object();
                demands.push_back({get_string(d,"id"),integer(d,"arrival_ps"),integer(d,"bytes")});
            }
            if (demands.size()>3) throw std::runtime_error("SHARED_LINK_DEMAND_LIMIT");
            std::vector<SharedLinkCapacityChange> changes;
            const auto it=root.find("capacity_changes");
            if(it!=root.end())for(const auto& value:it->second.as_array()) {
                const auto& c=value.as_object();changes.push_back({integer(c,"at_ps"),integer(c,"bytes_per_ps")});
            }
            if(changes.size()>16)throw std::runtime_error("SHARED_LINK_CHANGE_LIMIT");
            auto result=simulate_adaptive_shared_link(demands,changes,integer(root,"capacity_bytes_per_ps"),get_bool(root,"adaptive",true));
            std::ostringstream report;
            report << "{\"claim_scope\":\"synthetic_consistency\",\"model\":\"integer_processor_sharing\",\"waiting_queue\":\"empty\",\"completed\":" << (result.run.completed()?"true":"false")
                   << ",\"termination\":\"" << to_string(result.run.termination)
                   << "\",\"committed_events\":" << result.run.committed_events.size()
                   << ",\"served_bytes\":" << result.served_bytes << ",\"fallback_count\":" << result.fallback_count << ",\"completion_ps\":{";
            bool first=true;
            for(const auto& [id,time]:result.completion_ps){if(!first)report<<',';first=false;report<<'"'<<escape_json_string(id)<<"\":"<<time;}
            report << "},\"handoffs\":["; first=true;
            for(const auto& b:result.boundaries){if(!first)report<<',';first=false;
                report<<"{\"at_ps\":"<<b.at_ps<<",\"capacity_bytes_per_ps\":"<<b.capacity_bytes_per_ps<<",\"active_flows\":"<<b.remaining_bytes.size()<<",\"detailed\":"<<(b.detailed?"true":"false")<<",\"remaining_bytes\":{";
                bool f=true;for(const auto& [id,left]:b.remaining_bytes){if(!f)report<<',';f=false;report<<'"'<<escape_json_string(id)<<"\":"<<left;}
                report << "},\"retired_completion_ids\":[";f=true;for(const auto& id:b.completed_dependencies){if(!f)report<<',';f=false;report<<'"'<<escape_json_string(id)<<'"';}report<<"]}";
            }
            report<<"]}";
            std::cout<<report.str()<<'\n';
            if(!out_file.empty()&&!write_text_file(out_file,report.str()))return 1;
            return result.run.completed()?0:1;
        } catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
    }

    if (command != "run" && !request_attribution_out.empty()) {
        std::cerr << "--request-attribution-out requires the run command\n";
        return 1;
    }
    if (command != "run" && !execution_replay_out.empty()) {
        std::cerr << "--execution-replay-out requires the run command\n";
        return 1;
    }
    if (command != "run" && !get_arg(argc, argv, "--execution-partitions").empty()) {
        std::cerr << "--execution-partitions requires the run command\n";
        return 1;
    }
    if (command == "run-kernel-program") {
        try {
            std::set<std::string> options;
            for(int i=2;i<argc;i+=2)
                if(i+1>=argc || (std::string(argv[i])!="--trace" && std::string(argv[i])!="--out" && std::string(argv[i])!="--checkpoint-in" && std::string(argv[i])!="--checkpoint-out" && std::string(argv[i])!="--stop-time-ps" && std::string(argv[i])!="--max-events") || !options.insert(argv[i]).second)
                    throw std::runtime_error("KERNEL_CLI_OPTION_UNSUPPORTED_OR_DUPLICATED");
            if(trace_file.empty() || out_file.empty()) throw std::runtime_error("run-kernel-program requires --trace and --out");
            std::ifstream existing(out_file);if(existing.good())throw std::runtime_error("kernel output already exists");
            TileSim::Core::TileLangKernelRunOptions run_options;
            const auto checkpoint_in=get_arg(argc,argv,"--checkpoint-in"),checkpoint_out=get_arg(argc,argv,"--checkpoint-out");
            run_options.save_checkpoint=!checkpoint_out.empty();
            if(!checkpoint_in.empty())run_options.checkpoint=TileSim::Core::read_text_file_or_throw(checkpoint_in);
            const auto parse_limit=[](const std::string& text){size_t pos=0;if(text.empty() || text.find_first_not_of("0123456789")!=std::string::npos)throw std::runtime_error("KERNEL_CLI_INTEGER");const auto v=std::stoull(text,&pos);if(pos!=text.size())throw std::runtime_error("KERNEL_CLI_INTEGER");return v;};
            if(options.count("--stop-time-ps"))run_options.stop_time_ps=parse_limit(get_arg(argc,argv,"--stop-time-ps"));
            if(options.count("--max-events"))run_options.max_events=parse_limit(get_arg(argc,argv,"--max-events"));
            if(!checkpoint_out.empty()){std::ifstream old(checkpoint_out);if(old.good() || std::filesystem::weakly_canonical(std::filesystem::absolute(checkpoint_out))==std::filesystem::weakly_canonical(std::filesystem::absolute(out_file)))throw std::runtime_error("kernel checkpoint output already exists or aliases result");}
            const auto exclusive_write=[](const std::string& path,const std::string& data){
                auto* file=std::fopen(path.c_str(),"wx");if(!file)throw std::runtime_error("KERNEL_OUTPUT_EXCLUSIVE_CREATE_FAILED");
                const bool written=std::fwrite(data.data(),1,data.size(),file)==data.size();const bool closed=std::fclose(file)==0;
                if(!written || !closed)throw std::runtime_error("KERNEL_OUTPUT_WRITE_FAILED");
            };
            const auto execution=TileSim::Core::run_tilelang_kernel_program(TileSim::Core::read_text_file_or_throw(trace_file),run_options);
            const auto& result=execution.report;
            if(!checkpoint_out.empty() && !execution.checkpoint.empty())exclusive_write(checkpoint_out,execution.checkpoint);
            exclusive_write(out_file,result);
            const auto value=TileSim::Core::JsonParser(result).parse();
            std::cout<<"{\"completed\":"<<(TileSim::Core::get_bool(value.as_object(),"completed",false)?"true":"false")<<"}\n";
            return TileSim::Core::get_bool(value.as_object(),"completed",false) ||
                   (!checkpoint_out.empty() && !execution.checkpoint.empty() && TileSim::Core::get_string(value.as_object(),"termination")=="boundary_reached")?0:1;
        } catch(const std::exception& error){std::cerr<<error.what()<<'\n';return 1;}
    }

    if (command == "refine-credit-link") {
#if TILESIM_ENABLE_VERILATOR_CYCLE
        try {
            using namespace TileSim;
            const auto selection_path = get_arg(argc, argv, "--window-config");
            if (trace_file.empty() || topo_file.empty() || selection_path.empty() || out_file.empty() || !trace_package_file.empty())
                throw std::runtime_error("refine-credit-link requires --trace <workload>, --topology, --window-config and --out");
            Core::TraceLoader loader;
            Core::S7HostRequest request;
            auto &input = request.execution_request;
            input.range.mode = Core::ExecutionMode::Dev;
            input.range.from_subsystem = Core::SubsystemId::S0;
            input.range.to_subsystem = Core::SubsystemId::S6;
            input.requested_fidelity_tier = Core::FidelityTier::DES;
            input.s0_trace = loader.load_s0_workload_trace(trace_file, &input.trace_provenance);
            input.topology = loader.load_topology_spec(topo_file);
            const auto config = Core::JsonParser(Core::read_text_file_or_throw(selection_path)).parse();
            if (!config.is_object()) throw std::runtime_error("window config must be an object");
            const auto selection = Core::parse_credit_link_selection(config.as_object());
            const auto host = Core::S7Host().execute(request);
            const auto exported = Core::export_credit_link_window(host, selection, Fabric::VerilatorCreditLinkBackend::toolchain_identity());
            const auto refined = Fabric::VerilatorCreditLinkBackend().run(exported.window, exported.messages);
            std::ostringstream artifact;
            artifact << "{\"input\":" << Core::to_json(exported) << ",\"result\":" << Core::to_json(refined.window_result)
                     << ",\"measurement_boundary\":{\"cycle\":" << refined.measurement_boundary.cycle
                     << ",\"accepted_bytes\":" << refined.measurement_boundary.accepted_bytes
                     << ",\"delivered_bytes\":" << refined.measurement_boundary.delivered_bytes
                     << ",\"link_pipeline_occupancy\":" << refined.measurement_boundary.link_pipeline_occupancy
                     << ",\"receive_buffer_occupancy_flits\":" << refined.measurement_boundary.receive_buffer_occupancy_flits << "},\"message_completions\":[";
            bool first_completion = true;
            for (const auto &snapshot : refined.cycle_snapshots) {
                if (!snapshot.completion_valid) continue;
                if (!first_completion) artifact << ',';
                first_completion = false;
                artifact << "{\"message_id\":" << snapshot.completion_message_id
                         << ",\"absolute_cycle\":" << snapshot.cycle
                         << ",\"phase\":\"" << (snapshot.cycle <= exported.window.warm_up_cycles ? "warm_up" :
                             snapshot.cycle <= exported.window.warm_up_cycles + exported.window.measurement_cycles ? "measurement" : "drain")
                         << "\"}";
            }
            artifact << "]}";
            if (!Core::write_text_file(out_file, artifact.str())) throw std::runtime_error("cannot write RTL refinement artifact");
            std::cout << Core::to_json(refined.window_result) << '\n';
            return refined.window_result.result.succeeded() ? 0 : 1;
        } catch (const std::exception &error) {
            std::cerr << "Error: " << error.what() << '\n';
            return 1;
        }
#else
        std::cerr << "Error: CYCLE_BACKEND_UNAVAILABLE: rebuild with TILESIM_ENABLE_VERILATOR_CYCLE=ON\n";
        return 1;
#endif
    }

    if (command == "evidence-map") {
        std::cout << TileSim::S9::report_field_evidence_map_json() << '\n';
        return 0;
    }

    if (command == "calibrate") {
        if (calibration_assets.empty()) {
            std::cerr << "Error: calibrate requires --calibration-assets <manifest>." << '\n';
            return 1;
        }
        const TileSim::S8::CalibrationAssetLoadResult loaded =
            TileSim::S8::load_calibration_asset_manifest(calibration_assets);
        if (!loaded.result.succeeded()) {
            const std::string detail = loaded.result.errors.empty()
                                           ? "calibration manifest load failed"
                                           : loaded.result.errors.front().message;
            std::cerr << "Error: " << detail << '\n';
            return 1;
        }
        const TileSim::S8::CalibrationWorkflowReport report =
            TileSim::S8::run_calibration_workflow(loaded.manifest);
        std::cout << TileSim::S8::to_json(report) << '\n';
        return report.status == "passed" ? 0 : 1;
    }

    if (command == "orchestrate") {
        if (intent_file.empty()) {
            std::cerr << "Error: orchestrate requires --intent <structured-intent>." << '\n';
            return 1;
        }
        const TileSim::Core::AgentOrchestrationReport report =
            TileSim::Core::orchestrate_agent_intent_file(intent_file);
        std::cout << TileSim::Core::to_json(report) << '\n';
        return report.status == "completed" ? 0 : 1;
    }

    if (command == "capabilities") {
        std::cout << TileSim::Core::to_json(TileSim::Core::discover_runtime_capabilities()) << '\n';
        return 0;
    }

    if (command == "paths") {
        const auto &registry = TileSim::Core::transitional_path_registry();
        std::cout << "{\"report_kind\":\"transitional_path_registry\",\"paths\":[";
        for (size_t index = 0; index < registry.size(); ++index) {
            const auto &record = registry[index];
            if (index > 0) {
                std::cout << ",";
            }
            std::cout << "{"
                      << "\"path_name\":\"" << record.path_name << "\","
                      << "\"classification\":\"" << record.classification_label << "\","
                      << "\"preferred_entrypoint\":\"" << record.preferred_entrypoint << "\","
                      << "\"allowed_for_default_execution\":"
                      << (record.allowed_for_default_execution ? "true" : "false") << ","
                      << "\"retirement_trigger\":\"" << record.retirement_trigger << "\""
                      << "}";
        }
        std::cout << "]}" << '\n';
        return 0;
    }

    if (command == "inspect-trace-package") {
        if (trace_package_file.empty()) {
            std::cerr << "Error: inspect-trace-package requires --trace-package <manifest>."
                      << '\n';
            return 1;
        }
        const TileSim::Core::TracePackageLoadResult loaded =
            TileSim::Core::load_trace_package_manifest(trace_package_file);
        std::cout << TileSim::Core::to_json(loaded) << '\n';
        if (!loaded.valid)
            return 1;
        const TileSim::Core::TracePackageObjectLoadResult objects =
            TileSim::Core::load_trace_package_objects(loaded.package);
        return objects.valid ? 0 : 1;
    }

    if (command == "generate") {
        try {
            if (trace_file.empty() || out_file.empty()) {
                std::cerr
                    << "Error: generate mode requires --trace <input-file> and --out <output-file>."
                    << '\n';
                return 1;
            }
            if (boundary_arg != "S0" && boundary_arg != "S1" && boundary_arg != "S2" &&
                boundary_arg != "S3" && boundary_arg != "S4" && boundary_arg != "S5") {
                std::cerr
                    << "Error: generate mode currently supports --boundary S0, --boundary S1, "
                       "--boundary S2, --boundary S3, --boundary S4, or --boundary S5 only."
                    << '\n';
                return 1;
            }

            const TileSim::Core::GeneratedTraceArtifact artifact =
                TileSim::Core::generate_canonical_trace_from_synthetic_s0(boundary_arg, trace_file);
            std::string error_message;
            const TileSim::Core::GeneratedTraceWriteResult write_result =
                TileSim::Core::write_generated_trace_artifact(artifact, out_file, &error_message);
            if (!error_message.empty()) {
                std::cerr << "Error: " << error_message << '\n';
                return 1;
            }
            std::cout << write_result.summary_json << '\n';
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "Error: failed to generate canonical trace: " << ex.what() << '\n';
            return 1;
        }
    }

    if (command == "run") {
        try {
            if (!trace_file.empty() && !trace_package_file.empty()) {
                std::cerr << "Error: run accepts either --trace or --trace-package, not both."
                          << '\n';
                return 1;
            }
            TileSim::Core::WindTunnelRunRequest run_request;
            if (!trace_package_file.empty()) {
                const TileSim::Core::TracePackageLoadResult loaded =
                    TileSim::Core::load_trace_package_manifest(trace_package_file);
                if (!loaded.valid) {
                    std::cout << TileSim::Core::to_json(loaded) << '\n';
                    std::cerr << "Error: Trace package validation failed." << '\n';
                    return 1;
                }
                const bool external_execution_partitions_available =
                    !get_arg(argc, argv, "--execution-partitions").empty();
                const TileSim::Core::TracePackageObjectLoadResult objects =
                    TileSim::Core::load_trace_package_objects(
                        loaded.package, external_execution_partitions_available);
                if (!objects.valid) {
                    std::cout << TileSim::Core::to_json(loaded) << '\n';
                    std::cerr << "Error: Trace package object validation failed." << '\n';
                    return 1;
                }

                const TileSim::Core::TracePackageManifest &manifest = loaded.package.manifest;
                const std::string package_boundary =
                    TileSim::Core::to_string(manifest.entry.boundary);
                if (!from_arg.empty() && from_arg != package_boundary) {
                    std::cerr << "Error: --from conflicts with Trace package entry boundary."
                              << '\n';
                    return 1;
                }
                if ((!trace_kind_arg.empty() && trace_kind_arg != manifest.entry.trace_kind) ||
                    (!source_mode_arg.empty() &&
                     source_mode_arg !=
                         TileSim::Core::to_string(manifest.provenance.source_mode)) ||
                    (!calibration_level_arg.empty() &&
                     calibration_level_arg !=
                         TileSim::Core::to_string(manifest.provenance.calibration_level)) ||
                    (!claim_scope_arg.empty() &&
                     claim_scope_arg !=
                         TileSim::Core::to_string(manifest.provenance.allowed_claim_scope))) {
                    std::cerr << "Error: explicit Trace metadata conflicts with the validated "
                                 "Trace package manifest."
                              << '\n';
                    return 1;
                }

                from_arg = package_boundary;
                trace_file = loaded.package.entry_trace_path;
                verified_trace_content = loaded.package.entry_trace_content;
                if (!loaded.package.execution_partition_content.empty() &&
                    !get_arg(argc, argv, "--execution-partitions").empty()) {
                    std::cerr << "Error: Trace package execution events conflict with --execution-partitions."
                              << '\n';
                    return 1;
                }
                verified_partition_content = loaded.package.execution_partition_content;
                verified_iteration_event_content = loaded.package.iteration_event_content;
                verified_kv_event_content = loaded.package.kv_event_content;
                verified_network_event_content = loaded.package.network_event_content;
                run_request.trace_package_id = loaded.package.manifest.package_id;
                run_request.trace_package_experiment_id = loaded.package.manifest.experiment_id;
                run_request.trace_package_physical_run_id = loaded.package.manifest.physical_run_id;
                run_request.trace_package_object_summary_json =
                    TileSim::Core::to_json(objects);
                trace_kind_arg = manifest.entry.trace_kind;
                source_mode_arg = TileSim::Core::to_string(manifest.provenance.source_mode);
                calibration_level_arg =
                    TileSim::Core::to_string(manifest.provenance.calibration_level);
                claim_scope_arg = TileSim::Core::to_string(manifest.provenance.allowed_claim_scope);
            }
            run_request.run_id = run_id_arg;
            run_request.mode =
                TileSim::Core::execution_mode_from_string(mode_arg.empty() ? "dev" : mode_arg);
            run_request.from_subsystem =
                TileSim::Core::subsystem_id_from_string(from_arg.empty() ? "S5" : from_arg);
            run_request.to_subsystem =
                TileSim::Core::subsystem_id_from_string(to_arg.empty() ? "S6" : to_arg);
            run_request.execution_partition_path = get_arg(argc, argv, "--execution-partitions");
            run_request.execution_partition_content = verified_partition_content;
            run_request.iteration_event_content = verified_iteration_event_content;
            run_request.kv_event_content = verified_kv_event_content;
            run_request.network_event_content = verified_network_event_content;
            run_request.trace_path = trace_file;
            run_request.trace_content = verified_trace_content;
            run_request.topology_path = topo_file;
            run_request.trace_kind = trace_kind_arg;
            run_request.source_mode = source_mode_arg;
            run_request.calibration_level = calibration_level_arg;
            run_request.claim_scope = claim_scope_arg;
            run_request.fidelity_policy =
                fidelity_policy_arg.empty() ? "default" : fidelity_policy_arg;
            const auto metrics_only = get_arg(argc, argv, "--request-metrics-only");
            if (!metrics_only.empty() && metrics_only != "off" && metrics_only != "on")
                throw std::invalid_argument("--request-metrics-only expects on or off");
            if (metrics_only == "on" &&
                (!tail_report_out.empty() || !request_attribution_out.empty() ||
                 !execution_envelope_out.empty() || !run_bound_des_evidence_out.empty()))
                throw std::invalid_argument("--request-metrics-only on conflicts with detailed evidence output");
            run_request.request_metrics_only = metrics_only == "on";
            run_request.enable_tail_attribution = !run_request.request_metrics_only;
            run_request.design_space_candidate_manifest_path = design_space_candidates;
            run_request.artifact_request.runtime_event_trace = !runtime_events_out.empty();
            run_request.artifact_request.runtime_event_summary = !runtime_summary_out.empty();
            run_request.artifact_request.runtime_request_summaries = !runtime_requests_out.empty();
            run_request.artifact_request.runtime_analysis = !runtime_analysis_out.empty();
            run_request.artifact_request.metrics_report = !metrics_report_out.empty();
            run_request.artifact_request.tail_cause_chain_report = !tail_report_out.empty();
            run_request.artifact_request.request_attribution = !request_attribution_out.empty();
            run_request.artifact_request.execution_replay = !execution_replay_out.empty();
            run_request.artifact_request.execution_envelope = !execution_envelope_out.empty();
            run_request.artifact_request.validation_report = !validation_report_out.empty();
            run_request.artifact_request.design_space_report = !design_space_report_out.empty();
            run_request.artifact_request.run_bound_des_evidence =
                !run_bound_des_evidence_out.empty();
            run_request.artifact_request.optional_run_bound_des_evidence =
                !optional_des_out.empty();
            if (run_request.artifact_request.runtime_event_trace ||
                run_request.artifact_request.runtime_event_summary ||
                run_request.artifact_request.runtime_request_summaries ||
                run_request.artifact_request.runtime_analysis ||
                run_request.artifact_request.metrics_report ||
                run_request.artifact_request.tail_cause_chain_report ||
                run_request.artifact_request.request_attribution ||
                run_request.artifact_request.execution_replay ||
                run_request.artifact_request.execution_envelope ||
                run_request.artifact_request.validation_report ||
                run_request.artifact_request.design_space_report ||
                run_request.artifact_request.run_bound_des_evidence) {
                run_request.capture_mode = TileSim::Core::WindTunnelCaptureMode::Standard;
            }

            TileSim::Core::WindTunnelArtifactOutput artifact_output;
            artifact_output.runtime_event_trace_path = runtime_events_out;
            artifact_output.runtime_event_summary_path = runtime_summary_out;
            artifact_output.runtime_request_summaries_path = runtime_requests_out;
            artifact_output.runtime_analysis_path = runtime_analysis_out;
            artifact_output.metrics_report_path = metrics_report_out;
            artifact_output.tail_cause_chain_report_path = tail_report_out;
            artifact_output.request_attribution_path = request_attribution_out;
            artifact_output.execution_replay_path = execution_replay_out;
            artifact_output.execution_envelope_path = execution_envelope_out;
            artifact_output.validation_report_path = validation_report_out;
            artifact_output.design_space_report_path = design_space_report_out;
            artifact_output.run_bound_des_evidence_path = run_bound_des_evidence_out;

            TileSim::Core::WindTunnelRunner runner;
            const TileSim::Core::WindTunnelRunResult run_result = runner.run(run_request);
            if (run_result.status == "failed") {
                std::cout << run_result.primary_report_json << '\n';
                std::cerr << "Error: failed to execute range run: " << run_result.cause << '\n';
                return 1;
            }

            std::string artifact_error;
            if (!TileSim::Core::write_wind_tunnel_artifacts(run_result, artifact_output,
                                                            &artifact_error)) {
                std::cerr << "Error: " << artifact_error << '\n';
                return 1;
            }

            std::cout << run_result.primary_report_json << '\n';
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "Error: failed to execute range run: " << ex.what() << '\n';
            return 1;
        }
    }

    if (!scenario_file.empty()) {
        try {
            TileSim::Fabric::ScenarioLoader loader;
            TileSim::Fabric::ScenarioSpec scenario = loader.load_from_file(scenario_file);
            TileSim::Fabric::AstraStyleEventExecutor executor;
            TileSim::Fabric::SimulationReport report = executor.run(scenario);
            const auto *direct_path =
                TileSim::Core::find_transitional_path("direct_fabric_scenario");
            const std::string compatibility_path =
                direct_path ? direct_path->path_name : "direct_fabric_scenario";
            const std::string preferred_entrypoint =
                direct_path ? direct_path->preferred_entrypoint
                            : "TileSimCLI run --mode dev --from S1 --to S6";
            std::cerr << "Warning: --scenario uses the direct Fabric compatibility path; "
                      << "prefer `run --mode dev --from S1 --to S6` for hosted execution." << '\n';
            std::cout << "{"
                      << "\"report_kind\":\"compatibility_fabric_scenario_run\","
                      << "\"compatibility_path\":\"" << compatibility_path << "\","
                      << "\"preferred_entrypoint\":\"" << preferred_entrypoint << "\","
                      << "\"report\":" << report.to_json() << "}" << '\n';
            return 0;
        } catch (const std::exception &ex) {
            std::cerr << "Error: Failed to run scenario: " << ex.what() << '\n';
            return 1;
        }
    }

#ifdef TILESIM_LEGACY_FABRIC
    if (get_arg(argc, argv, "--layer") != "S6") {
        std::cerr << "Error: Use --scenario <json_file> or --layer S6." << '\n';
        return 1;
    }

    const TileSim::S6::LegacyS6CliResult legacy_result =
        TileSim::S6::run_legacy_s6_cli_path({topo_file, get_arg(argc, argv, "--workload")});
    if (!legacy_result.success) {
        std::cerr << "Error: " << legacy_result.error_message << '\n';
        return 1;
    }

    std::cerr << "Warning: --layer S6 uses the legacy Fabric compatibility path; "
              << "prefer `run --mode dev --from S1 --to S6` for hosted execution." << '\n';
    std::cout << legacy_result.output_json << '\n';
    return 0;
#else
    std::cerr << "Use TileSimCLI run with a workload or --scenario with a Fabric configuration. "
                 "The legacy --layer demonstration is unavailable in the CPU core.\n";
    return 1;
#endif
}
