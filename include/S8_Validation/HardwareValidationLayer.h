#ifndef TILESIM_S8_VALIDATION_HARDWARE_VALIDATION_LAYER_H
#define TILESIM_S8_VALIDATION_HARDWARE_VALIDATION_LAYER_H

#include "Core/GpuParticipationContracts.h"

#include <map>
#include <memory>
#include <string>
#include <vector>

namespace TileSim {
namespace S8 {

// Reports backend readiness without presenting synthetic values as measurements.
struct HardwareValidationStatus {
    bool initialized = false;
    bool papi_backend_available = false;
    bool dcgm_backend_available = false;
    bool calibration_applied = false;
    std::size_t gpu_network_observation_count = 0;
    std::size_t offline_fixture_collection_count = 0;
    std::string active_metric_adapter;
    std::string metric_source_mode = "not_available";
    bool last_collection_real_hardware = false;

    std::vector<std::string> requested_papi_events;
    std::vector<std::string> requested_dcgm_metrics;
    std::string last_error;
};

struct HardwareMetricCollection {
    Core::ContractResult result;
    std::string adapter_name;
    Core::TraceSourceMode source_mode = Core::TraceSourceMode::Unknown;
    bool real_hardware = false;
    std::map<std::string, double> metrics;
};

class IHardwareMetricAdapter {
  public:
    virtual ~IHardwareMetricAdapter() = default;
    virtual HardwareMetricCollection collect() = 0;
};

class OfflineMetricFixtureAdapter final : public IHardwareMetricAdapter {
  public:
    explicit OfflineMetricFixtureAdapter(std::map<std::string, double> metrics);
    HardwareMetricCollection collect() override;

  private:
    std::map<std::string, double> metrics_;
};

class UnavailableHardwareMetricAdapter final : public IHardwareMetricAdapter {
  public:
    explicit UnavailableHardwareMetricAdapter(std::string adapter_name);
    HardwareMetricCollection collect() override;

  private:
    std::string adapter_name_;
};

class HardwareValidationLayer : public Core::IGpuObservationEvidenceSink {
  public:
    bool initialize();
    bool setup_papi_counters(const std::vector<std::string> &events);
    bool setup_dcgm_monitor(const std::vector<std::string> &metrics);
    bool set_metric_adapter(std::shared_ptr<IHardwareMetricAdapter> adapter);

    // Returns metrics from the configured adapter. Inspect status provenance before use;
    // offline fixtures are never real-hardware evidence.
    std::map<std::string, double> collect_metrics();
    bool calibrate_model(const std::map<std::string, double> &real_data);
    Core::ContractResult ingest(const Core::GpuNetworkObservation &observation) override;
    const std::vector<Core::GpuNetworkObservation> &gpu_network_observations() const noexcept;

    const HardwareValidationStatus &status() const noexcept;

  private:
    HardwareValidationStatus status_;
    std::shared_ptr<IHardwareMetricAdapter> metric_adapter_;
    std::vector<Core::GpuNetworkObservation> gpu_network_observations_;
};

} // namespace S8
} // namespace TileSim

#endif // TILESIM_S8_VALIDATION_HARDWARE_VALIDATION_LAYER_H
