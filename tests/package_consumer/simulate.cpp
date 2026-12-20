#include <TileSim/Simulation.h>

#include <iostream>

#if defined(TILESIM_ENABLE_ASTRA_UPSTREAM) || defined(TILESIM_ENABLE_CHAKRA_IMPORT) || \
    defined(TILESIM_ENABLE_LOCAL_DEV_EXECUTOR) || defined(TILESIM_ENABLE_VERILATOR_CYCLE)
#error "Internal build options leaked to the installed consumer"
#endif

int main(int argc, char **argv) {
    if (argc != 5) {
        std::cerr << "usage: simulate RUN_ID ENTRY_TRACE TOPOLOGY METRICS_OUT\n";
        return 2;
    }
    TileSim::SimulationRequest request;
    request.run_id = argv[1];
    request.from_subsystem = TileSim::boundary::workload;
    request.to_subsystem = TileSim::boundary::fabric;
    request.trace_path = argv[2];
    request.topology_path = argv[3];
    request.fidelity_policy = "des";
    request.capture_mode = TileSim::CaptureMode::Standard;
    request.artifact_request.metrics_report = true;

    const TileSim::SimulationResult result = TileSim::Simulator{}.run(request);
    // Synthetic examples can complete while calibration evidence is still open.
    if ((result.status != "success" &&
         !(result.status == "partial" && result.error_code == "validation_gaps_open")) ||
        !result.summary.runtime_event_count) {
        std::cerr << result.error_code << " " << result.cause << '\n';
        return 1;
    }
    TileSim::ArtifactOutput output;
    output.metrics_report_path = argv[4];
    std::string error;
    if (!TileSim::write_wind_tunnel_artifacts(result, output, &error)) {
        std::cerr << error << '\n';
        return 1;
    }
    std::cout << result.status << " " << result.summary.runtime_event_count << " events\n";
}
