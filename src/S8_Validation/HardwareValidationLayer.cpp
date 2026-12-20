#include "S8_Validation/HardwareValidationLayer.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace TileSim {
namespace S8 {

OfflineMetricFixtureAdapter::OfflineMetricFixtureAdapter(std::map<std::string, double> metrics)
    : metrics_(std::move(metrics)) {}

HardwareMetricCollection OfflineMetricFixtureAdapter::collect() {
    HardwareMetricCollection collection;
    collection.adapter_name = "offline_metric_fixture_v1";
    collection.source_mode = Core::TraceSourceMode::SyntheticTrace;
    collection.real_hardware = false;
    if (metrics_.empty()) {
        collection.result = Core::contract_fail_closed(
            Core::ErrorCategory::InvalidInput, "S8_OFFLINE_METRIC_FIXTURE_EMPTY",
            "offline metric fixture must contain at least one value", "metrics");
        return collection;
    }
    for (const auto &entry : metrics_) {
        if (entry.first.empty() || !std::isfinite(entry.second)) {
            collection.result = Core::contract_fail_closed(
                Core::ErrorCategory::InvalidInput, "S8_OFFLINE_METRIC_FIXTURE_INVALID",
                "offline metric names must be nonempty and values must be finite", "metrics");
            return collection;
        }
    }
    collection.metrics = metrics_;
    collection.result = Core::contract_success();
    return collection;
}

UnavailableHardwareMetricAdapter::UnavailableHardwareMetricAdapter(std::string adapter_name)
    : adapter_name_(std::move(adapter_name)) {}

HardwareMetricCollection UnavailableHardwareMetricAdapter::collect() {
    HardwareMetricCollection collection;
    collection.adapter_name = adapter_name_;
    collection.result = Core::contract_fail_closed(
        Core::ErrorCategory::DependencyUnavailable, "S8_HARDWARE_METRIC_ADAPTER_UNAVAILABLE",
        "requested real hardware metric adapter is unavailable in this build", adapter_name_);
    return collection;
}

bool HardwareValidationLayer::initialize() {
    status_ = HardwareValidationStatus{};
    gpu_network_observations_.clear();
    metric_adapter_.reset();
    status_.initialized = true;
    return true;
}

bool HardwareValidationLayer::set_metric_adapter(std::shared_ptr<IHardwareMetricAdapter> adapter) {
    if (!status_.initialized) {
        status_.last_error = "validation_layer_not_initialized";
        return false;
    }
    if (!adapter) {
        status_.last_error = "metric_adapter_null";
        return false;
    }
    metric_adapter_ = std::move(adapter);
    status_.last_error.clear();
    return true;
}

Core::ContractResult
HardwareValidationLayer::ingest(const Core::GpuNetworkObservation &observation) {
    if (!status_.initialized) {
        return Core::contract_fail_closed(
            Core::ErrorCategory::DependencyUnavailable, "S8_GPU_EVIDENCE_SINK_NOT_INITIALIZED",
            "S8 GPU evidence sink must be initialized", "hardware_validation");
    }
    Core::ContractResult validation = Core::validate_gpu_network_observation(observation);
    if (!validation.succeeded()) {
        return validation;
    }
    gpu_network_observations_.push_back(observation);
    status_.gpu_network_observation_count = gpu_network_observations_.size();
    return Core::contract_success();
}

const std::vector<Core::GpuNetworkObservation> &
HardwareValidationLayer::gpu_network_observations() const noexcept {
    return gpu_network_observations_;
}

bool HardwareValidationLayer::setup_papi_counters(const std::vector<std::string> &events) {
    if (!status_.initialized) {
        status_.last_error = "validation_layer_not_initialized";
        return false;
    }

    status_.requested_papi_events = events;
    if (events.empty()) {
        status_.last_error = "papi_events_empty";
        return false;
    }

    status_.last_error = "papi_backend_not_built";
    return false;
}

bool HardwareValidationLayer::setup_dcgm_monitor(const std::vector<std::string> &metrics) {
    if (!status_.initialized) {
        status_.last_error = "validation_layer_not_initialized";
        return false;
    }

    status_.requested_dcgm_metrics = metrics;
    if (metrics.empty()) {
        status_.last_error = "dcgm_metrics_empty";
        return false;
    }

    status_.last_error = "dcgm_backend_not_built";
    return false;
}

std::map<std::string, double> HardwareValidationLayer::collect_metrics() {
    status_.active_metric_adapter.clear();
    status_.metric_source_mode = "not_available";
    status_.last_collection_real_hardware = false;
    if (!status_.initialized) {
        status_.last_error = "validation_layer_not_initialized";
        return {};
    }

    if (!metric_adapter_) {
        status_.last_error = "no_hardware_metrics_available";
        return {};
    }
    HardwareMetricCollection collection = metric_adapter_->collect();
    if (!collection.result.succeeded()) {
        status_.last_error = collection.result.errors.empty()
                                 ? "hardware_metric_collection_failed"
                                 : collection.result.errors.front().code;
        return {};
    }
    const bool metrics_valid =
        !collection.metrics.empty() &&
        std::all_of(collection.metrics.begin(), collection.metrics.end(), [](const auto &entry) {
            return !entry.first.empty() && std::isfinite(entry.second);
        });
    const bool provenance_valid =
        !collection.adapter_name.empty() &&
        collection.source_mode != Core::TraceSourceMode::Unknown &&
        collection.real_hardware == (collection.source_mode == Core::TraceSourceMode::RealTrace);
    if (!metrics_valid || !provenance_valid) {
        status_.last_error = "S8_HARDWARE_METRIC_COLLECTION_INVALID";
        return {};
    }
    status_.active_metric_adapter = collection.adapter_name;
    status_.metric_source_mode = Core::to_string(collection.source_mode);
    status_.last_collection_real_hardware = collection.real_hardware;
    if (!collection.real_hardware) {
        ++status_.offline_fixture_collection_count;
    }
    status_.last_error.clear();
    return collection.metrics;
}

bool HardwareValidationLayer::calibrate_model(const std::map<std::string, double> &real_data) {
    status_.calibration_applied = false;
    if (!status_.initialized) {
        status_.last_error = "validation_layer_not_initialized";
        return false;
    }

    if (real_data.empty()) {
        status_.last_error = "calibration_data_empty";
        return false;
    }

    status_.last_error = "calibration_requires_registered_asset_workflow";
    return false;
}

const HardwareValidationStatus &HardwareValidationLayer::status() const noexcept {
    return status_;
}

} // namespace S8
} // namespace TileSim
